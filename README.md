# ClearStream WX (`v0.5.0` Beta)

Standalone **dynamic live weather cloud, precipitation, volumetric fog/mist/haze, atmosphere scattering, snow cover, and ground wetness injector** + **interactive weather map companion app** for **Microsoft Flight Simulator 2024**, powered by **NOAA GFS** and **DWD ICON**.

> [!IMPORTANT]
> **True Dynamic Weather — Not a Global Preset**
> ClearStream WX does **not** apply a static global weather preset. It downloads real-world Numerical Weather Prediction (NWP) 3D model grids and continuously generates spatially varying `256×256×32` cloud volume maps and `256×256` surface precipitation maps locked to real-world coordinates around your aircraft as you fly.

> [!WARNING]
> **Beta Software (`v0.5`)**
> ClearStream WX is in early **beta** and may still contain bugs or rough edges:
> - **DWD ICON** downloads large icosahedral coordinate/height tables and multi-level GRIB2 grids on startup or region switches, so **ICON takes noticeably longer to initialize** than NOAA GFS (especially on first load or when switching into ICON-EU).
> - Some edge cases during rapid movements, weather transitions, or simulator updates may still occur. Check `%LOCALAPPDATA%\ClearStreamWX\clearstream.log` if anything looks off.

> [!NOTE]
> Sometimes the simulator's weather engine may not immediately reflect the real world weather conditions. This is **not a bug in ClearStream WX**; both NOAA GFS and DWD ICON are **forecast models** that may differ from the current observed weather. ClearStream WX will always display the latest forecast data available from the selected provider.

> [!NOTE]
> **Known Limitation — Volumetric Fog, Mist & Haze at Night (City Light Pollution & Light Sprites)**
> - **City Light Pollution:** MSFS 2024's aerial-perspective atmosphere buffer (`CBufferSkyAtmosphereConstant_Z`) only computes in-scattering from the **sun and moon** — it has no city light-pollution scattering term. At night over lit cities, higher Mie haze/fog extinction attenuates the horizon glow (making the lower horizon darker), while lowering extinction preserves the city glow at the cost of higher night-time visibility.
> - **Night Light Bulb Sprites:** MSFS 2024 draws street, city, and airport light sprites (`ph_billboard_lights` / `ph_macro_lights`) in a post-cloud forward pass that only samples the **volumetric cloud frustum** and never reads `CBufferSkyAtmosphereConstant_Z` or the aerial-perspective LUT. Because ClearStream WX is 100% shader-clean (never patches MSFS shaders), heavy night fog from `CBufferSkyAtmosphereConstant_Z` alone cannot obscure those light bulb sprites.
> - Use the **Night Fog / Haze Behavior** setting (`Stock Blend`, `Balanced`, or `Full Physical`) to choose the trade-off you prefer.
---

## Key Features

