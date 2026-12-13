(() => {
  "use strict";

  const kWeatherSlices = 64;
  const kSliceHeightFt = 800;
  const kStrideFloats = 66; // 64 uniform 800-ft slices + precip_mmh + snow_m
  const kMapMagic = 0x574d5343; // 'CSMW'
  const kMapFloats = 6; // low, med, high, total, precip_mmh, snow_m
  const kMaxAltFt = 48000;

  const state = {
    simConnected: false,
    sessionActive: false,
    hookActive: false,
    dataFetching: false,
    dataReady: false,
    mapFetching: false,
    mapReady: false,
    mapLabel: "",
    planeLat: null,
    planeLon: null,
    planeAltFt: null,
    planeGsKt: null,
    planeHdgDeg: null,
    simUtcS: -1,
    waterMm: 0,
    shaderWetness: 0,
    statusText: "Waiting for MSFS 2024...",

    settings: {
      dynamic_clouds: false,
      provider: 0,
      icon_eu: true,
      inject_snow: true,
      persistent_wetness: true,
      inject_fog: true,
      inject_atmosphere: true,
      night_fog_mode: 1,
      aerosol_mode: 0,
      twilight_darken: 0.5,
      sky_clarity: 0.5,
      ozone_strength: 0.5,
      haze_density: 0.5,
      sun_glare: 0.5,
      moon_brightness: 0.5,
      historical: false,
      scatter: 1.0,
      cell_blend: 0.75,
      grid_smooth: 0.30,
      cloud_structure: 1.0,
      vert_bleed: 0.0,
      map_smooth: 0.0,
      map_layer_precip: true,
      map_layer_clouds: true,
      map_layer_snow: true,
      map_cloud_band: 0,
      simbrief_user: ""
    },

    layers: {
      precip: true,
      clouds: true,
      snow: true
    },
    cloudBand: "total", // total | low | med | high

    mapWx: null, // { cols, rows, hasSnow, bounds:[w,s,e,n], floats }
    simbrief: null,
    samplePts: [],
    routeCols: null,
    routeValid: false,
    lastRouteReqKey: "",
    lastRouteReqTime: 0,
    hasCenteredPlaneOnce: false,
    hasFittedRouteOnce: false
  };

  function postToHost(obj) {
    if (window.chrome && window.chrome.webview) {
      window.chrome.webview.postMessage(obj);
    }
  }

  function decodeBase64ToBytes(b64) {
    const bin = atob(b64);
    const arr = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) arr[i] = bin.charCodeAt(i);
    return arr;
  }

  function haversineNm(lat1, lon1, lat2, lon2) {
    const R = 3440.065;
    const toRad = Math.PI / 180;
    const dLat = (lat2 - lat1) * toRad;
    const dLon = (lon2 - lon1) * toRad;
    const a =
      Math.sin(dLat * 0.5) ** 2 +
      Math.cos(lat1 * toRad) * Math.cos(lat2 * toRad) * Math.sin(dLon * 0.5) ** 2;
    return 2 * R * Math.atan2(Math.sqrt(a), Math.sqrt(1 - a));
  }

  function destinationPoint(lat, lon, brgDeg, distNm) {
    const R = 3440.065;
    const d = distNm / R;
    const brg = (brgDeg * Math.PI) / 180;
    const la1 = (lat * Math.PI) / 180;
    const lo1 = (lon * Math.PI) / 180;
    const la2 = Math.asin(Math.sin(la1) * Math.cos(d) + Math.cos(la1) * Math.sin(d) * Math.cos(brg));
    const lo2 =
      lo1 +
      Math.atan2(Math.sin(brg) * Math.sin(d) * Math.cos(la1), Math.cos(d) - Math.sin(la1) * Math.sin(la2));
    return [(la2 * 180) / Math.PI, (((lo2 * 180) / Math.PI + 540) % 360) - 180];
  }

  function sliceHeightFt(k) {
    return [k * kSliceHeightFt, (k + 1) * kSliceHeightFt];
  }

  function sliceInBand(k, band) {
    if (band === "total") return true;
    // Low: 0..6,400 ft (k < 8), Med: 6,400..20,000 ft (8 <= k < 25), High: 20,000+ ft (k >= 25)
    if (band === "low") return k < 8;
    if (band === "med") return k >= 8 && k < 25;
    if (band === "high") return k >= 25;
    return true;
  }

  // ---- MapLibre Initialization (OpenFreeMap unlimited flat dark vector map + Copyright) ----
  const map = new maplibregl.Map({
    container: "map",
    style: "https://tiles.openfreemap.org/styles/dark",
    center: [9.8, 47.2],
    zoom: 4.5,
    attributionControl: false
  });
  map.addControl(
    new maplibregl.AttributionControl({
      compact: false,
      customAttribution:
        '<a href="https://openfreemap.org" target="_blank">OpenFreeMap</a> · ' +
        '<a href="https://openmaptiles.org" target="_blank">OpenMapTiles</a> · ' +
        '<a href="https://www.openstreetmap.org/copyright" target="_blank">© OpenStreetMap</a> · ' +
        "NOAA GFS / DWD ICON"
    }),
    "bottom-left"
  );

  const wxCanvases = {
    clouds: document.createElement("canvas"),
    precip: document.createElement("canvas"),
    snow: document.createElement("canvas")
  };
  let mapLoaded = false;

  const emptyImgDataUrl =
    "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAAC0lEQVQI12NgAAIAAAUAAeImBZsAAAAASUVORK5CYII=";
  const initCoords = [
    [0, 1],
    [1, 1],
    [1, 0],
    [0, 0]
  ];

  function requestMapViewportWeather() {
    if (!mapLoaded) return;
    const b = map.getBounds();
    postToHost({
      cmd: "request_map_wx",
      west: b.getWest(),
      south: b.getSouth(),
      east: b.getEast(),
      north: b.getNorth(),
      zoom: map.getZoom()
    });
  }

  map.on("load", () => {
    mapLoaded = true;
    // Ensure flat map with zero elevation/shaded depth
    if (map.getLayer("ne2_shaded")) {
      map.setLayoutProperty("ne2_shaded", "visibility", "none");
    }

    const styleLayers = map.getStyle()?.layers || [];
    const firstSymbol = styleLayers.find((l) => l.type === "symbol");
    const firstBoundary = styleLayers.find((l) => l.id.includes("boundary") || l.id.includes("admin"));
    const beforeOverlayId = firstBoundary ? firstBoundary.id : (firstSymbol ? firstSymbol.id : undefined);

    for (const [key, layerId, op] of [
      ["clouds", "wx-clouds-layer", 0.40],
      ["snow", "wx-snow-layer", 0.45],
      ["precip", "wx-precip-layer", 0.56]
    ]) {
      map.addSource(`wx-${key}`, {
        type: "image",
        url: emptyImgDataUrl,
        coordinates: initCoords
      });
      map.addLayer(
        {
          id: layerId,
          type: "raster",
          source: `wx-${key}`,
          paint: {
            "raster-resampling": "nearest",
            "raster-opacity": op,
            "raster-fade-duration": 0
          }
        },
        beforeOverlayId
      );
    }

    map.addSource("simbrief-route", {
      type: "geojson",
      data: { type: "FeatureCollection", features: [] }
    });
    map.addLayer({
      id: "route-glow",
      type: "line",
      source: "simbrief-route",
      filter: ["==", ["geometry-type"], "LineString"],
      paint: { "line-color": "#38bdf8", "line-width": 7, "line-opacity": 0.28 }
    });
    map.addLayer({
      id: "route-line",
      type: "line",
      source: "simbrief-route",
      filter: ["==", ["geometry-type"], "LineString"],
      paint: { "line-color": "#60c5ff", "line-width": 2.6 }
    });
    map.addLayer({
      id: "route-wpts",
      type: "circle",
      source: "simbrief-route",
      filter: ["==", ["geometry-type"], "Point"],
      paint: {
        "circle-radius": ["case", ["==", ["get", "isEndpoint"], true], 6.0, 4.2],
        "circle-color": ["case", ["==", ["get", "isEndpoint"], true], "#ffffff", "#38bdf8"],
        "circle-stroke-width": 1.6,
        "circle-stroke-color": "#0a111a"
      }
    });
    map.addLayer({
      id: "route-labels",
      type: "symbol",
      source: "simbrief-route",
      filter: ["==", ["geometry-type"], "Point"],
      layout: {
        "text-field": ["get", "ident"],
        "text-size": ["case", ["==", ["get", "isEndpoint"], true], 12.5, 10.5],
        "text-offset": [0, -1.1],
        "text-anchor": "bottom",
        "text-allow-overlap": true,
        "text-ignore-placement": true,
        "text-font": ["Noto Sans Regular"]
      },
      paint: {
        "text-color": "#f1f5f9",
        "text-halo-color": "#08101a",
        "text-halo-width": 1.6
      }
    });

    // Live Aircraft Marker
    const acEl = document.createElement("div");
    acEl.style.width = "26px";
    acEl.style.height = "26px";
    acEl.style.display = "flex";
    acEl.style.alignItems = "center";
    acEl.style.justifyContent = "center";
    acEl.innerHTML =
      '<svg width="24" height="24" viewBox="0 0 24 24" style="filter:drop-shadow(0 0 4px rgba(0,0,0,0.85))"><path d="M12 2L14.3 9.2L21 13.5V15.4L14.3 13.4L14.1 18.8L17 20.6V22L12 20.8L7 22V20.6L9.9 18.8L9.7 13.4L3 15.4V13.5L9.7 9.2L12 2Z" fill="#ffffff" stroke="#0f172a" stroke-width="0.9"/></svg>';
    window._acMarker = new maplibregl.Marker({ element: acEl, rotationAlignment: "map" });

    syncLayerVisibility();
    renderWeatherLayers();
    renderSimbriefOnMap();
    if (state.simbrief && !state.hasFittedRouteOnce) {
      state.hasFittedRouteOnce = true;
      fitSimbriefRoute();
    }
    requestMapViewportWeather();
  });

  map.on("moveend", requestMapViewportWeather);

  function syncLayerVisibility() {
    if (!mapLoaded) return;
    map.setLayoutProperty("wx-clouds-layer", "visibility", state.layers.clouds ? "visible" : "none");
    map.setLayoutProperty("wx-precip-layer", "visibility", state.layers.precip ? "visible" : "none");
    map.setLayoutProperty("wx-snow-layer", "visibility", state.layers.snow ? "visible" : "none");
  }

  function parseMapWxBinary(b64) {
    const bytes = decodeBase64ToBytes(b64);
    if (bytes.byteLength < 32) return null;
    const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const magic = dv.getUint32(0, true);
    const cols = dv.getUint32(4, true);
    const rows = dv.getUint32(8, true);
    const hasSnow = dv.getUint32(12, true) !== 0;
    if (magic !== kMapMagic || cols < 2 || rows < 2) return null;
    const west = dv.getFloat32(16, true);
    const south = dv.getFloat32(20, true);
    const east = dv.getFloat32(24, true);
    const north = dv.getFloat32(28, true);
    const floats = new Float32Array(bytes.buffer, bytes.byteOffset + 32, cols * rows * kMapFloats);
    return { cols, rows, hasSnow, west, south, east, north, floats };
  }

  function updateImageLayer(key, coords) {
    const src = map.getSource(`wx-${key}`);
    if (!src) return;
    src.updateImage({
      url: wxCanvases[key].toDataURL(),
      coordinates: coords
    });
  }

  function blurImageDataPremul(imgData, cols, rows, amount) {
    if (!(amount > 0) || cols < 2 || rows < 2) return;
    const d = imgData.data;
    const n = cols * rows;
    const buf = new Float32Array(n * 4);
    const tmp = new Float32Array(n * 4);
    for (let i = 0; i < n; i++) {
      const o = i * 4;
      const a = d[o + 3] / 255.0;
      buf[o + 0] = d[o + 0] * a;
      buf[o + 1] = d[o + 1] * a;
      buf[o + 2] = d[o + 2] * a;
      buf[o + 3] = d[o + 3];
    }

    const scaled = Math.min(1, Math.max(0, amount)) * 3.0;
    const passes = Math.max(1, Math.ceil(scaled));
    for (let p = 0; p < passes; p++) {
      const wBlend = Math.min(1, scaled - p);
      // Horizontal pass: buf -> tmp
      for (let y = 0; y < rows; y++) {
        const rowOff = y * cols * 4;
        for (let x = 0; x < cols; x++) {
          const xl = Math.max(0, x - 1);
          const xr = Math.min(cols - 1, x + 1);
          const ol = rowOff + xl * 4;
          const oc = rowOff + x * 4;
          const or = rowOff + xr * 4;
          for (let c = 0; c < 4; c++) {
            const blurVal = 0.25 * buf[ol + c] + 0.5 * buf[oc + c] + 0.25 * buf[or + c];
            tmp[oc + c] = buf[oc + c] + (blurVal - buf[oc + c]) * wBlend;
          }
        }
      }
      // Vertical pass: tmp -> buf
      for (let y = 0; y < rows; y++) {
        const yu = Math.max(0, y - 1);
        const yd = Math.min(rows - 1, y + 1);
        for (let x = 0; x < cols; x++) {
          const ou = (yu * cols + x) * 4;
          const oc = (y * cols + x) * 4;
          const od = (yd * cols + x) * 4;
          for (let c = 0; c < 4; c++) {
            const blurVal = 0.25 * tmp[ou + c] + 0.5 * tmp[oc + c] + 0.25 * tmp[od + c];
            buf[oc + c] = tmp[oc + c] + (blurVal - tmp[oc + c]) * wBlend;
          }
        }
      }
    }

    for (let i = 0; i < n; i++) {
      const o = i * 4;
      const aByte = Math.max(0, Math.min(255, Math.round(buf[o + 3])));
      d[o + 3] = aByte;
      if (aByte > 0) {
        const invA = 255.0 / buf[o + 3];
        d[o + 0] = Math.max(0, Math.min(255, Math.round(buf[o + 0] * invA)));
        d[o + 1] = Math.max(0, Math.min(255, Math.round(buf[o + 1] * invA)));
        d[o + 2] = Math.max(0, Math.min(255, Math.round(buf[o + 2] * invA)));
      } else {
        d[o + 0] = 0;
        d[o + 1] = 0;
        d[o + 2] = 0;
      }
    }
  }

  function renderWeatherLayers() {
    if (!mapLoaded || !state.mapWx) return;
    const { cols, rows, hasSnow, west, south, east, north, floats } = state.mapWx;
    const mapSmooth = Math.max(0, Math.min(1, Number(state.settings.map_smooth) || 0));
    const resampling = mapSmooth > 0 ? "linear" : "nearest";
    for (const lid of ["wx-clouds-layer", "wx-precip-layer", "wx-snow-layer"]) {
      if (map.getLayer(lid)) map.setPaintProperty(lid, "raster-resampling", resampling);
    }
    const coords = [
      [west, north],
      [east, north],
      [east, south],
      [west, south]
    ];

    for (const key of ["clouds", "precip", "snow"]) {
      const c = wxCanvases[key];
      if (c.width !== cols || c.height !== rows) {
        c.width = cols;
        c.height = rows;
      }
    }

    const cCtx = wxCanvases.clouds.getContext("2d");
    const pCtx = wxCanvases.precip.getContext("2d");
    const sCtx = wxCanvases.snow.getContext("2d");
    cCtx.imageSmoothingEnabled = false;
    pCtx.imageSmoothingEnabled = false;
    sCtx.imageSmoothingEnabled = false;

    const cImg = cCtx.createImageData(cols, rows);
    const pImg = pCtx.createImageData(cols, rows);
    const sImg = sCtx.createImageData(cols, rows);

    const bandIdx =
      state.cloudBand === "low" ? 0 : state.cloudBand === "med" ? 1 : state.cloudBand === "high" ? 2 : 3;

    for (let gy = 0; gy < rows; gy++) {
      const imgY = rows - 1 - gy;
      for (let gx = 0; gx < cols; gx++) {
        const cellOff = (gy * cols + gx) * kMapFloats;
        const pixOff = (imgY * cols + gx) * 4;

        const cloudVal = floats[cellOff + bandIdx];
        if (cloudVal > 0.04) {
          const t = Math.min(1, cloudVal);
          cImg.data[pixOff + 0] = Math.round(175 + 75 * t);
          cImg.data[pixOff + 1] = Math.round(198 + 52 * t);
          cImg.data[pixOff + 2] = Math.round(235 + 20 * t);
          cImg.data[pixOff + 3] = Math.round(18 + 128 * t);
        }

        const pr = floats[cellOff + 4];
        if (pr > 0.05) {
          let r = 45, g = 200, b = 95, a = 115;
          if (pr > 8.0) {
            r = 235; g = 65; b = 75; a = 178;
          } else if (pr > 3.0) {
            r = 245; g = 185; b = 45; a = 158;
          } else if (pr > 1.0) {
            r = 145; g = 220; b = 60; a = 138;
          } else {
            a = Math.round(62 + 65 * Math.min(1, pr));
          }
          pImg.data[pixOff + 0] = r;
          pImg.data[pixOff + 1] = g;
          pImg.data[pixOff + 2] = b;
          pImg.data[pixOff + 3] = a;
        }

        if (hasSnow) {
          const sm = floats[cellOff + 5];
          if (sm > 0.005) {
            const cm = sm * 100.0;
            const norm = Math.min(1, Math.sqrt(cm / 100.0));
            sImg.data[pixOff + 0] = Math.round(150 + 105 * norm);
            sImg.data[pixOff + 1] = Math.round(190 + 65 * norm);
            sImg.data[pixOff + 2] = 255;
            sImg.data[pixOff + 3] = Math.round(52 + 125 * norm);
          }
        }
      }
    }

    if (mapSmooth > 0) {
      blurImageDataPremul(cImg, cols, rows, mapSmooth);
      blurImageDataPremul(pImg, cols, rows, mapSmooth);
      blurImageDataPremul(sImg, cols, rows, mapSmooth);
    }

    cCtx.putImageData(cImg, 0, 0);
    pCtx.putImageData(pImg, 0, 0);
    sCtx.putImageData(sImg, 0, 0);

    updateImageLayer("clouds", coords);
    updateImageLayer("precip", coords);
    updateImageLayer("snow", coords);
  }

  function renderSimbriefOnMap() {
    if (!mapLoaded) return;
    const src = map.getSource("simbrief-route");
    if (!src) return;
    if (!state.simbrief || state.simbrief.waypoints.length < 2) {
      src.setData({ type: "FeatureCollection", features: [] });
      return;
    }
    const wpts = state.simbrief.waypoints;
    const features = [
      {
        type: "Feature",
        geometry: {
          type: "LineString",
          coordinates: wpts.map((w) => [w.lon, w.lat])
        },
        properties: {}
      }
    ];
    for (let i = 0; i < wpts.length; i++) {
      const w = wpts[i];
      features.push({
        type: "Feature",
        geometry: { type: "Point", coordinates: [w.lon, w.lat] },
        properties: { ident: w.ident, isEndpoint: i === 0 || i === wpts.length - 1 }
      });
    }
    src.setData({ type: "FeatureCollection", features });
  }

  function fitSimbriefRoute() {
    if (!mapLoaded || !state.simbrief || state.simbrief.waypoints.length < 2) return;
    const bounds = new maplibregl.LngLatBounds();
    for (const w of state.simbrief.waypoints) bounds.extend([w.lon, w.lat]);
    map.fitBounds(bounds, { padding: 65, maxZoom: 9, duration: 500 });
  }

  // ---- SimBrief Parser ----
  function parseSimbriefJson(raw) {
    const origIcao = raw?.origin?.icao_code || "ORIG";
    const destIcao = raw?.destination?.icao_code || "DEST";
    const origLat = parseFloat(raw?.origin?.pos_lat);
    const origLon = parseFloat(raw?.origin?.pos_long);
    const origElev = parseFloat(raw?.origin?.elevation) || 0;
    const destLat = parseFloat(raw?.destination?.pos_lat);
    const destLon = parseFloat(raw?.destination?.pos_long);
    const destElev = parseFloat(raw?.destination?.elevation) || 0;
    const aircraft = raw?.aircraft?.icaocode || raw?.aircraft?.name || "";
    const cruiseFt = parseInt(raw?.general?.initial_altitude, 10) || 30000;

    // SimBrief json=v2 returns raw.navlog as an Array directly; v1 uses raw.navlog.fix
    let fixes = Array.isArray(raw?.navlog) ? raw.navlog : (raw?.navlog?.fix || []);
    if (!Array.isArray(fixes)) fixes = fixes ? [fixes] : [];

    const waypoints = [];
    if (Number.isFinite(origLat) && Number.isFinite(origLon)) {
      waypoints.push({ ident: origIcao, lat: origLat, lon: origLon, altFt: origElev, distNm: 0 });
    }
    let cumNm = 0;
    for (const f of fixes) {
      const lat = parseFloat(f?.pos_lat);
      const lon = parseFloat(f?.pos_long);
      if (!Number.isFinite(lat) || !Number.isFinite(lon)) continue;
      if (waypoints.length > 0) {
        const prev = waypoints[waypoints.length - 1];
        cumNm += haversineNm(prev.lat, prev.lon, lat, lon);
      }
      const altFt = parseFloat(f?.altitude_feet) || cruiseFt;
      const ident = String(f?.ident || "WPT");
      if (ident === origIcao && cumNm < 2) continue;
      if (ident === destIcao) continue;
      waypoints.push({ ident, lat, lon, altFt, distNm: cumNm });
    }
    if (Number.isFinite(destLat) && Number.isFinite(destLon)) {
      if (waypoints.length > 0) {
        const prev = waypoints[waypoints.length - 1];
        cumNm += haversineNm(prev.lat, prev.lon, destLat, destLon);
      }
      waypoints.push({ ident: destIcao, lat: destLat, lon: destLon, altFt: destElev, distNm: cumNm });
    }
    if (waypoints.length < 2) return null;
    return {
      origin: origIcao,
      dest: destIcao,
      aircraft,
      cruiseFt,
      totalNm: cumNm,
      waypoints
    };
  }

  function buildSampleTrackPoints() {
    const pts = [];
    const plotPx = Math.max(400, (vCanvas.parentElement?.clientWidth || 1000) - 76);
    const targetN = Math.max(256, Math.min(512, Math.round(plotPx / 2)));
    if (state.simbrief && state.simbrief.waypoints.length >= 2) {
      const wpts = state.simbrief.waypoints;
      const totalNm = Math.max(1, state.simbrief.totalNm);
      for (let i = 0; i < targetN; i++) {
        const d = (i / (targetN - 1)) * totalNm;
        let seg = 0;
        while (seg + 1 < wpts.length && wpts[seg + 1].distNm < d) seg++;
        const a = wpts[seg];
        const b = wpts[Math.min(seg + 1, wpts.length - 1)];
        const span = Math.max(0.001, b.distNm - a.distNm);
        const f = Math.max(0, Math.min(1, (d - a.distNm) / span));
        pts.push({
          lat: a.lat + (b.lat - a.lat) * f,
          lon: a.lon + (b.lon - a.lon) * f,
          distNm: d
        });
      }
      return pts;
    }

    if (state.planeLat != null && state.planeLon != null) {
      const hdg = state.planeHdgDeg != null ? state.planeHdgDeg : 0;
      for (let i = 0; i < targetN; i++) {
        const d = -80 + (i / (targetN - 1)) * 200; // -80 NM behind to +120 NM ahead
        const brg = d >= 0 ? hdg : (hdg + 180) % 360;
        const [la, lo] = destinationPoint(state.planeLat, state.planeLon, brg, Math.abs(d));
        pts.push({ lat: la, lon: lo, distNm: d });
      }
    }
    return pts;
  }

  function maybeRequestRouteWeather(force = false) {
    const pts = buildSampleTrackPoints();
    if (pts.length < 2) return;
    const now = performance.now();
    const key =
      (state.simbrief ? `${state.simbrief.origin}-${state.simbrief.dest}` : "hdg") +
      `:${state.settings.provider}:${state.settings.icon_eu}:${pts[0].lat.toFixed(2)},${pts[0].lon.toFixed(2)}`;
    if (!force && key === state.lastRouteReqKey && now - state.lastRouteReqTime < 4000) return;

    state.samplePts = pts;
    state.lastRouteReqKey = key;
    state.lastRouteReqTime = now;
    postToHost({
      cmd: "request_route",
      lats: pts.map((p) => Number(p.lat.toFixed(4))),
      lons: pts.map((p) => Number(p.lon.toFixed(4)))
    });
  }

  function projectPlaneAlongRoute() {
    if (!state.simbrief || state.planeLat == null || state.planeLon == null) return null;
    const wpts = state.simbrief.waypoints;
    let bestD = Infinity;
    let bestAlong = 0;
    for (let i = 0; i + 1 < wpts.length; i++) {
      const a = wpts[i];
      const b = wpts[i + 1];
      const ax = a.lon * Math.cos((a.lat * Math.PI) / 180);
      const ay = a.lat;
      const bx = b.lon * Math.cos((b.lat * Math.PI) / 180);
      const by = b.lat;
      const px = state.planeLon * Math.cos((state.planeLat * Math.PI) / 180);
      const py = state.planeLat;
      const dx = bx - ax;
      const dy = by - ay;
      const l2 = dx * dx + dy * dy;
      const t = l2 > 1e-12 ? Math.max(0, Math.min(1, ((px - ax) * dx + (py - ay) * dy) / l2)) : 0;
      const cx = ax + t * dx;
      const cy = ay + t * dy;
      const err = Math.hypot(px - cx, py - cy);
      if (err < bestD) {
        bestD = err;
        bestAlong = a.distNm + t * (b.distNm - a.distNm);
      }
    }
    return bestAlong;
  }

  // ---- Vertical Weather Profile Canvas (NO TERRAIN) ----
  const vCanvas = document.getElementById("verticalCanvas");
  const vTooltip = document.getElementById("verticalTooltip");

  function renderVerticalProfile() {
    const rect = vCanvas.parentElement.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(300, Math.floor(rect.width));
    const h = Math.max(100, Math.floor(rect.height));
    if (vCanvas.width !== Math.floor(w * dpr) || vCanvas.height !== Math.floor(h * dpr)) {
      vCanvas.width = Math.floor(w * dpr);
      vCanvas.height = Math.floor(h * dpr);
    }

    const ctx = vCanvas.getContext("2d");
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, w, h);

    const padL = 56;
    const padR = 20;
    const padT = 14;
    const padB = 26;
    const plotW = Math.max(40, w - padL - padR);
    const plotH = Math.max(40, h - padT - padB);

    const maxAlt = Math.max(
      kMaxAltFt,
      state.simbrief ? Math.ceil((state.simbrief.cruiseFt + 6000) / 10000) * 10000 : 40000
    );
    const yForAlt = (altFt) => padT + plotH * (1 - Math.max(0, Math.min(maxAlt, altFt)) / maxAlt);

    const hasRoute = Boolean(state.simbrief && state.simbrief.waypoints.length >= 2);
    const xMin = hasRoute ? 0 : -80;
    const xMax = hasRoute ? Math.max(1, state.simbrief.totalNm) : 120;
    const xForNm = (nm) => padL + ((nm - xMin) / (xMax - xMin)) * plotW;

    // 1. Horizontal Altitude Grid Lines (0 .. maxAlt)
    ctx.strokeStyle = "rgba(130, 165, 210, 0.14)";
    ctx.lineWidth = 1;
    ctx.font = "11px Segoe UI, sans-serif";
    ctx.fillStyle = "#8ea3bf";
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (let alt = 0; alt <= maxAlt; alt += 10000) {
      const y = Math.round(yForAlt(alt)) + 0.5;
      ctx.beginPath();
      ctx.moveTo(padL, y);
      ctx.lineTo(w - padR, y);
      ctx.stroke();
      ctx.fillText(alt === 0 ? "0" : `${alt.toLocaleString()} ft`, padL - 8, y);
    }

    // 2. Unsmoothed NWP Vertical Cloud Columns & Precipitation Curtains (No Terrain!)
    const pts = state.samplePts || [];
    if (state.routeValid && state.routeCols && pts.length > 0) {
      const n = Math.min(pts.length, Math.floor(state.routeCols.length / kStrideFloats));
      const colW = plotW / Math.max(1, n);
      const snapX = (vx) => Math.round(vx * dpr) / dpr;
      const snapY = (vy) => Math.round(vy * dpr) / dpr;
      const minPx = 1 / dpr;

      for (let i = 0; i < n; i++) {
        const off = i * kStrideFloats;
        const px0 = snapX(padL + i * colW);
        const px1 = snapX(padL + (i + 1) * colW);
        const pw = px1 - px0;
        if (pw <= 0) continue;
        const prate = state.routeCols[off + kWeatherSlices];

        // Find lowest active cloud base for precip drop
        let rainTopY = yForAlt(12000);
        for (let k = 0; k < kWeatherSlices; k++) {
          if (state.routeCols[off + k] > 0.1) {
            const [loFt] = sliceHeightFt(k);
            rainTopY = yForAlt(loFt);
            break;
          }
        }

        if (state.layers.precip && prate > 0.05) {
          const alpha = Math.min(0.45, 0.1 + prate * 0.06);
          ctx.fillStyle =
            prate > 4.0
              ? `rgba(245, 158, 11, ${alpha})`
              : `rgba(52, 211, 153, ${alpha})`;
          const ry0 = snapY(rainTopY);
          const ry1 = snapY(yForAlt(0));
          ctx.fillRect(px0, ry0, pw, Math.max(minPx, ry1 - ry0));
        }

        if (state.layers.clouds) {
          for (let k = 0; k < kWeatherSlices; k++) {
            const cov = state.routeCols[off + k];
            if (cov <= 0.04) continue;
            const [loFt, hiFt] = sliceHeightFt(k);
            if (loFt > maxAlt) continue;
            const py0 = snapY(yForAlt(Math.min(maxAlt, hiFt)));
            const py1 = snapY(yForAlt(loFt));
            const ph = Math.max(minPx, py1 - py0);
            const inBand = sliceInBand(k, state.cloudBand);
            const a = inBand ? Math.min(0.88, 0.16 + cov * 0.72) : Math.min(0.14, cov * 0.12);
            ctx.fillStyle = inBand
              ? `rgba(186, 208, 238, ${a.toFixed(3)})`
              : `rgba(115, 138, 170, ${a.toFixed(3)})`;
            ctx.fillRect(px0, py0, pw, ph);
          }
        }
      }
    }

    // 3. Flight Plan Waypoints & Dotted Path (NO TERRAIN)
    if (hasRoute) {
      const wpts = state.simbrief.waypoints;

      // Vertical dashed waypoint lines + labels
      ctx.save();
      ctx.setLineDash([3, 3]);
      ctx.strokeStyle = "rgba(96, 165, 250, 0.34)";
      ctx.lineWidth = 1;
      for (const wp of wpts) {
        const x = xForNm(wp.distNm);
        ctx.beginPath();
        ctx.moveTo(x, padT);
        ctx.lineTo(x, padT + plotH);
        ctx.stroke();
      }
      ctx.restore();

      // Dotted trajectory line
      ctx.save();
      ctx.setLineDash([3, 4]);
      ctx.strokeStyle = "#5ec6ff";
      ctx.lineWidth = 2.2;
      ctx.beginPath();
      wpts.forEach((wp, idx) => {
        const x = xForNm(wp.distNm);
        const y = yForAlt(wp.altFt);
        if (idx === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      });
      ctx.stroke();
      ctx.restore();

      // Waypoint diamonds + Idents along bottom axis & track
      let lastLabelX = -100;
      ctx.font = "600 10.5px Segoe UI, sans-serif";
      ctx.textAlign = "center";
      for (let i = 0; i < wpts.length; i++) {
        const wp = wpts[i];
        const x = xForNm(wp.distNm);
        const y = yForAlt(wp.altFt);
        ctx.fillStyle = i === 0 || i === wpts.length - 1 ? "#ffffff" : "#60c5ff";
        ctx.beginPath();
        ctx.moveTo(x, y - 4);
        ctx.lineTo(x + 4, y);
        ctx.lineTo(x, y + 4);
        ctx.lineTo(x - 4, y);
        ctx.closePath();
        ctx.fill();

        if (i === 0 || i === wpts.length - 1 || x - lastLabelX >= 44) {
          ctx.fillStyle = i === 0 || i === wpts.length - 1 ? "#e6eef9" : "#9ec5f2";
          ctx.fillText(wp.ident, x, padT + plotH + 14);
          lastLabelX = x;
        }
      }
    } else {
      // Heading distance ticks (-80 .. +120 NM)
      ctx.font = "10.5px Segoe UI, sans-serif";
      ctx.fillStyle = "#8ea3bf";
      ctx.textAlign = "center";
      for (let d = -80; d <= 120; d += 40) {
        const x = xForNm(d);
        ctx.fillText(d === 0 ? "ACFT" : `${d > 0 ? "+" : ""}${d} NM`, x, padT + plotH + 14);
      }
    }

    // 4. Live Aircraft Position on Vertical Profile (ONLY when in session)
    if (state.simConnected && state.sessionActive && state.planeLat != null && state.planeLon != null) {
      const alt = state.planeAltFt != null ? state.planeAltFt : 0;
      const along = hasRoute ? projectPlaneAlongRoute() : 0;
      if (along != null) {
        const x = xForNm(along);
        const y = yForAlt(alt);
        ctx.save();
        ctx.translate(x, y);
        ctx.fillStyle = "#ffffff";
        ctx.strokeStyle = "#09111d";
        ctx.lineWidth = 1.2;
        ctx.beginPath();
        ctx.arc(0, 0, 5, 0, Math.PI * 2);
        ctx.fill();
        ctx.stroke();
        ctx.restore();
      }
    }

    // Baseline
    ctx.strokeStyle = "rgba(130, 165, 210, 0.25)";
    ctx.beginPath();
    ctx.moveTo(padL, padT + plotH + 0.5);
    ctx.lineTo(w - padR, padT + plotH + 0.5);
    ctx.stroke();
  }

  vCanvas.addEventListener("mousemove", (ev) => {
    if (!state.routeValid || !state.routeCols || !state.samplePts?.length) {
      vTooltip.hidden = true;
      return;
    }
    const rect = vCanvas.getBoundingClientRect();
    const padL = 56;
    const padR = 20;
    const padT = 14;
    const padB = 26;
    const plotW = Math.max(40, rect.width - padL - padR);
    const plotH = Math.max(40, rect.height - padT - padB);
    const mx = ev.clientX - rect.left;
    const my = ev.clientY - rect.top;
    if (mx < padL || mx > padL + plotW || my < padT || my > padT + plotH) {
      vTooltip.hidden = true;
      return;
    }
    const maxAlt = Math.max(
      kMaxAltFt,
      state.simbrief ? Math.ceil((state.simbrief.cruiseFt + 6000) / 10000) * 10000 : 40000
    );
    const fracX = (mx - padL) / plotW;
    const fracY = 1 - (my - padT) / plotH;
    const altFt = Math.round(fracY * maxAlt);
    const idx = Math.min(state.samplePts.length - 1, Math.max(0, Math.floor(fracX * state.samplePts.length)));
    const pt = state.samplePts[idx];
    const off = idx * kStrideFloats;

    let sliceK = 0;
    for (let k = 0; k < kWeatherSlices; k++) {
      const [lo, hi] = sliceHeightFt(k);
      if (altFt >= lo && altFt <= hi) {
        sliceK = k;
        break;
      }
    }
    const covPct = Math.round((state.routeCols[off + sliceK] || 0) * 100);
    const rain = (state.routeCols[off + kWeatherSlices] || 0).toFixed(2);
    vTooltip.innerHTML =
      `<b>${pt.distNm.toFixed(0)} NM</b> · ${altFt.toLocaleString()} ft<br>` +
      `Cloud: ${covPct}% · Precip: ${rain} mm/h`;
    vTooltip.style.left = `${Math.min(rect.width - 150, mx + 12)}px`;
    vTooltip.style.top = `${Math.max(4, my - 34)}px`;
    vTooltip.hidden = false;
  });

  vCanvas.addEventListener("mouseleave", () => {
    vTooltip.hidden = true;
  });

  window.addEventListener("resize", () => {
    renderVerticalProfile();
    maybeRequestRouteWeather();
  });

  // ---- UI Synchronization ----
  const elStatusDot = document.getElementById("statusDot");
  const elStatusMain = document.getElementById("statusMain");
  const elStatusSub = document.getElementById("statusSub");
  const elTeleAlt = document.getElementById("teleAlt");
  const elTeleGs = document.getElementById("teleGs");
  const elTeleHdg = document.getElementById("teleHdg");

  function updateStatusAndTelemetryUI() {
    let color = "red";
    let main = "DISCONNECTED";
    let sub = "Waiting for MSFS 2024...";
    if (!state.simConnected) {
      color = "red";
      main = "DISCONNECTED";
      sub = "Waiting for MSFS 2024...";
    } else if (!state.sessionActive) {
      color = "yellow";
      main = "CONNECTED";
      sub = "Not in session (menu/loading)";
    } else if (state.dataFetching || !state.dataReady) {
      color = "blue";
      main = "CONNECTED";
      sub = state.statusText || "Data fetching...";
    } else {
      color = "green";
      main = "CONNECTED";
      sub = state.statusText || "Ready · SimConnect Link Active";
    }

    elStatusDot.className = `status-dot ${color}`;
    elStatusMain.className = `status-main ${color}`;
    elStatusMain.textContent = main;
    elStatusSub.textContent = sub;

    if (state.simConnected && state.sessionActive && state.planeAltFt != null) {
      elTeleAlt.textContent = `${Math.round(state.planeAltFt).toLocaleString()} FT`;
      elTeleGs.textContent = `${Math.round(state.planeGsKt ?? 0)} KT`;
      const h = (((state.planeHdgDeg ?? 0) % 360) + 360) % 360;
      elTeleHdg.textContent = `${String(Math.round(h)).padStart(3, "0")}°`;
    } else {
      elTeleAlt.textContent = "--";
      elTeleGs.textContent = "--";
      elTeleHdg.textContent = "--";
    }

    const inSession = state.simConnected && state.sessionActive && state.planeLat != null && state.planeLon != null;
    document.getElementById("btnCenterPlane").disabled = !inSession;
    document.getElementById("btnFitRoute").disabled = !state.simbrief;

    const cap = state.cloudBand.charAt(0).toUpperCase() + state.cloudBand.slice(1);
    const mapSt = state.mapFetching ? "Fetching..." : (state.mapReady ? `Ready (${state.mapLabel})` : "Initializing...");
    document.getElementById("verticalMeta").textContent =
      `Unsmoothed NWP Columns · Cloud Filter: ${cap} · Global Map WX: ${mapSt}`;

    // Aircraft marker on map (ONLY show when in session)
    if (window._acMarker && mapLoaded) {
      if (inSession) {
        window._acMarker.setLngLat([state.planeLon, state.planeLat]).addTo(map);
        if (state.planeHdgDeg != null) window._acMarker.setRotation(state.planeHdgDeg);
        if (!state.hasCenteredPlaneOnce) {
          state.hasCenteredPlaneOnce = true;
          map.easeTo({ center: [state.planeLon, state.planeLat], zoom: 6.8, duration: 500 });
        }
      } else {
        window._acMarker.remove();
        state.hasCenteredPlaneOnce = false;
      }
    }

    // Dynamic injection status card + header ground water status next to current status
    const injCard = document.getElementById("injectionCard");
    const injBadge = document.getElementById("injBadge");
    const dynLabel = document.getElementById("dynLabel");
    const injWetSub = document.getElementById("injWetSub");
    const injWetVal = document.getElementById("injWetVal");
    const dynOn = Boolean(state.settings.dynamic_clouds);
    const wetActive = dynOn && state.settings.persistent_wetness;
    injCard.classList.toggle("active", dynOn);
    injBadge.classList.toggle("on", dynOn);
    injBadge.textContent = dynOn ? (state.hookActive ? "INJECTING" : "ARMED") : "STANDBY";
    dynLabel.textContent = dynOn ? "Active" : "Off";
    injWetSub.classList.toggle("active", wetActive);
    injWetVal.textContent = wetActive
      ? `${state.waterMm.toFixed(2)} mm (shader ${state.shaderWetness.toFixed(2)})`
      : "Standby";

    // UTC readout in settings
    const elUtc = document.getElementById("utcReadout");
    if (state.simUtcS > 0) {
      const d = new Date(state.simUtcS * 1000);
      elUtc.textContent = `Sim UTC: ${d.toISOString().slice(0, 16).replace("T", " ")}Z`;
    } else {
      elUtc.textContent = "Sim UTC: --";
    }
  }

  const kCloudBands = ["total", "low", "med", "high"];

  function applySettingsToControls() {
    const s = state.settings;
    document.getElementById("chkDynamic").checked = Boolean(s.dynamic_clouds);
    document.getElementById(s.provider >= 1 ? "radIcon" : "radGfs").checked = true;
    document.getElementById("iconSub").textContent = s.icon_eu ? "(EU 6.5km / Global)" : "(Global ~13km)";
    document.getElementById("chkIconEu").checked = Boolean(s.icon_eu);
    document.getElementById("chkSnow").checked = Boolean(s.inject_snow);
    document.getElementById("chkWetness").checked = Boolean(s.persistent_wetness);
    document.getElementById("chkFog").checked = Boolean(s.inject_fog ?? true);
    document.getElementById("chkAtmo").checked = Boolean(s.inject_atmosphere ?? true);
    document.getElementById("selNightFog").value = String(s.night_fog_mode ?? 1);
    document.getElementById("selAerosolMode").value = String(s.aerosol_mode ?? 0);
    document.getElementById("chkHistorical").checked = Boolean(s.historical);
    const inpSb = document.getElementById("inpSimbriefUser");
    if (document.activeElement !== inpSb) {
      inpSb.value = s.simbrief_user || "";
    }

    // Map layer & cloud altitude filter controls
    state.layers.precip = Boolean(s.map_layer_precip ?? true);
    state.layers.clouds = Boolean(s.map_layer_clouds ?? true);
    state.layers.snow = Boolean(s.map_layer_snow ?? true);
    document.getElementById("chkLayerPrecip").checked = state.layers.precip;
    document.getElementById("chkLayerClouds").checked = state.layers.clouds;
    document.getElementById("chkLayerSnow").checked = state.layers.snow;

    const bandIdx = Math.max(0, Math.min(3, Math.round(Number(s.map_cloud_band ?? 0))));
    state.cloudBand = kCloudBands[bandIdx] || "total";
    document.querySelectorAll(".band-btn").forEach((b) => {
      b.classList.toggle("active", b.dataset.band === state.cloudBand);
    });
    const cap = state.cloudBand.charAt(0).toUpperCase() + state.cloudBand.slice(1);
    document.getElementById("legendCloudLabel").textContent = `Clouds (${cap})`;
    document.getElementById("verticalMeta").textContent = `Unsmoothed NWP Columns · Cloud Filter: ${cap}`;

    const setSlider = (id, valId, v) => {
      const pct = Math.round(v * 100);
      document.getElementById(id).value = String(pct);
      document.getElementById(valId).textContent = `${pct}%`;
    };
    setSlider("sldScatter", "valScatter", s.scatter);
    setSlider("sldBlend", "valBlend", s.cell_blend);
    setSlider("sldSmooth", "valSmooth", s.grid_smooth);
    setSlider("sldStruct", "valStruct", s.cloud_structure);
    setSlider("sldBleed", "valBleed", s.vert_bleed);
    setSlider("sldMapSmooth", "valMapSmooth", s.map_smooth ?? 0.0);
    setSlider("sldSkyClarity", "valSkyClarity", s.sky_clarity ?? 0.5);
    setSlider("sldOzone", "valOzone", s.ozone_strength ?? 0.5);
    setSlider("sldHazeDensity", "valHazeDensity", s.haze_density ?? 0.5);
    setSlider("sldSunGlare", "valSunGlare", s.sun_glare ?? 0.5);
    setSlider("sldTwilightDark", "valTwilightDark", s.twilight_darken ?? 0.5);
    setSlider("sldMoonBright", "valMoonBright", s.moon_brightness ?? 0.5);
    syncLayerVisibility();
    renderWeatherLayers();
    renderVerticalProfile();
  }

  function pushSettingsPatch(patch) {
    Object.assign(state.settings, patch);
    postToHost({ cmd: "set_settings", ...state.settings });
    updateStatusAndTelemetryUI();
  }

  // Controls Event Wiring
  document.getElementById("chkDynamic").addEventListener("change", (e) => {
    pushSettingsPatch({ dynamic_clouds: e.target.checked });
  });
  document.getElementById("radGfs").addEventListener("change", (e) => {
    if (e.target.checked) pushSettingsPatch({ provider: 0 });
  });
  document.getElementById("radIcon").addEventListener("change", (e) => {
    if (e.target.checked) pushSettingsPatch({ provider: 1 });
  });

  document.getElementById("chkLayerPrecip").addEventListener("change", (e) => {
    state.layers.precip = e.target.checked;
    syncLayerVisibility();
    renderVerticalProfile();
    pushSettingsPatch({ map_layer_precip: e.target.checked });
  });
  document.getElementById("chkLayerClouds").addEventListener("change", (e) => {
    state.layers.clouds = e.target.checked;
    syncLayerVisibility();
    renderVerticalProfile();
    pushSettingsPatch({ map_layer_clouds: e.target.checked });
  });
  document.getElementById("chkLayerSnow").addEventListener("change", (e) => {
    state.layers.snow = e.target.checked;
    syncLayerVisibility();
    pushSettingsPatch({ map_layer_snow: e.target.checked });
  });

  document.querySelectorAll(".band-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      document.querySelectorAll(".band-btn").forEach((b) => b.classList.remove("active"));
      btn.classList.add("active");
      state.cloudBand = btn.dataset.band;
      const bandIdx = Math.max(0, kCloudBands.indexOf(state.cloudBand));
      const cap = state.cloudBand.charAt(0).toUpperCase() + state.cloudBand.slice(1);
      document.getElementById("legendCloudLabel").textContent = `Clouds (${cap})`;
      document.getElementById("verticalMeta").textContent = `Unsmoothed NWP Columns · Cloud Filter: ${cap}`;
      renderWeatherLayers();
      renderVerticalProfile();
      pushSettingsPatch({ map_cloud_band: bandIdx });
    });
  });

  document.getElementById("btnCenterPlane").addEventListener("click", () => {
    if (mapLoaded && state.planeLat != null && state.planeLon != null) {
      map.easeTo({ center: [state.planeLon, state.planeLat], zoom: 7, duration: 450 });
    }
  });
  document.getElementById("btnFitRoute").addEventListener("click", fitSimbriefRoute);

  // Settings Modal Controls
  const modal = document.getElementById("settingsModal");
  document.getElementById("btnOpenSettings").addEventListener("click", () => {
    modal.hidden = false;
  });
  document.getElementById("btnCloseSettings").addEventListener("click", () => {
    modal.hidden = true;
  });
  modal.addEventListener("click", (e) => {
    if (e.target === modal) modal.hidden = true;
  });

  document.getElementById("chkIconEu").addEventListener("change", (e) => {
    pushSettingsPatch({ icon_eu: e.target.checked });
    applySettingsToControls();
  });
  document.getElementById("chkSnow").addEventListener("change", (e) => {
    pushSettingsPatch({ inject_snow: e.target.checked });
  });
  document.getElementById("chkWetness").addEventListener("change", (e) => {
    pushSettingsPatch({ persistent_wetness: e.target.checked });
  });
  document.getElementById("chkFog").addEventListener("change", (e) => {
    pushSettingsPatch({ inject_fog: e.target.checked });
  });
  document.getElementById("chkAtmo").addEventListener("change", (e) => {
    pushSettingsPatch({ inject_atmosphere: e.target.checked });
  });
  document.getElementById("selNightFog").addEventListener("change", (e) => {
    pushSettingsPatch({ night_fog_mode: Number(e.target.value) });
  });
  document.getElementById("selAerosolMode").addEventListener("change", (e) => {
    pushSettingsPatch({ aerosol_mode: Number(e.target.value) });
  });
  document.getElementById("chkHistorical").addEventListener("change", (e) => {
    pushSettingsPatch({ historical: e.target.checked });
  });

  for (const [id, valId, key] of [
    ["sldScatter", "valScatter", "scatter"],
    ["sldBlend", "valBlend", "cell_blend"],
    ["sldSmooth", "valSmooth", "grid_smooth"],
    ["sldStruct", "valStruct", "cloud_structure"],
    ["sldBleed", "valBleed", "vert_bleed"],
    ["sldSkyClarity", "valSkyClarity", "sky_clarity"],
    ["sldOzone", "valOzone", "ozone_strength"],
    ["sldHazeDensity", "valHazeDensity", "haze_density"],
    ["sldSunGlare", "valSunGlare", "sun_glare"],
    ["sldTwilightDark", "valTwilightDark", "twilight_darken"],
    ["sldMoonBright", "valMoonBright", "moon_brightness"]
  ]) {
    document.getElementById(id).addEventListener("input", (e) => {
      const pct = Number(e.target.value);
      document.getElementById(valId).textContent = `${pct}%`;
      pushSettingsPatch({ [key]: pct / 100.0 });
    });
  }

  let mapSmoothTimer = null;
  document.getElementById("sldMapSmooth").addEventListener("input", (e) => {
    const pct = Number(e.target.value);
    document.getElementById("valMapSmooth").textContent = `${pct}%`;
    state.settings.map_smooth = pct / 100.0;
    renderWeatherLayers();
    clearTimeout(mapSmoothTimer);
    mapSmoothTimer = setTimeout(() => {
      pushSettingsPatch({ map_smooth: pct / 100.0 });
    }, 150);
  });

  let simbriefSaveTimer = null;
  document.getElementById("inpSimbriefUser").addEventListener("input", (e) => {
    const user = e.target.value.trim();
    state.settings.simbrief_user = user;
    clearTimeout(simbriefSaveTimer);
    simbriefSaveTimer = setTimeout(() => {
      pushSettingsPatch({ simbrief_user: user });
    }, 300);
  });
  document.getElementById("inpSimbriefUser").addEventListener("change", (e) => {
    clearTimeout(simbriefSaveTimer);
    const user = e.target.value.trim();
    pushSettingsPatch({ simbrief_user: user });
  });
  document.getElementById("inpSimbriefUser").addEventListener("keydown", (e) => {
    if (e.key === "Enter") {
      e.preventDefault();
      triggerSimbriefFetch();
    }
  });

  function triggerSimbriefFetch() {
    clearTimeout(simbriefSaveTimer);
    const user = document.getElementById("inpSimbriefUser").value.trim();
    state.settings.simbrief_user = user;
    document.getElementById("sbSettingsStatus").textContent = "Fetching latest SimBrief OFP...";
    document.getElementById("sbMiniMeta").textContent = "Fetching OFP...";
    postToHost({ cmd: "fetch_simbrief", user });
  }

  document.getElementById("btnFetchSimbrief").addEventListener("click", triggerSimbriefFetch);
  document.getElementById("btnQuickSimbrief").addEventListener("click", () => {
    if ((state.settings.simbrief_user || "").trim()) triggerSimbriefFetch();
    else modal.hidden = false;
  });
  document.getElementById("btnClearSimbrief").addEventListener("click", () => {
    state.simbrief = null;
    state.routeValid = false;
    state.routeCols = null;
    document.getElementById("sbMiniRoute").textContent = "No flight plan loaded";
    document.getElementById("sbMiniMeta").textContent = "Cleared";
    document.getElementById("sbSettingsStatus").textContent = "Flight plan cleared.";
    postToHost({ cmd: "clear_simbrief" });
    renderSimbriefOnMap();
    renderVerticalProfile();
  });
    document.getElementById("btnOpenLogs").addEventListener("click", () => {
    postToHost({ cmd: "open_logs" });
  });

  // ---- Presets (Built-in + Custom + Export / Import JSON) ----
  const kPresetKeys = [
    "inject_fog", "inject_atmosphere", "night_fog_mode", "aerosol_mode",
    "sky_clarity", "ozone_strength", "haze_density", "sun_glare",
    "twilight_darken", "moon_brightness",
    "scatter", "cell_blend", "grid_smooth", "cloud_structure", "vert_bleed"
  ];
  const kBuiltinPresets = [
    {
      id: "builtin:default",
      name: "Default (Balanced Realistic)",
      builtin: true,
      values: {
        inject_fog: true, inject_atmosphere: true, night_fog_mode: 1, aerosol_mode: 0,
        sky_clarity: 0.50, ozone_strength: 0.50, haze_density: 0.50, sun_glare: 0.50,
        twilight_darken: 0.50, moon_brightness: 0.50,
        scatter: 1.0, cell_blend: 0.75, grid_smooth: 0.30, cloud_structure: 1.0, vert_bleed: 0.0
      }
    },
    {
      id: "builtin:alpine",
      name: "Crisp Alpine / High Visibility",
      builtin: true,
      values: {
        inject_fog: true, inject_atmosphere: true, night_fog_mode: 1, aerosol_mode: 1,
        sky_clarity: 0.35, ozone_strength: 0.60, haze_density: 0.25, sun_glare: 0.40,
        twilight_darken: 0.55, moon_brightness: 0.50,
        scatter: 1.0, cell_blend: 0.75, grid_smooth: 0.30, cloud_structure: 1.0, vert_bleed: 0.0
      }
    },
    {
      id: "builtin:summer",
      name: "Hazy Summer / Mediterranean",
      builtin: true,
      values: {
        inject_fog: true, inject_atmosphere: true, night_fog_mode: 1, aerosol_mode: 2,
        sky_clarity: 0.55, ozone_strength: 0.65, haze_density: 0.68, sun_glare: 0.65,
        twilight_darken: 0.45, moon_brightness: 0.55,
        scatter: 1.0, cell_blend: 0.75, grid_smooth: 0.30, cloud_structure: 1.0, vert_bleed: 0.0
      }
    },
    {
      id: "builtin:arid",
      name: "Arid Desert / Warm Dust",
      builtin: true,
      values: {
        inject_fog: true, inject_atmosphere: true, night_fog_mode: 1, aerosol_mode: 3,
        sky_clarity: 0.45, ozone_strength: 0.75, haze_density: 0.62, sun_glare: 0.70,
        twilight_darken: 0.50, moon_brightness: 0.50,
        scatter: 1.0, cell_blend: 0.75, grid_smooth: 0.30, cloud_structure: 1.0, vert_bleed: 0.0
      }
    },
    {
      id: "builtin:darknight",
      name: "Dark Realistic Nights",
      builtin: true,
      values: {
        inject_fog: true, inject_atmosphere: true, night_fog_mode: 1, aerosol_mode: 0,
        sky_clarity: 0.50, ozone_strength: 0.65, haze_density: 0.45, sun_glare: 0.50,
        twilight_darken: 0.85, moon_brightness: 0.25,
        scatter: 1.0, cell_blend: 0.75, grid_smooth: 0.30, cloud_structure: 1.0, vert_bleed: 0.0
      }
    }
  ];
  let customPresets = [];

  function extractCurrentPresetValues() {
    const out = {};
    for (const k of kPresetKeys) out[k] = state.settings[k];
    return out;
  }

  function sanitizePresetValues(raw) {
    if (!raw || typeof raw !== "object") return null;
    const out = {};
    let count = 0;
    for (const k of kPresetKeys) {
      if (raw[k] !== undefined) {
        out[k] = raw[k];
        count++;
      }
    }
    return count > 0 ? out : null;
  }

  function allPresets() {
    return [...kBuiltinPresets, ...customPresets];
  }

  function renderPresetSelect(selectId) {
    const sel = document.getElementById("selPreset");
    const prev = selectId || sel.value || kBuiltinPresets[0].id;
    sel.innerHTML = "";
    const gBuilt = document.createElement("optgroup");
    gBuilt.label = "Built-in Presets";
    for (const p of kBuiltinPresets) {
      const opt = document.createElement("option");
      opt.value = p.id;
      opt.textContent = p.name;
      gBuilt.appendChild(opt);
    }
    sel.appendChild(gBuilt);
    if (customPresets.length > 0) {
      const gCust = document.createElement("optgroup");
      gCust.label = "Custom Presets";
      for (const p of customPresets) {
        const opt = document.createElement("option");
        opt.value = p.id;
        opt.textContent = p.name;
        gCust.appendChild(opt);
      }
      sel.appendChild(gCust);
    }
    sel.value = allPresets().some((p) => p.id === prev) ? prev : kBuiltinPresets[0].id;
    const cur = allPresets().find((p) => p.id === sel.value);
    document.getElementById("btnDeletePreset").disabled = !cur || Boolean(cur.builtin);
  }

  function persistCustomPresets() {
    postToHost({ cmd: "save_presets", json: JSON.stringify(customPresets, null, 2) });
  }

  function applyPresetObject(p, note) {
    if (!p || !p.values) return;
    const clean = sanitizePresetValues(p.values);
    if (!clean) return;
    pushSettingsPatch(clean);
    applySettingsToControls();
    document.getElementById("presetStatus").textContent = note || `Applied preset: ${p.name}`;
  }

  document.getElementById("selPreset").addEventListener("change", () => {
    const cur = allPresets().find((p) => p.id === document.getElementById("selPreset").value);
    document.getElementById("btnDeletePreset").disabled = !cur || Boolean(cur.builtin);
  });

  document.getElementById("btnApplyPreset").addEventListener("click", () => {
    const id = document.getElementById("selPreset").value;
    const p = allPresets().find((x) => x.id === id);
    if (p) applyPresetObject(p);
  });

  document.getElementById("btnSavePreset").addEventListener("click", () => {
    const inp = document.getElementById("inpPresetName");
    const name = inp.value.trim();
    if (!name) {
      document.getElementById("presetStatus").textContent = "Enter a preset name first.";
      inp.focus();
      return;
    }
    const existing = customPresets.find((p) => p.name.toLowerCase() === name.toLowerCase());
    const values = extractCurrentPresetValues();
    let targetId;
    if (existing) {
      existing.name = name;
      existing.values = values;
      targetId = existing.id;
    } else {
      targetId = `custom:${Date.now()}`;
      customPresets.push({ id: targetId, name, builtin: false, values });
    }
    inp.value = "";
    persistCustomPresets();
    renderPresetSelect(targetId);
    document.getElementById("presetStatus").textContent = `Saved custom preset: ${name}`;
  });

  document.getElementById("btnDeletePreset").addEventListener("click", () => {
    const id = document.getElementById("selPreset").value;
    const idx = customPresets.findIndex((p) => p.id === id);
    if (idx < 0) return;
    const removed = customPresets.splice(idx, 1)[0];
    persistCustomPresets();
    renderPresetSelect(kBuiltinPresets[0].id);
    document.getElementById("presetStatus").textContent = `Deleted preset: ${removed.name}`;
  });

  document.getElementById("btnExportPreset").addEventListener("click", () => {
    const nameInput = document.getElementById("inpPresetName").value.trim();
    const cur = allPresets().find((p) => p.id === document.getElementById("selPreset").value);
    const name = nameInput || (cur && !cur.builtin ? cur.name : "ClearStreamWX_Preset");
    const payload = {
      format: "clearstream_wx_preset",
      version: 1,
      name,
      values: extractCurrentPresetValues()
    };
    postToHost({ cmd: "export_preset", name, json: JSON.stringify(payload, null, 2) });
  });

  document.getElementById("btnImportPreset").addEventListener("click", () => {
    postToHost({ cmd: "import_preset" });
  });

  renderPresetSelect();

  // ---- Markdown Release Notes Renderer & Update Modal ----
  function escapeHtml(s) {
    return String(s)
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function renderInlineMd(raw) {
    let s = escapeHtml(raw);
    s = s.replace(/`([^`]+)`/g, "<code>$1</code>");
    s = s.replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>");
    s = s.replace(/\*([^*]+)\*/g, "<em>$1</em>");
    s = s.replace(/\[([^\]]+)\]\((https:\/\/[^\s)]+)\)/g, '<a href="$2" data-ext-url="$2">$1</a>');
    return s;
  }

  function renderMarkdown(md) {
    const lines = String(md || "").replace(/\r\n?/g, "\n").split("\n");
    const out = [];
    let inList = null; // "ul" | "ol"
    let inPre = false;
    let preLines = [];
    const closeList = () => {
      if (inList) {
        out.push(`</${inList}>`);
        inList = null;
      }
    };

    for (const line of lines) {
      if (line.trim().startsWith("```")) {
        closeList();
        if (!inPre) {
          inPre = true;
          preLines = [];
        } else {
          out.push(`<pre><code>${escapeHtml(preLines.join("\n"))}</code></pre>`);
          inPre = false;
        }
        continue;
      }
      if (inPre) {
        preLines.push(line);
        continue;
      }
      const trimmed = line.trim();
      if (!trimmed) {
        closeList();
        continue;
      }
      if (/^---+$/.test(trimmed)) {
        closeList();
        out.push("<hr />");
        continue;
      }
      const h = trimmed.match(/^(#{1,3})\s+(.*)$/);
      if (h) {
        closeList();
        const lvl = h[1].length;
        out.push(`<h${lvl}>${renderInlineMd(h[2])}</h${lvl}>`);
        continue;
      }
      const bq = trimmed.match(/^>\s?(.*)$/);
      if (bq) {
        closeList();
        out.push(`<blockquote>${renderInlineMd(bq[1])}</blockquote>`);
        continue;
      }
      const ul = trimmed.match(/^[-*+]\s+(.*)$/);
      if (ul) {
        if (inList !== "ul") {
          closeList();
          inList = "ul";
          out.push("<ul>");
        }
        out.push(`<li>${renderInlineMd(ul[1])}</li>`);
        continue;
      }
      const ol = trimmed.match(/^\d+\.\s+(.*)$/);
      if (ol) {
        if (inList !== "ol") {
          closeList();
          inList = "ol";
          out.push("<ol>");
        }
        out.push(`<li>${renderInlineMd(ol[1])}</li>`);
        continue;
      }
      closeList();
      out.push(`<p>${renderInlineMd(trimmed)}</p>`);
    }
    if (inPre) out.push(`<pre><code>${escapeHtml(preLines.join("\n"))}</code></pre>`);
    closeList();
    return out.join("\n");
  }

  const updateModal = document.getElementById("updateModal");
  const updateCheckText = document.getElementById("updateCheckText");
  let latestReleaseUrl = "https://github.com/KalapoP812/ClearStreamWX/releases/latest";

  document.getElementById("btnCheckUpdates").addEventListener("click", () => {
    updateCheckText.textContent = "Checking GitHub...";
    postToHost({ cmd: "check_updates" });
  });
  document.getElementById("btnCloseUpdate").addEventListener("click", () => {
    updateModal.hidden = true;
  });
  document.getElementById("btnDismissUpdate").addEventListener("click", () => {
    updateModal.hidden = true;
  });
  updateModal.addEventListener("click", (e) => {
    if (e.target === updateModal) updateModal.hidden = true;
  });
  document.getElementById("btnOpenRelease").addEventListener("click", () => {
    postToHost({ cmd: "open_url", url: latestReleaseUrl });
  });
  document.getElementById("updBody").addEventListener("click", (e) => {
    const a = e.target.closest("a[data-ext-url]");
    if (a) {
      e.preventDefault();
      postToHost({ cmd: "open_url", url: a.getAttribute("data-ext-url") });
    }
  });

  // Host Message Receiver
  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.addEventListener("message", (event) => {
      const msg = event.data;
      if (!msg || typeof msg !== "object") return;

      if (msg.type === "telemetry") {
        state.simConnected = Boolean(msg.sim_connected);
        state.sessionActive = Boolean(msg.session_active);
        state.hookActive = Boolean(msg.hook_active);
        state.dataFetching = Boolean(msg.data_fetching);
        state.dataReady = Boolean(msg.data_ready);
        state.mapFetching = Boolean(msg.map_fetching);
        state.mapReady = Boolean(msg.map_ready);
        state.mapLabel = msg.map_label || "";
        state.planeLat = msg.plane_lat;
        state.planeLon = msg.plane_lon;
        state.planeAltFt = msg.plane_alt_ft;
        state.planeGsKt = msg.plane_gs_kt;
        state.planeHdgDeg = msg.plane_hdg_deg;
        state.simUtcS = msg.sim_utc_s;
        state.waterMm = msg.water_mm || 0;
        state.shaderWetness = msg.shader_wetness || 0;
        state.statusText = msg.status_text || "";
        if (msg.settings) {
          Object.assign(state.settings, msg.settings);
          applySettingsToControls();
        }
        updateStatusAndTelemetryUI();
        maybeRequestRouteWeather(false);
        renderVerticalProfile();
      } else if (msg.type === "map_wx" && msg.b64) {
        const parsed = parseMapWxBinary(msg.b64);
        if (parsed) {
          state.mapWx = parsed;
          renderWeatherLayers();
        }
      } else if (msg.type === "route_wx") {
        state.routeValid = Boolean(msg.valid && msg.cols_b64);
        if (state.routeValid) {
          const bytes = decodeBase64ToBytes(msg.cols_b64);
          state.routeCols = new Float32Array(bytes.buffer, bytes.byteOffset, bytes.byteLength / 4);
        }
        renderVerticalProfile();
      } else if (msg.type === "simbrief") {
        if (msg.ok && msg.payload) {
          const parsed = parseSimbriefJson(msg.payload);
          if (parsed) {
            state.simbrief = parsed;
            const fl = Math.round(parsed.cruiseFt / 100);
            const summary = `${parsed.origin} → ${parsed.dest}`;
            const meta = `${parsed.aircraft ? parsed.aircraft + " · " : ""}FL${fl} · ${Math.round(parsed.totalNm)} NM · ${parsed.waypoints.length} WPTs`;
            document.getElementById("sbMiniRoute").textContent = summary;
            document.getElementById("sbMiniMeta").textContent = meta;
            document.getElementById("sbSettingsStatus").textContent = `Loaded ${summary} (${meta})`;
            renderSimbriefOnMap();
            if (!state.hasFittedRouteOnce || !msg.cached) {
              state.hasFittedRouteOnce = true;
              fitSimbriefRoute();
            }
            maybeRequestRouteWeather(true);
            renderVerticalProfile();
          } else {
            document.getElementById("sbSettingsStatus").textContent = "Could not parse waypoints from SimBrief OFP.";
          }
        } else {
          document.getElementById("sbSettingsStatus").textContent = msg.error || "Failed to fetch SimBrief OFP.";
          document.getElementById("sbMiniMeta").textContent = msg.error || "Fetch failed";
        }
      } else if (msg.type === "presets_loaded" && msg.json) {
        try {
          const arr = JSON.parse(msg.json);
          if (Array.isArray(arr)) {
            customPresets = arr
              .filter((p) => p && typeof p.name === "string" && sanitizePresetValues(p.values))
              .map((p, i) => ({
                id: typeof p.id === "string" ? p.id : `custom:${Date.now()}_${i}`,
                name: p.name.trim() || `Preset ${i + 1}`,
                builtin: false,
                values: sanitizePresetValues(p.values)
              }));
            renderPresetSelect();
          }
        } catch (_) {}
      } else if (msg.type === "preset_io") {
        const el = document.getElementById("presetStatus");
        if (msg.action === "export") {
          el.textContent = msg.ok ? `Exported preset to ${msg.file}` : (msg.error || "Export failed.");
        } else if (msg.action === "import") {
          if (msg.ok && msg.json) {
            try {
              const obj = JSON.parse(msg.json);
              const vals = sanitizePresetValues(obj.values || obj);
              if (!vals) {
                el.textContent = "Invalid preset JSON file.";
              } else {
                const baseName = (typeof obj.name === "string" && obj.name.trim())
                  ? obj.name.trim()
                  : String(msg.file || "Imported Preset").replace(/\.json$/i, "");
                const existing = customPresets.find((p) => p.name.toLowerCase() === baseName.toLowerCase());
                let targetId;
                if (existing) {
                  existing.values = vals;
                  targetId = existing.id;
                } else {
                  targetId = `custom:${Date.now()}`;
                  customPresets.push({ id: targetId, name: baseName, builtin: false, values: vals });
                }
                persistCustomPresets();
                renderPresetSelect(targetId);
                applyPresetObject({ name: baseName, values: vals }, `Imported & applied: ${baseName}`);
              }
            } catch (_) {
              el.textContent = "Could not parse preset JSON.";
            }
          } else {
            el.textContent = msg.error || "Import failed.";
          }
        }
      } else if (msg.type === "update_info") {
        const cur = msg.current || "0.1.3";
        if (msg.ok && msg.release) {
          const rel = msg.release;
          const tag = rel.tag_name || "";
          latestReleaseUrl = rel.html_url || "https://github.com/KalapoP812/ClearStreamWX/releases/latest";
          if (msg.has_update) {
            document.getElementById("updBadge").textContent = `v${cur} → ${tag}`;
            document.getElementById("updSubTitle").textContent = rel.name || `ClearStream WX ${tag}`;
            document.getElementById("updBody").innerHTML = renderMarkdown(rel.body || "No release notes provided.");
            updateCheckText.textContent = `Update available: ${tag}`;
            updateModal.hidden = false;
          } else if (msg.manual) {
            updateCheckText.textContent = `Up to date (v${cur})`;
          } else {
            updateCheckText.textContent = "";
          }
        } else if (msg.manual) {
          updateCheckText.textContent = msg.error || "Update check failed";
        }
      }
    });
  }

  function refreshAfterFocus() {
    if (typeof map !== "undefined" && map) {
      map.resize();
      if (mapLoaded) renderWeatherLayers();
    }
    renderVerticalProfile();
  }
  window.addEventListener("focus", refreshAfterFocus);
  document.addEventListener("visibilitychange", () => {
    if (!document.hidden) refreshAfterFocus();
  });

  updateStatusAndTelemetryUI();
  renderVerticalProfile();
  postToHost({ cmd: "ready" });
})();
