# ClearStream WX (`v0.2.0` Beta)

Standalone **dynamic live weather cloud, precipitation, snow cover, and ground wetness injector** for **Microsoft Flight Simulator 2024**, powered by **NOAA GFS** and **DWD ICON**.

> [!IMPORTANT]
> **True Dynamic Weather — Not a Global Preset**
> ClearStream WX does **not** apply a static global weather preset. It downloads real-world Numerical Weather Prediction (NWP) 3D model grids and continuously generates spatially varying `256×256×32` cloud volume maps and `256×256` surface precipitation maps locked to real-world coordinates around your aircraft as you fly.

> [!WARNING]
> **Beta Software (`v0.2`)**
> ClearStream WX is in early **beta** and may still contain bugs or rough edges:
> - **DWD ICON** downloads large icosahedral coordinate/height tables and multi-level GRIB2 grids on startup or region switches, so **ICON takes noticeably longer to initialize** than NOAA GFS (especially on first load or when switching into ICON-EU).
> - Some edge cases during rapid movements, weather transitions, or simulator updates may still occur. Check `%LOCALAPPDATA%\ClearStreamWX\clearstream.log` if anything looks off.

> [!NOTE]
> Sometimes the simulator's weather engine may not immediately reflect the real world weather conditions. This is **not a bug in ClearStream WX**; both NOAA GFS and DWD ICON are **forecast models** that may differ from the current observed weather. ClearStream WX will always display the latest forecast data available from the selected provider.
---

## Key Features

- **Shader-Clean Injection:** Injects directly into MSFS 2024's weather-map GPU textures via ReShade's D3D12 Add-on API without modifying or patching game shaders.
- **Instant Restore:** Toggling dynamic injection off (or leaving a flight session) restores MSFS 2024's stock live weather maps from GPU backup.
- **Live & Historical Time:** Supports real-time forecasts as well as **24h Historical Weather** synced to the simulator's UTC clock (`ZULU TIME`).
- **ICON Snow Cover Injection (Experimental):** Replaces MSFS 2024's snow cover with DWD ICON `H_SNOW` data (`ch_snowIceBlend`).
- **Persistent Ground Wetness & Drying (Experimental):** Models surface moisture accumulation and weather-driven evaporation using past 6-hour `TOT_PREC` and live temperature, humidity, wind, cloud cover, and solar elevation (`cb1[26].w`).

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
   - Place `ClearStreamWX.exe` in any folder you prefer (no installation required).
3. **Enable Live Weather in MSFS 2024:**
   - Ensure MSFS 2024's weather mode is set to **Live Weather** so the simulator's volumetric cloud and precipitation pipeline is active for ClearStream WX to populate.

---

## How to Use

1. Launch `ClearStreamWX.exe` (before or alongside MSFS 2024).
2. Start MSFS 2024 and **spawn into an aircraft** (ClearStream WX stays in standby while in the menus).
3. In `ClearStreamWX.exe`, check **Enable Dynamic Cloud & Precipitation Injection**.
4. Choose your **Weather provider** (`NOAA GFS` or `DWD ICON`), and optionally toggle:
   - **Use ICON-EU (0.0625°) in Europe** (when DWD ICON is selected)
   - **24h Historical Weather (follow sim UTC clock)**
5. Adjust cloud structure to taste:
   - **Cloud scatter (default `100%`):** Controls the balance between broad frontal bands/decks (`0%`) and smaller convective cells (`100%`).
   - **Cell blending (default `75%`):** Smooths transitions from one NWP grid cell to the next.
   - **Grid smoothing (default `30%`):** Applies spatial smoothing across grid cells to reduce blocky/"Minecraft" edges, especially in overcast conditions.
   - **Cloud structure (default `100%`):** Blends between raw NWP coverage (`0%`, scattered/popcorn clouds) and full mesoscale clustering (`100%`, coherent decks, bands, and gaps).
   - **Vertical bleed (default `0%`):** Bleeds cloud density into adjacent vertical slices (`0%` = strict model thickness, up to `100%` = `1.0×` bleed) if you find some cloud layers look too thin.
6. Logs and configuration are stored in `%LOCALAPPDATA%\ClearStreamWX\` (`clearstream.log` is cleared automatically on launch; click **Open Logs & Config Folder** in the app to open it).

---

## Building from Source

### Prerequisites
- Windows 10/11 (x64)
- Visual Studio 2022 / MSVC Build Tools (C++20)
- CMake `3.20+` and Ninja (or Visual Studio generator)
- **Microsoft Flight Simulator 2024 SDK** (for `SimConnect.h` / `SimConnect.lib`)

### Configure & Build
Set the `MSFS2024_SDK` environment variable to your MSFS 2024 SDK root (or pass `-DMSFS2024_SDK=...` directly):

```powershell
cmake -S . -B build -G Ninja -DMSFS2024_SDK="C:\MSFS 2024 SDK"
cmake --build build
```

Outputs are written to `build\ClearStreamWX.addon64` and `build\ClearStreamWX.exe`.

---

## Roadmap / Next TODO

- **New Companion App UI + Interactive Weather Map:** Replace the minimal Win32 control panel with a modern desktop UI featuring a live interactive map showing the active provider's cloud/precipitation placement alongside your aircraft's real-time position.

---

## About & Credits

- **Origin:** The name **ClearStream WX** comes from the goal of creating a weather add-on with **smooth, uninterrupted weather transitions**.
- **Development:** This project was developed with the help of AI.
- **Weather Data Attribution:**
  - **DWD ICON / ICON-EU:** Weather model data provided by **Deutscher Wetterdienst (DWD)** ([opendata.dwd.de](https://opendata.dwd.de/)) under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
  - **NOAA GFS:** Global Forecast System data provided by **NOAA / NCEP** via AWS Open Data.

---

## License

Licensed under the [MIT License](LICENSE).