- **Shader-Clean Injection:** Injects directly into MSFS 2024's weather-map GPU textures via ReShade's D3D12 Add-on API without modifying or patching game shaders.
- **Instant & Clean-Exit Restore:** Toggling dynamic injection off, leaving a flight session, or closing `ClearStreamWX.exe` restores MSFS 2024's stock live weather maps from GPU backup.
- **Interactive Global Weather Map:** Built-in MapLibre GL + OpenFreeMap companion UI displaying global **Precipitation**, **Clouds** (`Total / Low / Med / High` band filter), and **Snow Cover**, with zoom-adaptive resolution and an adjustable **Map Smoothing** slider (`0%` raw NWP cells to `100%` smoothed).
- **Vertical Weather Profile & SimBrief OFP:** Automatically refreshes your latest SimBrief flight plan (`OFP`) on launch (plus a manual **Refresh** button), plots the route and waypoints on the map, and renders a full-route (or heading-ahead) 3D vertical cross-section up to `48,000 ft` for both **NOAA GFS** (20 pressure levels) and **DWD ICON** (18 model levels).
- **Volumetric Fog, Mist & Haze:** Drives MSFS 2024's SkyAtmosphere / aerial-perspective pipeline (`CBufferSkyAtmosphereConstant_Z`) from both **NOAA GFS** (`VIS`, `RH`, `TMP`, `PRATE`, low cloud) and **DWD ICON** (`RELHUM_2M`, `T_2M`, `TOT_PREC`, surface cloud) with smooth log-space spatial/temporal transitions, distant-mountain blending (`ps_deferredRendering`), and a configurable **Night Fog / Haze Behavior** mode (`Stock Blend`, `Balanced`, or `Full Physical`).
- **Atmosphere & Visibility Tuning:** Replaces stock MSFS sky coefficients with 95-wavelength fitted Bodhaine Rayleigh scattering (with live temperature air-density scaling), latitude/season-scaled Serdyuchenko ozone absorption, Angstrom spectral aerosol haze, and full user tuning:
  - **Aerosol Air Mass Profile:** `Auto (Climate & Weather)` (automatically adapts between Clean Maritime, Continental, and Arid/Dust with rain washout), or manual lock.
  - **Sky Clarity (Rayleigh)**, **Ozone / Sunset Richness**, **Haze Density Scale** (`0.25×`–`2.0×`), **Sun Glare / Halo (Mie $g$)**, **Twilight Sky Darkening**, and **Night Moonlight Brightness** (with overcast dimming).
- **Atmosphere & Cloud Presets (Export / Import):** Includes 5 curated built-in presets (*Default*, *Crisp Alpine*, *Hazy Summer*, *Arid Desert*, *Dark Realistic Nights*), custom preset saving/deleting (`presets.json`), and native Windows **Export / Import `.json`** sharing.
- **Live & Historical Time:** Supports real-time forecasts as well as **24h Historical Weather** synced to the simulator's UTC clock (`ZULU TIME`).
- **ICON Snow Cover Injection (Experimental):** Replaces MSFS 2024's snow cover with DWD ICON `H_SNOW` data (`ch_snowIceBlend`).
- **Persistent Ground Wetness & Drying:** Models paved-surface moisture accumulation and realistic weather-driven evaporation using past 6-hour `TOT_PREC` and live temperature, humidity, wind, cloud cover, and solar elevation (`cb1[26].w`), with smooth bidirectional distance-driven transitions when flying between wet and dry regions and automatic yield to stock wetness whenever stock is wetter.
- **Auto-Update Checker:** Checks GitHub Releases on launch (and via **Check for Updates** in Settings) and displays Markdown release notes when a newer version is available.

---

## Weather Providers

1. **NOAA GFS (`0.25°` Global)**
   - **Coverage:** Global (`~28 km` horizontal grid, 6-hourly cycles with hourly forecast interpolation).
   - **Data source:** NOAA GFS GRIB2 on AWS Open Data (`noaa-gfs-bdp-pds`).
   - **Best for:** Fast startup and worldwide flights.
2. **DWD ICON (Global `~13 km` + Optional `ICON-EU 0.0625°`)**
   - **Coverage:** Global (`~13 km` icosahedral grid) with automatic **ICON-EU (`~6.5 km`)** high-resolution switching over Europe when enabled.
   - **Data source:** DWD Open Data (`opendata.dwd.de`).
   - **Best for:** Higher-resolution European and global cloud/precipitation detail (takes longer to download and build caches than GFS).

---

## Installation

