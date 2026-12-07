#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace dwd_icon
{
constexpr int kMaxGridN = 65;
constexpr int kGridSlices = 31;
constexpr int kGridCellFloats = kGridSlices + 2;  // 31 cloud slices + surface rain rate (mm/h) + snow depth (m)
constexpr uint32_t kGridMagic = 0x52474D4Fu;  // 'OMGR'
constexpr size_t kMaxGridTableBytes = 64 + static_cast<size_t>(kMaxGridN) * kMaxGridN * kGridCellFloats * sizeof(float);

using LogFn = std::function<void(const std::string &)>;

void start(LogFn log_fn);
void stop();
void set_active(bool active, bool use_eu, double lat_deg, double lon_deg);
void set_params(float scatter, float cell_blend, float grid_smooth);
void set_time(int64_t sim_utc_s, bool historical);
uint64_t data_version();
bool is_ready();
bool is_fetching();

// Fill the active ICON regular-lat-lon grid table (ICON-EU 65x65 at 0.0625 deg or ICON Global 45x45 at 0.125 deg)
// centered around (lat_deg, lon_deg). Returns false if data is not ready yet.
bool fill_grid_table(double lat_deg, double lon_deg, uint8_t *out, bool apply_smooth = true);

// Sample unsmoothed vertical weather columns [31 slices + rain_mmh + snow_m] for up to count coordinates.
bool sample_columns(const float *lats, const float *lons, size_t count, float *out_cols);

struct SurfaceWeather
{
    bool valid = false;
    bool has_surface_met = false;
    bool covers_target = false;
    uint64_t data_seq = 0;
    int past_hours = 0;
    float rain_now_mmh = 0.0f;
    float past_rain_mm[6] = {};  // [0] = 0..1h ago, ..., [5] = 5..6h ago
    float temp_c = 15.0f;
    float rh_pct = 65.0f;
    float wind_ms = 3.0f;
    float clct_pct = 50.0f;
    float sfc_cloud = 0.0f;      // Lowest-layer cloud cover (0..1, ~0..300m AGL) for fog detection
};

// Query surface precipitation history and current drying weather at (lat_deg, lon_deg, sim_utc_s).
bool query_surface_weather(double lat_deg, double lon_deg, int64_t sim_utc_s, SurfaceWeather &out);
} // namespace dwd_icon
