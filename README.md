# ClearStream WX (`v0.1` Beta)

Standalone **dynamic live weather cloud and precipitation injector** for **Microsoft Flight Simulator 2024** (DirectX 12), powered by **NOAA GFS** and **DWD ICON**.

The name **ClearStream WX** comes from the idea: *"Evokes smooth, uninterrupted weather transitions."*

> [!NOTE]
> **AI-Assisted Development:** This project was built with AI assistance and would likely not have been possible without it.

> [!IMPORTANT]
> **True Dynamic Weather — Not a Global Preset**
> ClearStream WX does **not** apply a static global weather preset. It downloads real-world Numerical Weather Prediction (NWP) 3D model grids and continuously generates spatially varying `256×256×32` cloud volume maps and `256×256` surface precipitation maps locked to real-world coordinates around your aircraft as you fly, slew, or advance time.

> [!WARNING]
> **Beta Software (`v0.1`)**
> ClearStream WX is in early **beta** and may still contain bugs or rough edges:
> - **DWD ICON** downloads large icosahedral coordinate/height tables and multi-level GRIB2 grids on startup or region switches, so **ICON takes noticeably longer to initialize** than NOAA GFS (especially on first load or when switching into ICON-EU).
> - Some edge cases during rapid teleports, weather transitions, or simulator updates may still occur. Check `%LOCALAPPDATA%\ClearStreamWX\clearstream.log` if anything looks off.

---

## Key Features

- **Shader-Clean Injection:** Injects directly into MSFS 2024's weather-map GPU textures via ReShade's D3D12 Add-on API without modifying or patching game shaders (compatible with shader/atmosphere mods).
- **Session-Aware:** Only activates while you are spawned into an aircraft in a live flight session; stays standby in the Main Menu, World Map, Hangar, and Loading screens.
- **Instant Restore:** Toggling dynamic injection off (or leaving a flight session) restores MSFS 2024's stock live weather maps from GPU backup.
- **Live & Historical Time:** Supports real-time forecasts as well as **24h Historical Weather** synced to the simulator's UTC clock (`ZULU TIME`).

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
   - Download **ReShade with full add-on support** from [reshade.me](https://reshade.me/) and install it for **Microsoft Flight Simulator 2024** using **DirectX 12**.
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
   - **Cloud scatter:** Controls the balance between broad frontal bands/decks and smaller convective cells.
   - **Cell blending:** Softens cell transitions across NWP grid points.
   - **Grid smoothing:** Applies additional spatial smoothing across grid cells.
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

## Credits & Data Attribution

- **DWD ICON / ICON-EU:** Weather data provided by **Deutscher Wetterdienst (DWD)** ([opendata.dwd.de](https://opendata.dwd.de/)) under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
- **NOAA GFS:** Global Forecast System GRIB2 data via **NOAA** / AWS Open Data (`noaa-gfs-bdp-pds`).
- **ReShade:** Add-on API for D3D12 resource & descriptor hooking.
- **Third-Party Libraries:** `openjpeg`, `bzip2`, and `libaec` for GRIB2 decoding.

---

## License

Licensed under the [MIT License](LICENSE).