1. **Install ReShade (with Add-on Support):**
   - Download **ReShade with full add-on support** from [reshade.me](https://reshade.me/) and install it for **Microsoft Flight Simulator 2024**.
2. **Copy ClearStream WX Files:**
   - Place `ClearStreamWX.addon64` in your MSFS 2024 executable folder (the same directory as ReShade's `dxgi.dll`).
   - Place `ClearStreamWX.exe` together with its `ui\` folder (and `WebView2Loader.dll` if present) in any folder you prefer (requires Microsoft Edge WebView2 Runtime, pre-installed on Windows 11 and most Windows 10 systems).
3. **Enable Live Weather in MSFS 2024:**
   - Ensure MSFS 2024's weather mode is set to **Live Weather** so the simulator's volumetric cloud and precipitation pipeline is active for ClearStream WX to populate.

---

## How to Use

1. Launch `ClearStreamWX.exe` (before or alongside MSFS 2024).
2. Start MSFS 2024 and **spawn into an aircraft** (the status light transitions from Red `DISCONNECTED` -> Yellow `CONNECTED (Menu)` -> Blue `FETCHING` -> Green `READY`).
3. Toggle **Dynamic Injection** on in the top-left card to begin live injection into the simulator.
4. Use **Weather Layers** to toggle **Precipitation**, **Clouds** (`Total / Low / Med / High`), **Snow Cover**, and adjust **Map Smoothing** (`0%` raw grid cells to `100%` smoothed).
5. Choose your **Source Provider** (`NOAA GFS` or `DWD ICON`), and optionally enter your **SimBrief Username** in **Settings** (or click **Refresh** in the SimBrief card) to display your route and 3D vertical weather profile.
6. Open **Settings** (top right) to configure **ICON-EU**, **Snow Cover Injection**, **Persistent Ground Wetness**, **Volumetric Fog, Mist & Haze**, **Atmosphere & Sky Scattering**, **24h Historical Weather**, **Night Fog / Haze Behavior**, **Twilight Sky Darkening**, and cloud-shaping sliders:
   - **Cloud Scatter (default `100%`):** Controls the balance between broad frontal bands/decks (`0%`) and smaller convective cells (`100%`).
   - **Cell Blending (default `75%`):** Smooths transitions from one NWP grid cell to the next.
   - **Grid Smoothing (default `30%`):** Applies spatial smoothing across grid cells to reduce blocky edges, especially in overcast conditions.
   - **Cloud Structure (default `100%`):** Blends between raw NWP coverage (`0%`, scattered/popcorn clouds) and full mesoscale clustering (`100%`, coherent decks, bands, and gaps).
   - **Vertical Bleed (default `0%`):** Bleeds cloud density into adjacent vertical slices (`0%` = strict model thickness, up to `100%` = `1.0×` bleed).
7. Logs and configuration are stored in `%LOCALAPPDATA%\ClearStreamWX\` (`clearstream.log` is cleared automatically on launch; click **Open Logs & Config Folder** in Settings to open it).

---

## Building from Source

### Prerequisites
- Windows 10/11 (x64)
- Visual Studio 2022 / MSVC Build Tools (C++20)
- CMake `3.20+` and Ninja (or Visual Studio generator)
- **Microsoft Flight Simulator 2024 SDK** (for `SimConnect.h` / `SimConnect.lib`)
- **Microsoft WebView2 SDK** (optional auto-detected or via NuGet/build `third_party`)

### Configure & Build
Set the `MSFS2024_SDK` environment variable to your MSFS 2024 SDK root (or pass `-DMSFS2024_SDK=...` directly):

```powershell
cmake -S . -B build -G Ninja -DMSFS2024_SDK="C:\MSFS 2024 SDK"
cmake --build build
```

Outputs are written to `build\bin\ClearStreamWX.addon64`, `build\bin\ClearStreamWX.exe`, and `build\bin\ui\`.

---

## About & Credits

- **Origin:** The name **ClearStream WX** comes from the goal of creating a weather add-on with **smooth, uninterrupted weather transitions**.
- **Development:** This project was developed with the help of AI.
- **Weather Data & Map Attribution:**
  - **DWD ICON / ICON-EU:** Weather model data provided by **Deutscher Wetterdienst (DWD)** ([opendata.dwd.de](https://opendata.dwd.de/)) under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
  - **NOAA GFS:** Global Forecast System data provided by **NOAA / NCEP** via AWS Open Data.
  - **Base Map:** MapLibre GL JS with [OpenFreeMap](https://openfreemap.org/) / OpenMapTiles and [OpenStreetMap](https://www.openstreetmap.org/copyright) contributors.

---

## License

Licensed under the [MIT License](LICENSE).
