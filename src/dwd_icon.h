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

// Fill the active ICON regular-lat-lon grid table (ICON-EU 65x65 at 0.0625 deg or ICON Global 45x45 at 0.125 deg)
// centered around (lat_deg, lon_deg). Returns false if data is not ready yet.
bool fill_grid_table(double lat_deg, double lon_deg, uint8_t *out);
} // namespace dwd_icon
