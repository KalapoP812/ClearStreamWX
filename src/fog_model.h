#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cswx
{

struct FogInput
{
    bool valid = false;
    bool has_vis_m = false;      // True when provider gives direct NWP surface visibility (e.g. NOAA GFS VIS:surface)
    float vis_m = 24000.0f;      // Surface visibility in meters (when has_vis_m == true)
    float rh_pct = 65.0f;        // 2m relative humidity (%)
    float temp_c = 15.0f;        // 2m temperature (C)
    float rain_mmh = 0.0f;       // Current precipitation rate (mm/h)
    float sfc_cloud = 0.0f;      // Lowest-layer cloud cover (0..1, 0..~400m AGL) for radiation/advection fog
    bool force_snap = false;     // Snap immediately on provider switch / session start
};

struct FogOutput
{
    bool active = false;
    float vis_km = 24.0f;            // Effective meteorological visibility (km)
    float mie_scat_rgb[3] = {};      // CBufferSkyAtmosphereConstant_Z reg[2].xyz (km^-1)
    float mie_ext_rgb[3] = {};       // CBufferSkyAtmosphereConstant_Z reg[3].xyz (km^-1)
    float mie_exp_scale = -0.83333f; // CBufferSkyAtmosphereConstant_Z reg[4].w (-1.0 / scale_height_km)
    float mie_phase_g = 0.76f;       // CBufferSkyAtmosphereConstant_Z reg[1].w
};

// Estimate meteorological visibility (km) from NWP surface state (direct VIS, RH, low cloud, rain).
inline float compute_target_visibility_km(const FogInput &in)
{
    // 1. Hygroscopic haze / mist from 2m relative humidity (Kasten-Hanel approximation)
    const float rh = std::clamp(in.rh_pct, 10.0f, 100.0f);
    float vis_rh_km = 45.0f;
    if (rh >= 98.0f)
        vis_rh_km = 0.45f + (100.0f - rh) * 0.25f;
    else if (rh >= 94.0f)
        vis_rh_km = 0.95f + (98.0f - rh) * 0.75f;  // 0.95 .. 3.95 km (fog -> mist)
    else if (rh >= 85.0f)
        vis_rh_km = 3.95f + (94.0f - rh) * 0.95f;  // 3.95 .. 12.5 km (mist -> haze)
    else if (rh >= 60.0f)
        vis_rh_km = 12.5f + (85.0f - rh) * 1.15f;  // 12.5 .. 41.25 km (haze -> clear)

    // 2. Lowest-level cloud/fog deck (radiation/advection fog when cloud base reaches ground)
    float vis_sfc_km = 50.0f;
    if (in.sfc_cloud > 0.25f)
    {
        const float f = std::clamp((in.sfc_cloud - 0.25f) / 0.75f, 0.0f, 1.0f);
        // Stronger fog if RH is also elevated
        const float rh_boost = std::clamp((rh - 75.0f) / 20.0f, 0.25f, 1.0f);
        const float eff = f * rh_boost;
        vis_sfc_km = 0.35f + (1.0f - eff) * (1.0f - eff) * 14.0f;
    }

    // 3. Precipitation visibility reduction (Marshall-Palmer: sigma_rain ~ 0.24 * R^0.68 km^-1)
    float vis_rain_km = 50.0f;
    if (in.rain_mmh > 0.05f)
    {
        const float sigma_r = 0.24f * std::pow(in.rain_mmh, 0.68f);
        vis_rain_km = std::clamp(3.912f / std::max(sigma_r, 0.05f), 0.6f, 50.0f);
    }

    float vis_km = std::min({ vis_rh_km, vis_sfc_km, vis_rain_km });

    // 4. If provider gives direct NWP surface visibility (NOAA GFS VIS:surface), trust it as primary
    //    while still allowing rain/surface-fog to cap it smoothly.
    if (in.has_vis_m && std::isfinite(in.vis_m) && in.vis_m > 10.0f)
    {
        const float nwp_km = std::clamp(in.vis_m * 0.001f, 0.25f, 50.0f);
        // GFS VIS:surface saturates at ~24.1 km; above 20 km let RH/rain refine light haze.
        vis_km = (nwp_km < 20.0f) ? std::min(nwp_km, vis_rain_km) : std::min(nwp_km, vis_km);
    }

    return std::clamp(vis_km, 0.28f, 50.0f);
}

class FogTracker
{
public:
    void reset()
    {
        initialized_ = false;
        log_ext_ = std::log(0.08f);
        scale_h_km_ = 1.2f;
        albedo_ = 0.93f;
        phase_g_ = 0.76f;
        last_lat_ = 0.0;
        last_lon_ = 0.0;
        last_wall_s_ = 0.0;
    }

    FogOutput update(double lat_deg, double lon_deg, double wall_s, const FogInput &in)
    {
        FogOutput out{};
        if (!in.valid)
            return out;

        const float target_vis_km = compute_target_visibility_km(in);

        // Koschmieder relation: extinction (km^-1) = 3.912 / visibility_km
        // Subtract typical Rayleigh surface extinction (~0.015 km^-1) so clear air stays crisp.
        const float target_ext = std::clamp(3.912f / target_vis_km - 0.015f, 0.004f, 14.0f);

        // Scale height (km): dense fog hugs the ground (0.22..0.40 km), mist 0.40..0.75 km, haze 0.85..1.35 km
        float target_sh_km = 1.20f;
        if (target_vis_km < 1.5f)
        {
            const float t = std::clamp((target_vis_km - 0.28f) / 1.22f, 0.0f, 1.0f);
            target_sh_km = 0.22f + t * 0.18f;
        }
        else if (target_vis_km < 5.0f)
        {
            const float t = std::clamp((target_vis_km - 1.5f) / 3.5f, 0.0f, 1.0f);
            target_sh_km = 0.40f + t * 0.35f;
        }
        else if (target_vis_km < 20.0f)
        {
            const float t = std::clamp((target_vis_km - 5.0f) / 15.0f, 0.0f, 1.0f);
            target_sh_km = 0.75f + t * 0.45f;
        }

        // Single-scattering albedo & phase asymmetry: water droplets (fog/mist) are brighter & more forward-peaked
        const float fog_frac = std::clamp((6.0f - target_vis_km) / 5.0f, 0.0f, 1.0f);
        const float target_albedo = 0.915f + 0.070f * fog_frac;  // 0.915 (haze) .. 0.985 (fog)
        const float target_g = 0.76f + 0.08f * fog_frac;         // 0.76 (haze) .. 0.84 (fog)

        const bool geo_jump = initialized_ && (!std::isfinite(last_lat_) || !std::isfinite(lat_deg) ||
                                               std::abs(lat_deg - last_lat_) > 0.35 ||
                                               std::abs(lon_deg - last_lon_) > 0.35);

        const float target_log_ext = std::log(target_ext);
        if (!initialized_ || geo_jump || in.force_snap)
        {
            log_ext_ = target_log_ext;
            scale_h_km_ = target_sh_km;
            albedo_ = target_albedo;
            phase_g_ = target_g;
            initialized_ = true;
        }
        else
        {
            const double dt = std::clamp(wall_s - last_wall_s_, 0.0, 2.0);
            if (dt > 0.0)
            {
                // ~12 second perceptual time constant in log-extinction space for seamless global transitions
                const float alpha = static_cast<float>(1.0 - std::exp(-dt / 12.0));
                log_ext_ += (target_log_ext - log_ext_) * alpha;
                scale_h_km_ += (target_sh_km - scale_h_km_) * alpha;
                albedo_ += (target_albedo - albedo_) * alpha;
                phase_g_ += (target_g - phase_g_) * alpha;
            }
        }

        last_lat_ = lat_deg;
        last_lon_ = lon_deg;
        last_wall_s_ = wall_s;

        const float ext = std::clamp(std::exp(log_ext_), 0.004f, 14.0f);
        const float scat = ext * albedo_;
        // Subtle spectral Angstrom tint for dry haze (slightly bluer/cleaner shortwave scatter), neutral white for fog
        const float haze_tint = 1.0f - std::clamp((6.0f - (3.912f / (ext + 0.015f))) / 5.0f, 0.0f, 1.0f);
        const float r_mul = 1.0f - 0.05f * haze_tint;
        const float g_mul = 1.0f;
        const float b_mul = 1.0f + 0.07f * haze_tint;

        out.active = true;
        out.vis_km = std::clamp(3.912f / (ext + 0.015f), 0.25f, 50.0f);
        out.mie_scat_rgb[0] = scat * r_mul;
        out.mie_scat_rgb[1] = scat * g_mul;
        out.mie_scat_rgb[2] = scat * b_mul;
        out.mie_ext_rgb[0] = ext * r_mul;
        out.mie_ext_rgb[1] = ext * g_mul;
        out.mie_ext_rgb[2] = ext * b_mul;
        out.mie_exp_scale = -1.0f / std::max(0.18f, scale_h_km_);
        out.mie_phase_g = std::clamp(phase_g_, 0.5f, 0.88f);
        return out;
    }

private:
    bool initialized_ = false;
    float log_ext_ = -2.5257f;
    float scale_h_km_ = 1.2f;
    float albedo_ = 0.93f;
    float phase_g_ = 0.76f;
    double last_lat_ = 0.0;
    double last_lon_ = 0.0;
    double last_wall_s_ = 0.0;
};

} // namespace cswx
