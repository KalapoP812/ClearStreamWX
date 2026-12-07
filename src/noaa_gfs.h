#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace noaa_gfs
{
constexpr int kGridN = 21;
constexpr int kHalfGrid = kGridN / 2;
constexpr int kGridSlices = 31;
constexpr int kGridCellFloats = kGridSlices + 2;  // 31 cloud slices + surface rain rate (mm/h) + snow depth (m)
constexpr uint32_t kGridMagic = 0x52474D4Fu;  // 'OMGR'
constexpr size_t kGridTableBytes = 64 + static_cast<size_t>(kGridN) * kGridN * kGridCellFloats * sizeof(float);

using LogFn = std::function<void(const std::string &)>;

void start(LogFn log_fn);
void stop();

// Activate/deactivate global NOAA GFS download.
void set_active(bool active);

// Update scatter (0..1), cell_blend (0..1), and grid_smooth (0..1) passed to the shader header.
void set_params(float scatter, float cell_blend, float grid_smooth);

// Update sim UTC time (seconds since 1970) and whether 24h historical weather mode is active.
void set_time(int64_t sim_utc_s, bool historical);

// Monotonically incremented whenever active forecast snapshots change.
uint64_t data_version();
bool is_ready();
bool is_fetching();

// Fill the 21x21 0.25-deg bilinear grid table (noaa_gfs::kGridTableBytes) around (lat_deg, lon_deg),
// interpolating smoothly between the two bracketing hourly forecast snapshots.
bool fill_grid_table(double lat_deg, double lon_deg, uint8_t *out, bool apply_smooth = true);

// Sample unsmoothed vertical weather columns [31 slices + rain_mmh + 0.0f] for up to count coordinates.
bool sample_columns(const float *lats, const float *lons, size_t count, float *out_cols);

struct SurfaceWeather
{
    bool valid = false;
    bool has_vis = false;
    float vis_m = 24000.0f;
    float rh_pct = 65.0f;
    float temp_c = 15.0f;
    float rain_mmh = 0.0f;
    float sfc_cloud = 0.0f;
};

// Bilinearly query surface visibility, RH, temperature, rain, and low-level cloud cover at (lat_deg, lon_deg).
bool query_surface_weather(double lat_deg, double lon_deg, SurfaceWeather &out);
} // namespace noaa_gfs
