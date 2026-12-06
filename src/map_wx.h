#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace map_wx
{
constexpr uint32_t kMapMagic = 0x574D5343u;  // 'CSMW'
constexpr int kMapCellFloats = 6;            // low, med, high, total, precip_mmh, snow_m
constexpr int kVertSlices = 64;              // 64 uniform 800-ft slices (0 .. 51,200 ft)
constexpr int kVertStride = kVertSlices + 2; // 64 slices + rain_mmh + snow_m

struct ViewportRequest
{
    double west = -180.0;
    double south = -85.0;
    double east = 180.0;
    double north = 85.0;
    double zoom = 2.0;
    int provider = 0; // 0 = NOAA GFS, 1 = DWD ICON
    bool icon_eu = true;
    int64_t target_utc_s = -1; // <=0 for live
};

struct StatusInfo
{
    bool fetching = false;
    bool ready = false;
    bool has_snow = false;
    std::string label;
};

void start(std::function<void()> on_data_updated);
void stop();

void set_config(int provider, bool icon_eu, int64_t target_utc_s, double focus_lat, double focus_lon, double zoom);
uint64_t data_version();
StatusInfo status();

// Build raw unsmoothed binary viewport packet (24-byte header + cols*rows*6 floats) sized by zoom.
bool sample_viewport(const ViewportRequest &req, std::vector<uint8_t> &out_bin);

// Sample unsmoothed 31-slice vertical columns + precip + snow along lat/lon track points.
bool sample_route(const float *lats, const float *lons, size_t count, int provider, bool icon_eu,
                  std::vector<float> &out_cols);
} // namespace map_wx
