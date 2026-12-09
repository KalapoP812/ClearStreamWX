#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>

namespace cswx
{

struct SurfaceDryingInput
{
    bool have_past_rain = false;
    bool snapshot_covers_target = true;
    bool force_resync = false;
    uint64_t data_seq = 0;
    float rain_now_mmh = 0.0f;
    float past_rain_mm[6] = {};  // [0] = 0..1h ago, [1] = 1..2h ago, ..., [5] = 5..6h ago
    int past_hours = 0;
    float temp_c = 15.0f;
    float rh_pct = 65.0f;
    float wind_ms = 3.0f;
    float clct_pct = 50.0f;
};

struct WetnessOutput
{
    float water_mm = 0.0f;       // Equivalent surface moisture film + puddles (0..4.0 mm)
    float drying_mmh = 0.0f;     // Current weather-driven evaporation rate (mm/h)
    float shader_wetness = 0.0f; // Value to write into MSFS StructGlobalConstant_Z cb1[26].w (0..5.0)
};

// Compute sine of solar elevation angle at (lat_deg, lon_deg, utc_s) in [-1, 1].
inline double solar_elevation_sin(double lat_deg, double lon_deg, int64_t utc_s)
{
    if (!std::isfinite(lat_deg) || !std::isfinite(lon_deg) || utc_s <= 0)
        return 0.0;
    const time_t t = static_cast<time_t>(utc_s);
    struct tm g = {};
    if (gmtime_s(&g, &t) != 0)
        return 0.0;

    constexpr double kDegToRad = 0.017453292519943295;
    const double doy = static_cast<double>(g.tm_yday + 1);
    const double utc_hr = g.tm_hour + g.tm_min / 60.0 + g.tm_sec / 3600.0;
    const double decl = 23.44 * kDegToRad * std::sin((2.0 * 3.14159265358979323846 / 365.25) * (doy - 81.0));
    const double solar_hr = utc_hr + lon_deg / 15.0;
    const double hour_ang = 15.0 * (solar_hr - 12.0) * kDegToRad;
    const double lat_rad = std::clamp(lat_deg, -89.9, 89.9) * kDegToRad;

    return std::sin(lat_rad) * std::sin(decl) + std::cos(lat_rad) * std::cos(decl) * std::cos(hour_ang);
}

// Compute physical paved-surface evaporation rate (mm/h) from air temperature, relative humidity,
// 10m wind speed, total cloud cover, and solar elevation angle.
inline float compute_drying_rate_mmh(double lat_deg, double lon_deg, int64_t utc_s, float temp_c, float rh_pct,
                                     float wind_ms, float clct_pct)
{
    const float tc = std::clamp(temp_c, -40.0f, 55.0f);
    const float rh = std::clamp(rh_pct, 5.0f, 100.0f);
    const float ws = std::clamp(wind_ms, 0.0f, 35.0f);
    const float clc = std::clamp(clct_pct, 0.0f, 100.0f);

    // Tetens saturation vapor pressure (hPa) and vapor pressure deficit (hPa)
    const float es = 6.112f * std::exp((17.67f * tc) / (tc + 243.5f));
    const float vpd = es * std::max(0.0f, 1.0f - rh * 0.01f);

    // Aerodynamic drying from vapor deficit + wind ventilation (calibrated for asphalt/concrete pavement)
    const float e_aero = 0.011f * vpd * (1.0f + 0.25f * std::min(ws, 20.0f));

    // Surface solar heating attenuated by cloud cover
    const double sin_el = solar_elevation_sin(lat_deg, lon_deg, utc_s);
    const float i0 = static_cast<float>(std::max(0.0, 990.0 * sin_el - 30.0));
    const float cc = clc * 0.01f;
    const float r_sun = i0 * (1.0f - 0.75f * cc * cc * cc);
    const float t_rad_scale = std::clamp((tc + 10.0f) / 35.0f, 0.15f, 1.35f);
    const float e_rad = 0.00065f * r_sun * t_rad_scale;

    // Below freezing, evaporation slows sharply; cap maximum realistic pavement drying rate
    const float freeze_damp = std::clamp((tc + 2.0f) / 4.0f, 0.12f, 1.0f);
    return std::clamp((e_aero + e_rad) * freeze_damp, 0.015f, 1.25f);
}

// Integrate 1 hour (or fractional dt_hours) of pavement moisture bucket with slow runoff above capacity
// and slower thin-film pore evaporation as pavement transitions from damp to dry.
inline float step_wetness_bucket(float water_mm, float rain_mmh, float drying_mmh, double dt_hours)
{
    if (!(dt_hours > 0.0))
        return std::clamp(water_mm, 0.0f, 4.0f);

    // Sub-step into <= 0.1 h chunks for smooth non-linear runoff integration
    const int steps = std::max(1, static_cast<int>(std::ceil(dt_hours / 0.1)));
    const double sub_h = dt_hours / static_cast<double>(steps);
    double w = std::clamp(static_cast<double>(water_mm), 0.0, 4.0);
    for (int i = 0; i < steps; ++i)
    {
        const double runoff = (w > 2.6) ? (0.35 * (w - 2.6)) : 0.0;
        const double film_factor = (w < 0.6) ? (0.45 + 0.55 * (w / 0.6)) : 1.0;
        w += (static_cast<double>(rain_mmh) - static_cast<double>(drying_mmh) * film_factor - runoff) * sub_h;
        w = std::clamp(w, 0.0, 4.0);
    }
    return static_cast<float>(w);
}

// Reconstruct expected surface wetness from past hourly rainfall bins ([0]=newest .. [n-1]=oldest)
// and weather-driven evaporation.
inline float reconstruct_wetness_from_history(double lat_deg, double lon_deg, int64_t utc_s,
                                              const SurfaceDryingInput &in)
{
    if (!in.have_past_rain || in.past_hours <= 0)
        return 0.0f;

    const int n = std::clamp(in.past_hours, 1, 6);
    float w = 0.0f;
    for (int k = n - 1; k >= 0; --k)
    {
        const int64_t t_mid = (utc_s > 0) ? (utc_s - static_cast<int64_t>(k) * 3600LL - 1800LL) : 0;
        const float clct_eff = (in.past_rain_mm[k] > 0.05f) ? std::max(in.clct_pct, 85.0f) : in.clct_pct;
        const float rh_eff = (in.past_rain_mm[k] > 0.05f) ? std::max(in.rh_pct, 88.0f) : in.rh_pct;
        const float e_dry = compute_drying_rate_mmh(lat_deg, lon_deg, t_mid, in.temp_c, rh_eff, in.wind_ms, clct_eff);
        w = step_wetness_bucket(w, std::max(0.0f, in.past_rain_mm[k]), e_dry, 1.0);
    }
    return w;
}

// Convert surface water depth (mm) to MSFS StructGlobalConstant_Z cb1[26].w (0.0 .. 5.0).
inline float water_mm_to_shader_wetness(float water_mm)
{
    if (!(water_mm > 0.015f))
        return 0.0f;
    const float norm = std::clamp((water_mm - 0.015f) / 2.2f, 0.0f, 1.0f);
    return 5.0f * std::pow(norm, 0.8f);
}

class WetnessTracker
{
public:
    void reset()
    {
        initialized_ = false;
        had_past_rain_ = false;
        pending_hist_resync_ = false;
        water_mm_ = 0.0f;
        last_lat_ = 0.0;
        last_lon_ = 0.0;
        last_utc_s_ = 0;
        last_wall_s_ = 0.0;
        pending_resync_wall_s_ = 0.0;
        last_data_seq_ = 0;
    }

