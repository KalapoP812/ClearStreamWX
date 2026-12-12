#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>

namespace cswx
{

// Physically fitted 95-wavelength atmosphere constants (Bodhaine Rayleigh, Serdyuchenko 300 DU ozone,
// ASTM G-173 sun, CIE 1931 -> sRGB, in km^-1) for MSFS 2024's 3-channel Hillaire SkyAtmosphere model.
constexpr float kRefRayleighRgb[3] = { 5.944e-3f, 12.374e-3f, 29.451e-3f };
constexpr float kRefOzoneRgb[3] = { 2.830e-3f, 1.623e-3f, 0.033e-3f };
// Log2 spectral slopes for Angstrom exponent (R=650nm, G=550nm, B=460nm relative to 550nm)
constexpr float kAerosolSpectralLog2[3] = { -0.30610f, 0.0f, 0.32193f };

struct FogInput
{
    bool valid = false;
    bool has_vis_m = false;      // True when provider gives direct NWP surface visibility (e.g. NOAA GFS VIS:surface)
    float vis_m = 24000.0f;      // Surface visibility in meters (when has_vis_m == true)
    float rh_pct = 65.0f;        // 2m relative humidity (%)
    float temp_c = 15.0f;        // 2m temperature (C)
    float rain_mmh = 0.0f;       // Current precipitation rate (mm/h)
    float sfc_cloud = 0.0f;      // Lowest-layer cloud cover (0..1, 0..~400m AGL) for radiation/advection fog
    bool enable_fog = true;       // Patch Mie volumetric fog/mist/haze
    bool enable_atmo = true;      // Patch Rayleigh, Ozone, and Angstrom spectral haze
    uint32_t night_fog_mode = 1;  // 0 = Stock Blend, 1 = Balanced (default), 2 = Full Physical
    uint32_t aerosol_mode = 0;    // 0 = Auto (Climate/WX), 1 = Clean Maritime, 2 = Continental, 3 = Arid/Dust
    float twilight_darken = 0.5f; // 0..1 twilight sky darkening strength (after sunset / before sunrise)
    float sky_clarity = 0.5f;     // 0..1 (0.5 = 1.0x reference Rayleigh scattering)
    float ozone_strength = 0.5f;  // 0..1 (0.5 = 1.0x climatological ozone DU)
    float haze_density = 0.5f;    // 0..1 (0.5 = 1.0x physical Koschmieder haze)
    float sun_glare = 0.5f;       // 0..1 (0.5 = physical Mie phase g)
    float moon_brightness = 0.5f; // 0..1 (0.5 = 1.0x stock moonlight)
    bool force_snap = false;      // Snap immediately on provider switch / session start
};

struct FogOutput
{
    bool active = false;
    bool patch_atmo = false;         // Write reg[0].xyz (ozone) & reg[1].xyz (Rayleigh)
    bool patch_mie = false;          // Write reg[1].w, reg[2].xyz, reg[3].xyz, reg[4].w (Mie fog/mist/haze)
    float mie_blend = 1.0f;          // 0..1 blend between stock MSFS Mie (0) and ClearStream Mie (1)
    float vis_km = 24.0f;            // Effective meteorological visibility (km)
    float ozone_du = 300.0f;         // Climatological ozone column (Dobson Units)
    float ozone_rgb[3] = {};         // CBufferSkyAtmosphereConstant_Z reg[0].xyz (km^-1)
    float rayleigh_rgb[3] = {};      // CBufferSkyAtmosphereConstant_Z reg[1].xyz (km^-1)
    float mie_scat_rgb[3] = {};      // CBufferSkyAtmosphereConstant_Z reg[2].xyz (km^-1)
    float mie_ext_rgb[3] = {};       // CBufferSkyAtmosphereConstant_Z reg[3].xyz (km^-1)
    float mie_exp_scale = -0.83333f; // CBufferSkyAtmosphereConstant_Z reg[4].w (-1.0 / scale_height_km)
    float mie_phase_g = 0.76f;       // CBufferSkyAtmosphereConstant_Z reg[1].w
    float twilight_sun_mul = 1.0f;   // Neutral luminance multiplier for CBufferLightConstant_Z[1].xyz at twilight
    float moon_mul = 1.0f;           // Neutral luminance multiplier for CBufferLightConstant_Z[3].xyz at night
};

// Climatological total ozone column (Dobson Units) by latitude and day-of-year:
// Tropics ~260 DU year-round; mid/high latitudes peak ~360-380 DU in local spring, ~285 DU in local autumn.
inline float compute_ozone_column_du(double lat_deg, int64_t utc_s)
{
    if (!std::isfinite(lat_deg))
        return 300.0f;
    double doy = 80.0;
    if (utc_s > 0)
    {
        const time_t t = static_cast<time_t>(utc_s);
        struct tm g = {};
        if (gmtime_s(&g, &t) == 0)
            doy = static_cast<double>(g.tm_yday + 1);
    }
    const double abs_lat = std::clamp(std::abs(lat_deg), 0.0, 90.0);
    const double lat_frac = std::sin(abs_lat * (3.14159265358979323846 / 180.0));
    const double mean_du = 258.0 + 78.0 * lat_frac * lat_frac;
    // Spring peak (~day 95 in NH, ~day 278 in SH)
    const double phase_doy = (lat_deg >= 0.0) ? (doy - 95.0) : (doy - 278.0);
    const double amp_du = 46.0 * lat_frac * lat_frac;
    const double du = mean_du + amp_du * std::cos(2.0 * 3.14159265358979323846 * phase_doy / 365.25);
    return static_cast<float>(std::clamp(du, 220.0, 440.0));
}

// Compute sine of solar elevation angle at (lat_deg, lon_deg, utc_s) in [-1, 1].
inline double fog_solar_elevation_sin(double lat_deg, double lon_deg, int64_t utc_s)
{
    if (!std::isfinite(lat_deg) || !std::isfinite(lon_deg) || utc_s <= 0)
        return 0.5;
    const time_t t = static_cast<time_t>(utc_s);
    struct tm g = {};
    if (gmtime_s(&g, &t) != 0)
        return 0.5;
    constexpr double kDegToRad = 0.017453292519943295;
    const double doy = static_cast<double>(g.tm_yday + 1);
    const double utc_hr = g.tm_hour + g.tm_min / 60.0 + g.tm_sec / 3600.0;
    const double decl = 23.44 * kDegToRad * std::sin((2.0 * 3.14159265358979323846 / 365.25) * (doy - 81.0));
    const double solar_hr = utc_hr + lon_deg / 15.0;
    const double hour_ang = 15.0 * (solar_hr - 12.0) * kDegToRad;
    const double lat_rad = std::clamp(lat_deg, -89.9, 89.9) * kDegToRad;
    return std::sin(lat_rad) * std::sin(decl) + std::cos(lat_rad) * std::cos(decl) * std::cos(hour_ang);
}

// Estimate meteorological visibility (km) from NWP surface state (direct VIS, RH, low cloud, rain).
inline float compute_target_visibility_km(const FogInput &in)
{
    const float rh = std::clamp(in.rh_pct, 10.0f, 100.0f);
    float vis_rh_km = 50.0f;
    if (rh >= 98.0f)
        vis_rh_km = 0.40f + (100.0f - rh) * 0.30f;  // 0.40 .. 1.00 km (dense fog)
    else if (rh >= 94.0f)
        vis_rh_km = 1.00f + (98.0f - rh) * 0.90f;   // 1.00 .. 4.60 km (fog -> mist)
    else if (rh >= 88.0f)
        vis_rh_km = 4.60f + (94.0f - rh) * 2.25f;   // 4.60 .. 18.1 km (mist -> light haze)
    else if (rh >= 72.0f)
        vis_rh_km = 18.1f + (88.0f - rh) * 1.40f;   // 18.1 .. 40.5 km (light haze -> clear)
    else if (rh >= 55.0f)
        vis_rh_km = 40.5f + (72.0f - rh) * 0.55f;   // 40.5 .. 49.85 km (clear -> crisp)

    float vis_sfc_km = 50.0f;
    if (in.sfc_cloud > 0.25f)
    {
        const float f = std::clamp((in.sfc_cloud - 0.25f) / 0.75f, 0.0f, 1.0f);
        const float rh_boost = std::clamp((rh - 75.0f) / 20.0f, 0.25f, 1.0f);
        const float eff = f * rh_boost;
        vis_sfc_km = 0.35f + (1.0f - eff) * (1.0f - eff) * 14.0f;
    }

    float vis_rain_km = 50.0f;
    if (in.rain_mmh > 0.05f)
    {
        const float sigma_r = 0.24f * std::pow(in.rain_mmh, 0.68f);
        vis_rain_km = std::clamp(3.912f / std::max(sigma_r, 0.05f), 0.6f, 50.0f);
    }

    float vis_km = std::min({ vis_rh_km, vis_sfc_km, vis_rain_km });

    if (in.has_vis_m && std::isfinite(in.vis_m) && in.vis_m > 10.0f)
    {
        const float nwp_km = std::clamp(in.vis_m * 0.001f, 0.25f, 50.0f);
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
        angstrom_ = 1.1f;
        dust_warm_ = 0.0f;
        ozone_du_ = 300.0f;
        last_lat_ = 0.0;
        last_lon_ = 0.0;
        last_wall_s_ = 0.0;
    }

    FogOutput update(double lat_deg, double lon_deg, int64_t sim_utc_s, double wall_s, const FogInput &in)
    {
        FogOutput out{};
        if (!in.enable_fog && !in.enable_atmo)
            return out;

        const float target_ozone_du = compute_ozone_column_du(lat_deg, sim_utc_s);
        const float target_vis_km = in.valid ? compute_target_visibility_km(in) : 28.0f;

        // Koschmieder relation: extinction (km^-1) = 3.912 / visibility_km, scaled by user haze_density
        // 0% = 0.25x (ultra-crisp), 50% = 1.0x (physical), 100% = 2.0x (thicker aerial haze)
        const float hd = std::clamp(in.haze_density, 0.0f, 1.0f);
        const float haze_mul = (hd <= 0.5f) ? std::exp2((hd - 0.5f) * 4.0f) : std::exp2((hd - 0.5f) * 2.0f);
        float target_ext = std::clamp((3.912f / target_vis_km - 0.015f) * haze_mul, 0.004f, 14.0f);

        // Scale height (km): dense fog hugs the ground (0.22..0.40 km), mist 0.40..0.75 km, haze 0.75..1.20 km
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

        // Aerosol Air Mass Profile (base clear/haze scattering character before water-droplet fog blend):
        //   0 = Auto (climate/weather: arid dust in hot dry air, clean maritime in cool/humid/rainy/high-lat, continental otherwise)
        //   1 = Clean Maritime (bright, high-albedo sea-salt/clean air)
        //   2 = Continental (classic bluish mid-latitude horizon haze)
        //   3 = Arid / Dust & Smoke (warm absorbing desert/smog/wildfire haze)
        float base_albedo = 0.915f;
        float base_g = 0.76f;
        float base_angstrom = 1.15f;
        float base_dust_warm = 0.0f;
        if (in.aerosol_mode == 1u)
        {
            base_albedo = 0.965f;
            base_g = 0.74f;
            base_angstrom = 0.85f;
            base_dust_warm = 0.0f;
        }
        else if (in.aerosol_mode == 3u)
        {
            base_albedo = 0.855f;
            base_g = 0.80f;
            base_angstrom = 0.40f;
            base_dust_warm = 1.0f;
        }
        else if (in.aerosol_mode == 0u)
        {
            const float rh = std::clamp(in.rh_pct, 5.0f, 100.0f);
            const float abs_lat = std::isfinite(lat_deg) ? static_cast<float>(std::abs(lat_deg)) : 40.0f;
            const float hot_w = std::clamp((in.temp_c - 22.0f) / 14.0f, 0.0f, 1.0f);
            const float dry_w = std::clamp((46.0f - rh) / 26.0f, 0.0f, 1.0f);
            const float washout_w = std::clamp(in.rain_mmh / 1.5f, 0.0f, 1.0f);
            const float arid_w = hot_w * dry_w * (1.0f - washout_w);
            const float humid_w = std::clamp((rh - 70.0f) / 20.0f, 0.0f, 1.0f);
            const float polar_w = std::clamp((abs_lat - 50.0f) / 18.0f, 0.0f, 1.0f);
            const float maritime_w = std::clamp(std::max({ humid_w * 0.75f, polar_w, washout_w }), 0.0f, 1.0f) * (1.0f - arid_w);
            const float cont_w = std::max(0.0f, 1.0f - arid_w - maritime_w);
            base_albedo = cont_w * 0.915f + maritime_w * 0.965f + arid_w * 0.855f;
            base_g = cont_w * 0.76f + maritime_w * 0.74f + arid_w * 0.80f;
            base_angstrom = cont_w * 1.15f + maritime_w * 0.85f + arid_w * 0.40f;
            base_dust_warm = arid_w;
        }

        // Fog/mist (large water droplets): neutral white (Angstrom ~ 0.05), high albedo (0.985), forward-peaked (g=0.84)
        const float fog_frac = std::clamp((6.0f - target_vis_km) / 5.0f, 0.0f, 1.0f);
        float target_albedo = base_albedo + (0.985f - base_albedo) * fog_frac;
        const float glare_off = (std::clamp(in.sun_glare, 0.0f, 1.0f) - 0.5f) * 0.24f;
        const float target_g = std::clamp(base_g + (0.84f - base_g) * fog_frac + glare_off, 0.50f, 0.88f);
        const float target_angstrom = base_angstrom * (1.0f - fog_frac) + 0.05f * fog_frac;
        const float target_dust_warm = base_dust_warm * (1.0f - fog_frac);

        const double sin_el = fog_solar_elevation_sin(lat_deg, lon_deg, sim_utc_s);
        const float night_u = static_cast<float>(std::clamp((0.02 - sin_el) / 0.14, 0.0, 1.0));
        const float night_frac = night_u * night_u * (3.0f - 2.0f * night_u);  // smoothstep: 0=day, 1=night
        float target_mie_blend = 1.0f;
        bool stock_night_yield = false;
        if (night_frac > 0.001f)
        {
            if (in.night_fog_mode == 0u)
            {
                // Mode 0 (Stock Blend): smoothly glide toward stock MSFS clear-night baseline
                // (ext=0.015/km, sh=1.20km, g=0.76) during twilight, then yield 100% to stock
                // MSFS Mie once fully dark (no racy in-place CB read-modify-write).
                const float st_ext = 0.015f;
                target_ext = target_ext + (st_ext - target_ext) * night_frac;
                target_sh_km = target_sh_km + (1.20f - target_sh_km) * night_frac;
                target_albedo = target_albedo + (0.92f - target_albedo) * night_frac;
                if (night_frac >= 0.99f)
                    stock_night_yield = true;
            }
            else if (in.night_fog_mode == 1u)
            {
                // Mode 1 (Balanced): smooth, continuous night haze cap (no step jumps) that keeps
                // moderate atmospheric haze without darkening the city horizon to black.
                const float night_ext = 0.28f * target_ext / (target_ext + 0.45f);
                target_ext = target_ext + (night_ext - target_ext) * night_frac;
                const float night_sh = std::max(target_sh_km, 1.05f);
                target_sh_km = target_sh_km + (night_sh - target_sh_km) * night_frac;
                target_albedo = target_albedo + (0.995f - target_albedo) * night_frac;
            }
            // Mode 2 (Full Physical): keep unattenuated Koschmieder extinction & scale height at night
        }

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
            angstrom_ = target_angstrom;
            dust_warm_ = target_dust_warm;
            ozone_du_ = target_ozone_du;
            mie_blend_ = target_mie_blend;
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
                angstrom_ += (target_angstrom - angstrom_) * alpha;
                dust_warm_ += (target_dust_warm - dust_warm_) * alpha;
                ozone_du_ += (target_ozone_du - ozone_du_) * alpha;
                mie_blend_ += (target_mie_blend - mie_blend_) * alpha;
            }
        }

