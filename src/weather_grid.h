#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace cswx
{
constexpr int kWeatherSlices = 31;
constexpr int kGridCellFloats = kWeatherSlices + 2;  // 31 cloud slices + precip rate (mm/h) + snow depth (m)
constexpr int kMaxGridN = 65;
constexpr uint32_t kGridMagic = 0x52474D4Fu;
constexpr size_t kMaxGridTableBytes = 64 + static_cast<size_t>(kMaxGridN) * kMaxGridN * kGridCellFloats * sizeof(float);

constexpr wchar_t kIpcMappingName[] = L"Local\\ClearStreamWX_IPC_v1";
constexpr wchar_t kGridIpcMappingName[] = L"Local\\ClearStreamWX_Grid_v1";
constexpr wchar_t kRouteIpcMappingName[] = L"Local\\ClearStreamWX_Route_v1";
constexpr uint32_t kIpcMagic = 0x58575343u;  // 'CSWX'
constexpr uint32_t kIpcVersion = 16;
constexpr uint32_t kMaxRouteSamples = 160;

enum class Provider : uint32_t
{
    NoaaGfs = 0,
    DwdIcon = 1,
};

struct WeatherSettings
{
    bool dynamic_clouds = false;
    Provider provider = Provider::NoaaGfs;
    bool icon_eu = true;
    bool inject_snow = true;
    bool persistent_wetness = true;
    bool inject_fog = true;
    bool inject_atmosphere = true;
    uint32_t night_fog_mode = 1;  // 0 = Stock Blend, 1 = Balanced (default), 2 = Full Physical
    uint32_t aerosol_mode = 0;    // 0 = Auto (Climate/WX), 1 = Clean Maritime, 2 = Continental, 3 = Arid/Dust
    bool historical = false;
    float twilight_darken = 0.50f;
    float sky_clarity = 0.50f;    // 0..1 (0.5 = 1.0x reference Rayleigh)
    float ozone_strength = 0.50f; // 0..1 (0.5 = 1.0x climatological ozone DU)
    float haze_density = 0.50f;   // 0..1 (0.5 = 1.0x physical Koschmieder haze)
    float sun_glare = 0.50f;      // 0..1 (0.5 = physical Mie phase g)
    float moon_brightness = 0.50f;// 0..1 (0.5 = 1.0x stock moonlight)
    float scatter = 1.0f;
    float cell_blend = 0.75f;
    float grid_smooth = 0.30f;
    float cloud_structure = 1.0f;
    float vert_bleed = 0.0f;
    float map_smooth = 0.0f;
    bool map_layer_precip = true;
    bool map_layer_clouds = true;
    bool map_layer_snow = true;
    uint32_t map_cloud_band = 0;  // 0 = total, 1 = low, 2 = med, 3 = high
    std::string simbrief_user;
};

// Shared memory layout between ClearStreamWX.addon64 and ClearStreamWX.exe.
struct SharedState
{
    uint32_t magic;
    uint32_t version;
    uint32_t settings_seq;  // Incremented by .exe or .addon64 whenever settings change
    uint32_t dynamic_clouds;
    uint32_t provider;      // 0 = NOAA GFS, 1 = DWD ICON
    uint32_t icon_eu;
    uint32_t inject_snow;
    uint32_t persistent_wetness;
    uint32_t inject_fog;
    uint32_t inject_atmosphere;
    uint32_t night_fog_mode;
    uint32_t aerosol_mode;
    uint32_t historical;
    float twilight_darken;
    float sky_clarity;
    float ozone_strength;
    float haze_density;
    float sun_glare;
    float moon_brightness;
    float scatter;
    float cell_blend;
    float grid_smooth;
    float cloud_structure;
    float vert_bleed;
    float map_smooth;
    uint32_t map_layer_precip;
    uint32_t map_layer_clouds;
    uint32_t map_layer_snow;
    uint32_t map_cloud_band;
    char simbrief_user[64];

    // Telemetry updated by ClearStreamWX.addon64 for the UI & live map
    uint32_t sim_connected;
    uint32_t session_active;
    uint32_t hook_active;
    uint32_t data_fetching;
    uint32_t data_ready;
    uint32_t active_grid_n;
    double plane_lat;
    double plane_lon;
    double plane_alt_ft;
    double plane_gs_kt;
    double plane_hdg_deg;
    int64_t sim_utc_s;
    float water_mm;
    float shader_wetness;
    uint64_t ui_heartbeat_ms;
    uint64_t grid_seq;
    char status_text[128];
};

// Shared memory for querying unsmoothed NWP vertical columns along a route or heading.
struct SharedRouteProfile
{
    uint32_t magic;
    uint32_t version;
    uint32_t req_seq;
    uint32_t resp_seq;
    uint32_t count;
    uint32_t valid;
    float lats[kMaxRouteSamples];
    float lons[kMaxRouteSamples];
    // Flattened [i * kGridCellFloats + s] where s=0..30 clouds (0..1), 31=rain_mmh, 32=snow_m
    float cols[kMaxRouteSamples * kGridCellFloats];
};

// Parabolic cloud-slice height bounds matching MSFS's 31 cloud volume slices (0..15,015.625 m MSL).
inline bool slice_covers(double base_m, double top_m, int k)
{
    if (k < 0 || k >= kWeatherSlices || !(top_m > base_m))
        return false;
    const double lo = 15.625 * k * k;
    const double hi = 15.625 * (k + 1) * (k + 1);
    const double overlap = std::max(0.0, std::min(top_m, hi) - std::max(base_m, lo));
    return overlap / std::min(std::max(top_m - base_m, 1.0), hi - lo) >= 0.5;
}

// Smooth the 2D grid of cloud slices (0..slices-1) with a 3x3 tent filter [1 2 1; 2 4 2; 1 2 1]/16
// to soften sharp overcast-to-clear cell boundaries. amount in [0, 1] blends 0 -> 1 -> 2 passes.
inline void smooth_grid_slices(uint8_t *table, int grid_n, int slices, int stride_floats, float amount)
{
    if (!(amount > 0.0f) || grid_n < 2)
        return;
    const float clamped = std::clamp(amount, 0.0f, 1.0f);
    const int n_cells = grid_n * grid_n;
    std::vector<float> buf_a(static_cast<size_t>(n_cells) * slices);
    std::vector<float> buf_b(static_cast<size_t>(n_cells) * slices);
    float *base = reinterpret_cast<float *>(table + 64);
    for (int i = 0; i < n_cells; ++i)
        for (int k = 0; k < slices; ++k)
            buf_a[static_cast<size_t>(i) * slices + k] = base[static_cast<size_t>(i) * stride_floats + k];

    auto blur_pass = [&](const std::vector<float> &src, std::vector<float> &dst) {
        for (int gy = 0; gy < grid_n; ++gy)
        {
            const int y0 = std::max(0, gy - 1), y2 = std::min(grid_n - 1, gy + 1);
            for (int gx = 0; gx < grid_n; ++gx)
            {
                const int x0 = std::max(0, gx - 1), x2 = std::min(grid_n - 1, gx + 1);
                const size_t o = static_cast<size_t>(gy * grid_n + gx) * slices;
                const size_t idx[9] = {
                    static_cast<size_t>(y0 * grid_n + x0) * slices, static_cast<size_t>(y0 * grid_n + gx) * slices,
                    static_cast<size_t>(y0 * grid_n + x2) * slices, static_cast<size_t>(gy * grid_n + x0) * slices,
                    o,                                              static_cast<size_t>(gy * grid_n + x2) * slices,
                    static_cast<size_t>(y2 * grid_n + x0) * slices, static_cast<size_t>(y2 * grid_n + gx) * slices,
                    static_cast<size_t>(y2 * grid_n + x2) * slices,
                };
                for (int k = 0; k < slices; ++k)
                {
                    dst[o + k] = (src[idx[0] + k] + 2.0f * src[idx[1] + k] + src[idx[2] + k] +
                                  2.0f * src[idx[3] + k] + 4.0f * src[idx[4] + k] + 2.0f * src[idx[5] + k] +
                                  src[idx[6] + k] + 2.0f * src[idx[7] + k] + src[idx[8] + k]) *
                                 (1.0f / 16.0f);
                }
            }
        }
    };

    blur_pass(buf_a, buf_b);
    if (clamped <= 0.5f)
    {
        const float w = clamped * 2.0f;
        for (int i = 0; i < n_cells; ++i)
            for (int k = 0; k < slices; ++k)
                base[static_cast<size_t>(i) * stride_floats + k] =
                    buf_a[static_cast<size_t>(i) * slices + k] +
                    w * (buf_b[static_cast<size_t>(i) * slices + k] - buf_a[static_cast<size_t>(i) * slices + k]);
    }
    else
    {
        blur_pass(buf_b, buf_a);
        const float w = (clamped - 0.5f) * 2.0f;
        for (int i = 0; i < n_cells; ++i)
            for (int k = 0; k < slices; ++k)
                base[static_cast<size_t>(i) * stride_floats + k] =
                    buf_b[static_cast<size_t>(i) * slices + k] +
                    w * (buf_a[static_cast<size_t>(i) * slices + k] - buf_b[static_cast<size_t>(i) * slices + k]);
    }
}
} // namespace cswx