    WetnessOutput update(double lat_deg, double lon_deg, int64_t sim_utc_s, double wall_s, const SurfaceDryingInput &in)
    {
        const float e_dry =
            compute_drying_rate_mmh(lat_deg, lon_deg, sim_utc_s, in.temp_c, in.rh_pct, in.wind_ms, in.clct_pct);

        const bool geo_jump = initialized_ && (!std::isfinite(last_lat_) || !std::isfinite(lat_deg) ||
                                               std::abs(lat_deg - last_lat_) > 0.35 ||
                                               std::abs(lon_deg - last_lon_) > 0.35);
        const bool time_jump = initialized_ && sim_utc_s > 0 && last_utc_s_ > 0 &&
                               (sim_utc_s < last_utc_s_ - 5LL || sim_utc_s - last_utc_s_ > 90LL);

        if (!initialized_ || geo_jump || time_jump || in.force_resync)
        {
            water_mm_ = reconstruct_wetness_from_history(lat_deg, lon_deg, sim_utc_s, in);
            had_past_rain_ = in.have_past_rain;
            initialized_ = true;
            // If time/domain jumped while the weather provider is still fetching the new hour, re-reconstruct once it lands.
            pending_hist_resync_ = !in.snapshot_covers_target;
            pending_resync_wall_s_ = wall_s;
        }
        else if (pending_hist_resync_)
        {
            const bool snap_changed = (in.data_seq != 0 && in.data_seq != last_data_seq_);
            if (in.snapshot_covers_target || snap_changed)
            {
                water_mm_ = reconstruct_wetness_from_history(lat_deg, lon_deg, sim_utc_s, in);
                had_past_rain_ = in.have_past_rain;
                if (in.snapshot_covers_target)
                    pending_hist_resync_ = false;
            }
            if (wall_s - pending_resync_wall_s_ > 25.0)
                pending_hist_resync_ = false;
        }
        else
        {
            if (in.have_past_rain && !had_past_rain_)
            {
                // NWP antecedent history just finished downloading after takeoff: merge without losing rain already seen
                const float hist_w = reconstruct_wetness_from_history(lat_deg, lon_deg, sim_utc_s, in);
                water_mm_ = std::max(water_mm_, hist_w);
                had_past_rain_ = true;
            }

            double dt_hours = 0.0;
            if (sim_utc_s > 0 && last_utc_s_ > 0)
            {
                // Only advance when sim clock actually ticks (avoid double-counting wall_s between 1s SimConnect ticks)
                if (sim_utc_s > last_utc_s_)
                    dt_hours = static_cast<double>(sim_utc_s - last_utc_s_) / 3600.0;
            }
            else if (wall_s > last_wall_s_)
            {
                dt_hours = std::clamp(wall_s - last_wall_s_, 0.0, 10.0) / 3600.0;
            }
            water_mm_ = step_wetness_bucket(water_mm_, std::max(0.0f, in.rain_now_mmh), e_dry, dt_hours);

            // Distance-driven bidirectional spatial blending as the aircraft moves over new ground:
            // Stationary (dist_km == 0) -> pure local rain + evaporation.
            // Moving (flying/slewing)   -> smoothly transitions both dry->wet and wet->dry over ~3 km
            //                              so arriving at a wet or dry area matches local conditions.
            if (std::isfinite(last_lat_) && std::isfinite(last_lon_) && std::isfinite(lat_deg) && std::isfinite(lon_deg))
            {
                const double dlat_km = (lat_deg - last_lat_) * 111.132;
                const double cos_lat = std::max(0.1, std::cos(lat_deg * 0.017453292519943295));
                const double dlon_km = (lon_deg - last_lon_) * 111.320 * cos_lat;
                const double dist_km = std::hypot(dlat_km, dlon_km);
                if (dist_km > 0.005)
                {
                    if (in.have_past_rain)
                    {
                        const float hist_w = reconstruct_wetness_from_history(lat_deg, lon_deg, sim_utc_s, in);
                        // Transition scale ~3.0 km so moving fast (jet/slew) arrives at exact local wetness
                        const float alpha = static_cast<float>(1.0 - std::exp(-dist_km / 3.0));
                        water_mm_ += (hist_w - water_mm_) * alpha;
                    }
                    else if (in.rain_now_mmh < 0.05f && water_mm_ > 0.0f)
                    {
                        // Providers without 6h history (e.g. GFS): gently dry out when flying far out of rain
                        const float alpha = static_cast<float>(1.0 - std::exp(-dist_km / 10.0));
                        water_mm_ *= (1.0f - alpha);
                    }
                }
            }
        }

        last_lat_ = lat_deg;
        last_lon_ = lon_deg;
        last_utc_s_ = sim_utc_s;
        last_wall_s_ = wall_s;
        last_data_seq_ = in.data_seq;

        WetnessOutput out;
        out.water_mm = water_mm_;
        out.drying_mmh = e_dry;
        out.shader_wetness = water_mm_to_shader_wetness(water_mm_);
        return out;
    }

private:
    bool initialized_ = false;
    bool had_past_rain_ = false;
    bool pending_hist_resync_ = false;
    float water_mm_ = 0.0f;
    double last_lat_ = 0.0;
    double last_lon_ = 0.0;
    int64_t last_utc_s_ = 0;
    double last_wall_s_ = 0.0;
    double pending_resync_wall_s_ = 0.0;
    uint64_t last_data_seq_ = 0;
};

} // namespace cswx