        last_lat_ = lat_deg;
        last_lon_ = lon_deg;
        last_wall_s_ = wall_s;

        const float ext = std::clamp(std::exp(log_ext_), 0.004f, 14.0f);
        const float scat = ext * albedo_;

        // Angstrom spectral scaling + warm dust/smoke blue-channel absorption when atmosphere scattering is enabled
        const float ae = in.enable_atmo ? angstrom_ : (0.25f * (1.0f - fog_frac));
        const float dust_scat_rgb[3] = { 1.0f + 0.04f * dust_warm_, 1.0f, 1.0f - 0.14f * dust_warm_ };
        for (int c = 0; c < 3; ++c)
        {
            const float spec = std::exp2(ae * kAerosolSpectralLog2[c]);
            const float warm = in.enable_atmo ? dust_scat_rgb[c] : 1.0f;
            out.mie_scat_rgb[c] = scat * spec * warm;
            out.mie_ext_rgb[c] = ext * spec;
        }

        // Ozone Chappuis absorption (climatological DU * user sunset richness) and Rayleigh scattering
        // (reference Bodhaine * user sky clarity * subtle temperature air-density factor)
        const float oz_user = 0.50f + 1.00f * std::clamp(in.ozone_strength, 0.0f, 1.0f);
        const float oz_scale = (ozone_du_ / 300.0f) * oz_user;
        const float ray_user = 0.75f + 0.50f * std::clamp(in.sky_clarity, 0.0f, 1.0f);
        const float rho_fac = in.valid
            ? std::clamp(288.15f / (std::clamp(in.temp_c, -45.0f, 50.0f) + 273.15f), 0.94f, 1.06f)
            : 1.0f;
        const float ray_scale = ray_user * rho_fac;
        for (int c = 0; c < 3; ++c)
        {
            out.ozone_rgb[c] = kRefOzoneRgb[c] * oz_scale;
            out.rayleigh_rgb[c] = kRefRayleighRgb[c] * ray_scale;
        }

        // Neutral twilight brightness reduction (scales CBufferLightConstant_Z[1].xyz sun illuminance uniformly
        // after sunset / before sunrise, lowering sky brightness without shifting color toward blue).
        const float twi_strength = std::clamp(in.twilight_darken, 0.0f, 1.0f);
        const float twi_u = static_cast<float>(std::clamp((0.01 - sin_el) / 0.15, 0.0, 1.0));
        const float twi_s = twi_u * twi_u * (3.0f - 2.0f * twi_u);
        out.twilight_sun_mul = 1.0f - (0.88f * twi_strength) * twi_s;

        // Night moonlight brightness multiplier (scales CBufferLightConstant_Z[3].xyz moon illuminance idempotently)
        const float mb = std::clamp(in.moon_brightness, 0.0f, 1.0f);
        const float moon_user = (mb <= 0.5f) ? (0.15f + (mb / 0.5f) * 0.85f) : (1.0f + ((mb - 0.5f) / 0.5f) * 0.85f);
        const float ovc_dim = (in.valid && in.enable_atmo && in.sfc_cloud > 0.45f)
            ? (1.0f - 0.30f * std::clamp((in.sfc_cloud - 0.45f) / 0.55f, 0.0f, 1.0f))
            : 1.0f;
        out.moon_mul = std::clamp(moon_user * ovc_dim, 0.10f, 2.0f);

        out.active = true;
        out.patch_atmo = in.enable_atmo;
        out.patch_mie = in.enable_fog && in.valid && !stock_night_yield;
        out.mie_blend = stock_night_yield ? 0.0f : 1.0f;
        out.vis_km = std::clamp(3.912f / (ext + 0.015f), 0.25f, 50.0f);
        out.ozone_du = ozone_du_;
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
    float angstrom_ = 1.1f;
    float dust_warm_ = 0.0f;
    float ozone_du_ = 300.0f;
    float mie_blend_ = 1.0f;
    double last_lat_ = 0.0;
    double last_lon_ = 0.0;
    double last_wall_s_ = 0.0;
};

} // namespace cswx
