#define IMGUI_DISABLE_INCLUDE_IMCONFIG_H
#include <reshade.hpp>

#include "dwd_icon.h"
#include "fog_model.h"
#include "noaa_gfs.h"
#include "settings_store.h"
#include "weather_grid.h"
#include "wetness_model.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#pragma warning(push, 0)
#include <SimConnect.h>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;

// ---- Logging & IPC state

std::mutex g_log_mutex;
FILE *g_log_file = nullptr;
bool g_log_cleared = false;
HANDLE g_addon_mutex = nullptr;

void reset_log()
{
    const std::lock_guard lock(g_log_mutex);
    if (g_log_file)
    {
        fclose(g_log_file);
        g_log_file = nullptr;
    }
    const auto p = cswx::data_dir() / "clearstream.log";
    g_log_file = _wfsopen(p.c_str(), L"w", _SH_DENYNO);
    g_log_cleared = true;
}

void log_msg(const char *fmt, ...)
{
    const std::lock_guard lock(g_log_mutex);
    if (!g_log_file)
    {
        const auto p = cswx::data_dir() / "clearstream.log";
        g_log_file = _wfsopen(p.c_str(), g_log_cleared ? L"a" : L"w", _SH_DENYNO);
        g_log_cleared = true;
    }
    if (!g_log_file)
        return;
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    fprintf(g_log_file, "[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log_file, fmt, ap);
    va_end(ap);
    fputc('\n', g_log_file);
    fflush(g_log_file);
}

cswx::IpcChannel g_ipc;
cswx::TypedIpcChannel<uint8_t> g_grid_ipc;
cswx::TypedIpcChannel<cswx::SharedRouteProfile> g_route_ipc;
std::mutex g_state_mutex;
cswx::WeatherSettings g_settings;
uint32_t g_last_seq = 0;
std::atomic<uint64_t> g_ipc_grid_seq{0};
std::atomic<bool> g_ui_connected{false};

std::atomic<bool> g_sim_connected{false};
std::atomic<bool> g_session_active{false};
std::atomic<bool> g_session_reset_backup{false};
std::atomic<bool> g_snow_session_reset_backup{false};
std::atomic<bool> g_dyn_enabled{false};
std::atomic<bool> g_hook_active{false};
std::atomic<bool> g_capture_done{false};
std::atomic<bool> g_snow_capture_done{false};
std::atomic<bool> g_wet_capture_done{false};
std::atomic<bool> g_wet_override_active{false};
std::atomic<uint32_t> g_wet_target_bits{0};
std::atomic<uint32_t> g_live_rain_bits{0};
cswx::WetnessTracker g_wet_tracker;
cswx::FogTracker g_fog_tracker;
std::atomic<bool> g_fog_override_active{false};
std::mutex g_fog_param_mutex;
cswx::FogOutput g_fog_target{};
std::atomic<bool> g_has_pending_fog_cbs{false};
std::atomic<bool> g_fog_logged_patch{false};
std::atomic<bool> g_has_pending_light_cbs{false};
std::atomic<bool> g_light_logged_patch{false};
std::atomic<bool> g_tracking_cb{false};
std::atomic<int> g_sim_cam_state{0};
std::atomic<double> g_plane_lat{NAN};
std::atomic<double> g_plane_lon{NAN};
std::atomic<double> g_plane_alt_ft{NAN};
std::atomic<double> g_plane_gs_kt{NAN};
std::atomic<double> g_plane_hdg_deg{NAN};
std::atomic<float> g_wet_water_mm{0.0f};
std::atomic<int64_t> g_sim_utc_s{-1};
std::atomic<uint32_t> g_active_grid_n{0};

std::string g_provider_status = "Idle";
std::atomic<uint64_t> g_settings_ver{1};
std::atomic<bool> g_redirect_backups{false};
std::atomic<bool> g_redirect_snow_backups{false};
std::atomic<double> g_cb_lat{NAN};
std::atomic<double> g_cb_lon{NAN};
std::condition_variable g_build_cv;
std::mutex g_build_wake_mutex;

void wake_builder()
{
    g_build_cv.notify_one();
}

void update_tracking_cb()
{
    const bool en = (g_capture_done.load(std::memory_order_relaxed) ||
                     g_snow_capture_done.load(std::memory_order_relaxed) ||
                     g_wet_capture_done.load(std::memory_order_relaxed)) &&
                    g_session_active.load(std::memory_order_relaxed) &&
                    g_dyn_enabled.load(std::memory_order_relaxed);
    g_tracking_cb.store(en, std::memory_order_release);
}

void sync_ipc()
{
    cswx::SharedState *st = g_ipc.ptr();
    if (!st)
        return;

    bool changed = false;
    {
        const std::lock_guard lock(g_state_mutex);
        static bool s_ui_was_connected = false;
        const ULONGLONG hb = st->ui_heartbeat_ms;
        const bool ui_alive = (hb != 0 && (GetTickCount64() - hb) < 5000ULL);
        g_ui_connected.store(ui_alive, std::memory_order_relaxed);

        if (st->settings_seq != g_last_seq && st->settings_seq != 0)
        {
            g_settings = g_ipc.read_settings();
            g_last_seq = st->settings_seq;
            cswx::save_settings_ini(g_settings);
            g_dyn_enabled.store(g_settings.dynamic_clouds, std::memory_order_relaxed);
            g_settings_ver.fetch_add(1, std::memory_order_relaxed);
            update_tracking_cb();
            changed = true;
            log_msg("settings updated: dyn=%d prov=%u eu=%d snow=%d wet=%d hist=%d scatter=%.2f blend=%.2f smooth=%.2f struct=%.2f",
                    g_settings.dynamic_clouds, static_cast<unsigned>(g_settings.provider), g_settings.icon_eu,
                    g_settings.inject_snow, g_settings.persistent_wetness, g_settings.historical, g_settings.scatter,
                    g_settings.cell_blend, g_settings.grid_smooth, g_settings.cloud_structure);
        }

        if (s_ui_was_connected && !ui_alive)
        {
            s_ui_was_connected = false;
            if (g_settings.dynamic_clouds)
            {
                g_settings.dynamic_clouds = false;
                cswx::save_settings_ini(g_settings);
                g_ipc.write_settings(g_settings);
                g_last_seq = st->settings_seq;
                g_dyn_enabled.store(false, std::memory_order_relaxed);
                g_settings_ver.fetch_add(1, std::memory_order_relaxed);
                g_redirect_backups.store(false, std::memory_order_release);
                g_redirect_snow_backups.store(false, std::memory_order_release);
                g_wet_override_active.store(false, std::memory_order_release);
                g_wet_target_bits.store(0u, std::memory_order_relaxed);
                g_fog_override_active.store(false, std::memory_order_release);
                update_tracking_cb();
                changed = true;
                log_msg("intent [restore]: companion app closed; restoring stock MSFS weather");
            }
        }
        else if (ui_alive)
        {
            s_ui_was_connected = true;
        }

        st->sim_connected = g_sim_connected.load(std::memory_order_relaxed) ? 1u : 0u;
        st->session_active = g_session_active.load(std::memory_order_relaxed) ? 1u : 0u;
        st->hook_active = g_hook_active.load(std::memory_order_relaxed) ? 1u : 0u;
        const bool is_icon = (g_settings.provider == cswx::Provider::DwdIcon);
        st->data_ready = (is_icon ? dwd_icon::is_ready() : noaa_gfs::is_ready()) ? 1u : 0u;
        st->data_fetching = (is_icon ? dwd_icon::is_fetching() : noaa_gfs::is_fetching()) ? 1u : 0u;
        st->active_grid_n = g_active_grid_n.load(std::memory_order_relaxed);
        st->plane_lat = g_plane_lat.load(std::memory_order_relaxed);
        st->plane_lon = g_plane_lon.load(std::memory_order_relaxed);
        st->plane_alt_ft = g_plane_alt_ft.load(std::memory_order_relaxed);
        st->plane_gs_kt = g_plane_gs_kt.load(std::memory_order_relaxed);
        st->plane_hdg_deg = g_plane_hdg_deg.load(std::memory_order_relaxed);
        st->sim_utc_s = g_sim_utc_s.load(std::memory_order_relaxed);
        st->water_mm = g_wet_water_mm.load(std::memory_order_relaxed);
        st->shader_wetness = std::bit_cast<float>(g_wet_target_bits.load(std::memory_order_relaxed));
        st->grid_seq = g_ipc_grid_seq.load(std::memory_order_acquire);
        std::snprintf(st->status_text, sizeof(st->status_text), "%s", g_provider_status.c_str());
    }
    if (changed)
        wake_builder();
}

// ---- SimConnect client thread

std::thread g_sim_thread;
std::atomic<bool> g_stop_threads{false};

enum SimEventId : DWORD
{
    EV_FLIGHT_LOADED = 1,
};

struct SimTelemetry
{
    double lat_deg;
    double lon_deg;
    double alt_ft;
    double gs_kt;
    double hdg_deg;
    double zulu_sec;
    double zulu_day;
    double zulu_month;
    double zulu_year;
    double camera_state;
};

int g_sim_menu_ticks = 0;
bool g_sim_flight_is_menu = false;

bool is_menu_camera_state(int cam)
{
    switch (cam)
    {
    case 0:  // Uninitialized
    case 10: // World Map
    case 11: // Hangar RTC
    case 12: // Hangar Custom / World Map
    case 13: // Menu RTC
    case 19: // Hangar
    case 30: // World Map Idle / pre-spawn
    case 32: // Main Menu
    case 34: // Transitional UI
    case 36: // Flight Loading screen
        return true;
    default:
        return false;
    }
}

bool contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle)
        return false;
    const size_t nlen = std::strlen(needle);
    for (const char *p = haystack; *p; ++p)
    {
        size_t i = 0;
        while (i < nlen && p[i] && std::tolower(static_cast<unsigned char>(p[i])) ==
                                       std::tolower(static_cast<unsigned char>(needle[i])))
        {
            ++i;
        }
        if (i == nlen)
            return true;
    }
    return false;
}

int64_t sim_time_to_utc(const SimTelemetry &t)
{
    const int yr = static_cast<int>(std::lround(t.zulu_year));
    const int mo = static_cast<int>(std::lround(t.zulu_month));
    const int dy = static_cast<int>(std::lround(t.zulu_day));
    if (yr < 1970 || yr > 2100 || mo < 1 || mo > 12 || dy < 1 || dy > 31)
        return -1;
    struct tm tm_utc = {};
    tm_utc.tm_year = yr - 1900;
    tm_utc.tm_mon = mo - 1;
    tm_utc.tm_mday = dy;
    const time_t day_s = _mkgmtime(&tm_utc);
    if (day_s == static_cast<time_t>(-1))
        return -1;
    return static_cast<int64_t>(day_s) + static_cast<int64_t>(std::floor(t.zulu_sec));
}

void set_session_active_state(bool active, const char *why, int cam, double lat, double lon)
{
    const bool prev = g_session_active.exchange(active, std::memory_order_acq_rel);
    if (prev == active)
        return;

    if (active)
    {
        g_session_reset_backup.store(true, std::memory_order_release);
        g_snow_session_reset_backup.store(true, std::memory_order_release);
        log_msg("intent [session]: entered flight session (%s, cam=%d, lat=%.3f, lon=%.3f)", why, cam, lat, lon);
    }
    else
    {
        g_redirect_backups.store(false, std::memory_order_release);
        g_redirect_snow_backups.store(false, std::memory_order_release);
        g_cb_lat.store(NAN, std::memory_order_relaxed);
        g_cb_lon.store(NAN, std::memory_order_relaxed);
        g_active_grid_n.store(0, std::memory_order_relaxed);
        log_msg("intent [session]: left flight session (%s, cam=%d); ClearStream standby", why, cam);
    }
    update_tracking_cb();
    wake_builder();
}

void CALLBACK sim_dispatch_cb(SIMCONNECT_RECV *pData, DWORD, void *)
{
    if (pData->dwID == SIMCONNECT_RECV_ID_SIMOBJECT_DATA)
    {
        auto *obj = static_cast<const SIMCONNECT_RECV_SIMOBJECT_DATA *>(pData);
        if (obj->dwRequestID == 1)
        {
            const auto *t = reinterpret_cast<const SimTelemetry *>(&obj->dwData);
            if (std::isfinite(t->lat_deg) && std::isfinite(t->lon_deg))
            {
                g_plane_lat.store(t->lat_deg, std::memory_order_relaxed);
                g_plane_lon.store(t->lon_deg, std::memory_order_relaxed);
            }
            if (std::isfinite(t->alt_ft))
                g_plane_alt_ft.store(t->alt_ft, std::memory_order_relaxed);
            if (std::isfinite(t->gs_kt))
                g_plane_gs_kt.store(t->gs_kt, std::memory_order_relaxed);
            if (std::isfinite(t->hdg_deg))
                g_plane_hdg_deg.store(t->hdg_deg, std::memory_order_relaxed);
            const int64_t utc = sim_time_to_utc(*t);
            if (utc >= 0)
                g_sim_utc_s.store(utc, std::memory_order_relaxed);

            const int cam = std::isfinite(t->camera_state) ? static_cast<int>(std::lround(t->camera_state)) : 0;
            const int prev_cam = g_sim_cam_state.exchange(cam, std::memory_order_relaxed);
            const bool valid_coords = std::isfinite(t->lat_deg) && std::isfinite(t->lon_deg) &&
                                      (std::abs(t->lat_deg) > 1e-4 || std::abs(t->lon_deg) > 1e-4);
            const bool in_flight_cam = !is_menu_camera_state(cam) &&
                                       !(cam == 35 && !g_session_active.load(std::memory_order_relaxed));
            if (in_flight_cam && valid_coords)
                g_sim_flight_is_menu = false;

            if (prev_cam != cam && (is_menu_camera_state(cam) != is_menu_camera_state(prev_cam)))
            {
                log_msg("intent [camera]: cam_state %d -> %d (%s, lat=%.3f, lon=%.3f)", prev_cam, cam,
                        in_flight_cam ? "in-flight" : "menu/loading", t->lat_deg, t->lon_deg);
            }

            if (in_flight_cam && valid_coords && utc >= 0 && !g_sim_flight_is_menu)
            {
                g_sim_menu_ticks = 0;
                set_session_active_state(true, "aircraft spawned", cam, t->lat_deg, t->lon_deg);
            }
            else
            {
                ++g_sim_menu_ticks;
                if (g_session_active.load(std::memory_order_relaxed) && g_sim_menu_ticks >= 2)
                    set_session_active_state(false, "menu/loading", cam, t->lat_deg, t->lon_deg);
            }
        }
    }
    else if (pData->dwID == SIMCONNECT_RECV_ID_EVENT_FILENAME)
    {
        const auto *fn = static_cast<const SIMCONNECT_RECV_EVENT_FILENAME *>(pData);
        if (fn->uEventID == EV_FLIGHT_LOADED)
        {
            const bool is_menu = contains_ci(fn->szFileName, "mainmenu");
            g_sim_flight_is_menu = is_menu;
            if (is_menu)
            {
                g_sim_menu_ticks = 2;
                set_session_active_state(false, "MAINMENU.FLT", g_sim_cam_state.load(std::memory_order_relaxed), 0.0,
                                         0.0);
            }
        }
    }
    else if (pData->dwID == SIMCONNECT_RECV_ID_QUIT)
    {
        g_sim_connected.store(false, std::memory_order_relaxed);
        set_session_active_state(false, "sim quit", 0, 0.0, 0.0);
    }
}

void sim_worker()
{
    log_msg("SimConnect worker started");
    while (!g_stop_threads.load(std::memory_order_relaxed))
    {
        HANDLE hSim = nullptr;
        if (FAILED(SimConnect_Open(&hSim, "ClearStreamWX", nullptr, 0, nullptr, 0)))
        {
            g_sim_connected.store(false, std::memory_order_relaxed);
            for (int i = 0; i < 20 && !g_stop_threads.load(); ++i)
                Sleep(100);
            continue;
        }
        log_msg("SimConnect connected");
        g_sim_connected.store(true, std::memory_order_relaxed);
        g_sim_menu_ticks = 0;
        g_sim_flight_is_menu = false;

        SimConnect_AddToDataDefinition(hSim, 1, "PLANE LATITUDE", "degrees");
        SimConnect_AddToDataDefinition(hSim, 1, "PLANE LONGITUDE", "degrees");
        SimConnect_AddToDataDefinition(hSim, 1, "INDICATED ALTITUDE", "feet");
        SimConnect_AddToDataDefinition(hSim, 1, "GROUND VELOCITY", "knots");
        SimConnect_AddToDataDefinition(hSim, 1, "PLANE HEADING DEGREES TRUE", "degrees");
        SimConnect_AddToDataDefinition(hSim, 1, "ZULU TIME", "seconds");
        SimConnect_AddToDataDefinition(hSim, 1, "ZULU DAY OF MONTH", "number");
        SimConnect_AddToDataDefinition(hSim, 1, "ZULU MONTH OF YEAR", "number");
        SimConnect_AddToDataDefinition(hSim, 1, "ZULU YEAR", "number");
        SimConnect_AddToDataDefinition(hSim, 1, "CAMERA STATE", "Enum");
        SimConnect_RequestDataOnSimObject(hSim, 1, 1, SIMCONNECT_OBJECT_ID_USER, SIMCONNECT_PERIOD_SECOND,
                                          SIMCONNECT_DATA_REQUEST_FLAG_DEFAULT);
        SimConnect_SubscribeToSystemEvent(hSim, EV_FLIGHT_LOADED, "FlightLoaded");

        while (!g_stop_threads.load(std::memory_order_relaxed) && g_sim_connected.load(std::memory_order_relaxed))
        {
            SimConnect_CallDispatch(hSim, sim_dispatch_cb, nullptr);
            sync_ipc();

            cswx::WeatherSettings s;
            {
                const std::lock_guard lock(g_state_mutex);
                s = g_settings;
            }
            const bool session_on = g_session_active.load(std::memory_order_relaxed);
            const double sim_lat = g_plane_lat.load(std::memory_order_relaxed);
            const double sim_lon = g_plane_lon.load(std::memory_order_relaxed);
            const double cb_lat = g_cb_lat.load(std::memory_order_relaxed);
            const double cb_lon = g_cb_lon.load(std::memory_order_relaxed);
            const double use_lat = std::isfinite(cb_lat) ? cb_lat : sim_lat;
            const double use_lon = std::isfinite(cb_lon) ? cb_lon : sim_lon;
            const int64_t utc = g_sim_utc_s.load(std::memory_order_relaxed);

            const bool ui_on = g_ui_connected.load(std::memory_order_relaxed);
            const bool need_wx = session_on && (s.dynamic_clouds || ui_on);
            const bool use_gfs = need_wx && (s.provider == cswx::Provider::NoaaGfs);
            const bool use_icon = need_wx && (s.provider == cswx::Provider::DwdIcon);

            static bool prev_init = false;
            static bool prev_gfs = false, prev_icon = false, prev_eu = false, prev_hist = false;
            static float prev_sc = -1.0f, prev_cb = -1.0f, prev_gs = -1.0f;
            static int64_t prev_utc = -2;
            static double prev_lat = NAN, prev_lon = NAN;

            const bool params_changed = !prev_init || prev_sc != s.scatter || prev_cb != s.cell_blend ||
                                        prev_gs != s.grid_smooth;
            const bool time_changed = !prev_init || prev_hist != s.historical || prev_utc != utc;
            const bool pos_changed = !prev_init || prev_eu != s.icon_eu ||
                                     (std::isfinite(use_lat) != std::isfinite(prev_lat)) ||
                                     (std::isfinite(use_lat) && (std::abs(use_lat - prev_lat) > 1e-4 ||
                                                                 std::abs(use_lon - prev_lon) > 1e-4));

            if (params_changed)
            {
                noaa_gfs::set_params(s.scatter, s.cell_blend, s.grid_smooth);
                dwd_icon::set_params(s.scatter, s.cell_blend, s.grid_smooth);
                prev_sc = s.scatter;
                prev_cb = s.cell_blend;
                prev_gs = s.grid_smooth;
            }
            if (time_changed)
            {
                noaa_gfs::set_time(utc, s.historical);
                dwd_icon::set_time(utc, s.historical);
                prev_hist = s.historical;
                prev_utc = utc;
            }
            if (!prev_init || prev_gfs != use_gfs)
            {
                noaa_gfs::set_active(use_gfs);
                prev_gfs = use_gfs;
            }
            if (!prev_init || prev_icon != use_icon || pos_changed)
            {
                dwd_icon::set_active(use_icon, s.icon_eu, use_lat, use_lon);
                prev_icon = use_icon;
                prev_eu = s.icon_eu;
                prev_lat = use_lat;
                prev_lon = use_lon;
            }

            static ULONGLONG last_wet_log_ms = 0;
            static float prev_logged_wet = -1.0f;
            static bool prev_wet_hist = false, prev_wet_eu = false;
            static cswx::Provider prev_wet_prov = cswx::Provider::DwdIcon;
            static bool prev_wet_active = false;
            static uint64_t prev_prov_ver = 0;
            static int64_t prev_wake_utc = -2;
            const uint64_t cur_prov_ver = (s.provider == cswx::Provider::DwdIcon) ? dwd_icon::data_version()
                                                                                  : noaa_gfs::data_version();
            if (cur_prov_ver != prev_prov_ver ||
                (s.historical && std::abs(utc - prev_wake_utc) >= 60LL))
            {
                prev_prov_ver = cur_prov_ver;
                prev_wake_utc = utc;
                if (session_on && s.dynamic_clouds)
                    wake_builder();
            }
            if (session_on && s.dynamic_clouds && s.persistent_wetness && std::isfinite(use_lat) &&
                std::isfinite(use_lon))
            {
                const bool wet_mode_changed = !prev_wet_active || prev_wet_hist != s.historical ||
                                              prev_wet_eu != s.icon_eu || prev_wet_prov != s.provider;
                cswx::SurfaceDryingInput din{};
                din.force_resync = wet_mode_changed;
                bool ready_wet = false;
                if (s.provider == cswx::Provider::DwdIcon)
                {
                    dwd_icon::SurfaceWeather sw{};
                    if (dwd_icon::query_surface_weather(use_lat, use_lon, utc, sw) && sw.valid)
                    {
                        din.have_past_rain = (sw.past_hours > 0);
                        din.snapshot_covers_target = sw.covers_target;
                        din.data_seq = sw.data_seq;
                        din.past_hours = sw.past_hours;
                        for (int b = 0; b < 6; ++b)
                            din.past_rain_mm[b] = sw.past_rain_mm[b];
                        din.rain_now_mmh = sw.rain_now_mmh;
                        din.temp_c = sw.temp_c;
                        din.rh_pct = sw.rh_pct;
                        din.wind_ms = sw.wind_ms;
                        din.clct_pct = sw.clct_pct;
                        ready_wet = true;
                    }
                }
                else
                {
                    din.data_seq = cur_prov_ver;
                    din.snapshot_covers_target = true;
                    din.rain_now_mmh = std::bit_cast<float>(g_live_rain_bits.load(std::memory_order_relaxed));
                    ready_wet = true;
                }

                if (ready_wet)
                {
                    prev_wet_active = true;
                    prev_wet_hist = s.historical;
                    prev_wet_eu = s.icon_eu;
                    prev_wet_prov = s.provider;
                    const double wall_s = static_cast<double>(GetTickCount64()) * 0.001;
                    const int64_t eff_utc = (utc > 0) ? utc : static_cast<int64_t>(std::time(nullptr));
                    const cswx::WetnessOutput wo = g_wet_tracker.update(use_lat, use_lon, eff_utc, wall_s, din);
                    g_wet_water_mm.store(wo.water_mm, std::memory_order_relaxed);
                    g_wet_target_bits.store(std::bit_cast<uint32_t>(wo.shader_wetness), std::memory_order_release);
                    g_wet_override_active.store(true, std::memory_order_release);

                    const ULONGLONG now_w_ms = GetTickCount64();
                    const bool changed_state =
                        (prev_logged_wet < 0.0f) || ((wo.shader_wetness > 0.01f) != (prev_logged_wet > 0.01f)) ||
                        (std::abs(wo.shader_wetness - prev_logged_wet) >= 0.4f);
                    if (changed_state || (wo.shader_wetness > 0.01f && now_w_ms - last_wet_log_ms >= 30000ULL))
                    {
                        last_wet_log_ms = now_w_ms;
                        prev_logged_wet = wo.shader_wetness;
                        log_msg("intent [wetness]: water=%.2fmm rain=%.2fmm/h dry=%.2fmm/h T=%.1fC RH=%.0f%% W=%.1fm/s "
                                "CLCT=%.0f%% hist=%dh -> cb1[26].w=%.2f",
                                wo.water_mm, din.rain_now_mmh, wo.drying_mmh, din.temp_c, din.rh_pct, din.wind_ms,
                                din.clct_pct, din.past_hours, wo.shader_wetness);
                    }
                }
            }
            else
            {
                if (g_wet_override_active.exchange(false, std::memory_order_release))
                    g_wet_target_bits.store(0u, std::memory_order_relaxed);
                if (!session_on || !s.dynamic_clouds || !s.persistent_wetness)
                {
                    g_wet_tracker.reset();
                    prev_logged_wet = -1.0f;
                    prev_wet_active = false;
                }
            }

            // Atmosphere, Sky, Haze & Volumetric Fog (SkyAtmosphere CB injection, smooth global transitions)
            static ULONGLONG last_fog_log_ms = 0;
            static float prev_logged_vis = -1.0f;
            static bool prev_fog_active = false;
            static cswx::Provider prev_fog_prov = cswx::Provider::DwdIcon;
            static uint32_t prev_night_fog_mode = 1;
            static uint32_t prev_aerosol_mode = 0;
            static float prev_twilight_darken = -1.0f;
            static float prev_sky_clarity = -1.0f;
            static float prev_ozone_strength = -1.0f;
            static float prev_haze_density = -1.0f;
            static float prev_sun_glare = -1.0f;
            static float prev_moon_brightness = -1.0f;
            if (session_on && s.dynamic_clouds && (s.inject_fog || s.inject_atmosphere) && std::isfinite(use_lat) &&
                std::isfinite(use_lon))
            {
                cswx::FogInput fin{};
                fin.enable_fog = s.inject_fog;
                fin.enable_atmo = s.inject_atmosphere;
                fin.night_fog_mode = s.night_fog_mode;
                fin.aerosol_mode = s.aerosol_mode;
                fin.twilight_darken = s.twilight_darken;
                fin.sky_clarity = s.sky_clarity;
                fin.ozone_strength = s.ozone_strength;
                fin.haze_density = s.haze_density;
                fin.sun_glare = s.sun_glare;
                fin.moon_brightness = s.moon_brightness;
                fin.force_snap = !prev_fog_active || (prev_fog_prov != s.provider) ||
                                 (prev_night_fog_mode != s.night_fog_mode) ||
                                 (prev_aerosol_mode != s.aerosol_mode) ||
                                 (std::abs(prev_twilight_darken - s.twilight_darken) > 0.005f) ||
                                 (std::abs(prev_sky_clarity - s.sky_clarity) > 0.005f) ||
                                 (std::abs(prev_ozone_strength - s.ozone_strength) > 0.005f) ||
                                 (std::abs(prev_haze_density - s.haze_density) > 0.005f) ||
                                 (std::abs(prev_sun_glare - s.sun_glare) > 0.005f) ||
                                 (std::abs(prev_moon_brightness - s.moon_brightness) > 0.005f);
                if (s.inject_fog)
                {
                    if (s.provider == cswx::Provider::DwdIcon)
                    {
                        dwd_icon::SurfaceWeather sw{};
                        if (dwd_icon::query_surface_weather(use_lat, use_lon, utc, sw) && sw.valid)
                        {
                            fin.valid = true;
                            fin.has_vis_m = false;
                            fin.rh_pct = sw.rh_pct;
                            fin.temp_c = sw.temp_c;
                            fin.rain_mmh = sw.rain_now_mmh;
                            fin.sfc_cloud = sw.sfc_cloud;
                        }
                    }
                    else
                    {
                        noaa_gfs::SurfaceWeather sw{};
                        if (noaa_gfs::query_surface_weather(use_lat, use_lon, sw) && sw.valid)
                        {
                            fin.valid = true;
                            fin.has_vis_m = sw.has_vis;
                            fin.vis_m = sw.vis_m;
                            fin.rh_pct = sw.rh_pct;
                            fin.temp_c = sw.temp_c;
                            fin.rain_mmh = sw.rain_mmh;
                            fin.sfc_cloud = sw.sfc_cloud;
                        }
                    }
                }
                if (fin.valid || fin.enable_atmo)
                {
                    prev_fog_active = true;
                    prev_fog_prov = s.provider;
                    prev_night_fog_mode = s.night_fog_mode;
                    prev_aerosol_mode = s.aerosol_mode;
                    prev_twilight_darken = s.twilight_darken;
                    prev_sky_clarity = s.sky_clarity;
                    prev_ozone_strength = s.ozone_strength;
                    prev_haze_density = s.haze_density;
                    prev_sun_glare = s.sun_glare;
                    prev_moon_brightness = s.moon_brightness;
                    const double wall_s = static_cast<double>(GetTickCount64()) * 0.001;
                    const int64_t eff_utc = (utc > 0) ? utc : static_cast<int64_t>(std::time(nullptr));
                    const cswx::FogOutput fo = g_fog_tracker.update(use_lat, use_lon, eff_utc, wall_s, fin);
                    {
                        const std::lock_guard flock(g_fog_param_mutex);
                        g_fog_target = fo;
                    }
                    g_fog_override_active.store(fo.active, std::memory_order_release);

                    const ULONGLONG now_f_ms = GetTickCount64();
                    const bool vis_changed =
                        (prev_logged_vis < 0.0f) || (std::abs(fo.vis_km - prev_logged_vis) >= 1.5f) ||
                        ((fo.vis_km < 5.0f) && (std::abs(fo.vis_km - prev_logged_vis) >= 0.4f));
                    if (vis_changed || (fo.patch_mie && fo.vis_km < 12.0f && now_f_ms - last_fog_log_ms >= 30000ULL))
                    {
                        last_fog_log_ms = now_f_ms;
                        prev_logged_vis = fo.vis_km;
                        log_msg("intent [atmo/fog]: atmo=%d(O3=%.0fDU) fog=%d(vis=%.2fkm RH=%.0f%% sfc_cld=%.2f "
                                "rain=%.2fmm/h) nmode=%u blend=%.2f -> mie_ext=%.3f/km sh=%.2fkm g=%.2f",
                                fo.patch_atmo ? 1 : 0, fo.ozone_du, fo.patch_mie ? 1 : 0, fo.vis_km, fin.rh_pct,
                                fin.sfc_cloud, fin.rain_mmh, fin.night_fog_mode, fo.mie_blend, fo.mie_ext_rgb[1],
                                -1.0f / std::min(-0.01f, fo.mie_exp_scale), fo.mie_phase_g);
                    }
                }
            }
            else
            {
                g_fog_override_active.store(false, std::memory_order_release);
                if (!session_on || !s.dynamic_clouds || (!s.inject_fog && !s.inject_atmosphere))
                {
                    g_fog_tracker.reset();
                    prev_logged_vis = -1.0f;
                    prev_fog_active = false;
                }
            }

            prev_init = true;

            Sleep(100);
        }

        SimConnect_Close(hSim);
        g_sim_connected.store(false, std::memory_order_relaxed);
        g_sim_cam_state.store(0, std::memory_order_relaxed);
        set_session_active_state(false, "SimConnect disconnected", 0, 0.0, 0.0);
        log_msg("SimConnect disconnected");
    }
}

// ---- Clean-room D3D12 / ReShade weather-map texture injection

struct DescriptorEntry
{
    reshade::api::descriptor_type type = reshade::api::descriptor_type::shader_resource_view;
    uint64_t view_or_buf = 0;
    uint64_t buf_offset = 0;
    uint64_t buf_size = 0;
};

struct BoundSlot
{
    uint64_t heap = 0;
    uint32_t offset = 0;
    uint32_t count = 0;
};

struct CmdState
{
    reshade::api::pipeline compute_pso = {0};
    reshade::api::pipeline_layout compute_layout = {0};
    std::unordered_map<uint32_t, BoundSlot> tables;
};

struct CbBinding
{
    uint64_t buf = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct CbTransform
{
    bool valid = false;
    float p0[4] = {};
    float p2[4] = {};
    float g110[4] = {};
    float g111[4] = {};
    float g112[4] = {};
    float g117[4] = {};
};

std::mutex g_pso_mutex;
std::unordered_map<uint64_t, bool> g_cloud_psos;
std::atomic<bool> g_has_cloud_pso{false};
std::atomic<uint64_t> g_fast_cloud_pso{0};
thread_local uint64_t tl_cloud_cmd = 0;
std::atomic<uint64_t> g_active_cloud_cmd{0};

std::unordered_map<uint64_t, bool> g_snow_psos;
std::atomic<bool> g_has_snow_pso{false};
std::atomic<uint64_t> g_fast_snow_pso{0};
thread_local uint64_t tl_snow_cmd = 0;
std::atomic<uint64_t> g_active_snow_cmd{0};

std::unordered_map<uint64_t, bool> g_atmo_psos;
std::atomic<bool> g_has_atmo_pso{false};
std::atomic<uint64_t> g_atmo_pso_gen{1};
thread_local uint64_t tl_atmo_cmd = 0;

std::unordered_map<uint64_t, bool> g_atmo_ps_psos;
std::atomic<bool> g_has_atmo_ps_pso{false};
std::atomic<uint64_t> g_atmo_ps_pso_gen{1};
thread_local uint64_t tl_atmo_ps_cmd = 0;

std::unordered_map<uint64_t, bool> g_gbuffer_psos;
std::atomic<bool> g_has_gbuffer_pso{false};
std::atomic<uint64_t> g_fast_gbuffer_pso{0};
std::atomic<uint64_t> g_gbuffer_pso_gen{1};
std::atomic<uint64_t> g_wet_cb1_expected_size{0};
std::atomic<uint64_t> g_wet_param_mask{0};
std::atomic<bool> g_wet_is_upload{false};
std::atomic<bool> g_has_pending_wet_cbs{false};
uint32_t g_wet_cb_slot = 1u;
std::atomic<bool> g_wet_logged_patch{false};
std::atomic<bool> g_wet_logged_nonzero{false};
bool g_wet_logged_first_pso = false;
reshade::api::resource g_wet_upload_buf = {0};
thread_local std::unordered_map<uint64_t, std::unordered_map<uint32_t, BoundSlot>> tl_gfx_tables;
thread_local uint64_t tl_wet_gbuffer_cmd = 0;

struct WetPendingTbl
{
    uint32_t param = 0;
    reshade::api::descriptor_table tbl = {0};
};
thread_local std::unordered_map<uint64_t, std::vector<WetPendingTbl>> tl_wet_pending_tbls;

struct WetUploadTarget
{
    uint64_t buf = 0;
    uint64_t offset = 0;
    uint32_t bits = 0;
};
struct FrameWetCb
{
    uint64_t buf = 0;
    uint64_t offset = 0;
};
std::mutex g_wet_exec_mutex;
reshade::api::device *g_wet_exec_dev = nullptr;
std::unordered_map<uint64_t, std::vector<WetUploadTarget>> g_cmd_wet_uploads;
std::vector<FrameWetCb> g_pending_wet_cbs;
std::unordered_map<uint64_t, std::vector<FrameWetCb>> g_pending_fog_cbs;
std::unordered_map<uint64_t, std::vector<FrameWetCb>> g_pending_light_cbs;

struct TrackedCbBuf
{
    uint64_t bytes = 0;
    bool is_upload = false;
    bool is_default = false;
};

// Pre-capture GPU descriptor/resource state (idle once g_capture_done == true)
std::mutex g_gpu_mutex;
std::unordered_map<uint64_t, uint64_t> g_view_to_res;
std::unordered_map<uint64_t, reshade::api::resource_desc> g_res_descs;
std::unordered_map<uint64_t, std::unordered_map<uint32_t, DescriptorEntry>> g_heap_slots;
thread_local std::unordered_map<uint64_t, CmdState> tl_cmd_states;

// Lightweight CBV tracking (paged bitmask array for O(1) lookup, zero per-slot allocations)
struct CbHeapPage
{
    std::array<uint64_t, 16> present{};
    std::array<CbBinding, 1024> slots{};
};

struct CbHeapTable
{
    std::vector<std::unique_ptr<CbHeapPage>> pages;

    void set(uint32_t idx, const CbBinding &b)
    {
        const uint32_t pi = idx >> 10;
        if (pi >= 4096u)
            return;
        const uint32_t si = idx & 1023u;
        if (pi >= pages.size())
            pages.resize(pi + 1u);
        if (!pages[pi])
            pages[pi] = std::make_unique<CbHeapPage>();
        pages[pi]->slots[si] = b;
        pages[pi]->present[si >> 6] |= (1ULL << (si & 63u));
    }

    bool get(uint32_t idx, CbBinding &out) const
    {
        const uint32_t pi = idx >> 10;
        if (pi >= pages.size() || !pages[pi])
            return false;
        const uint32_t si = idx & 1023u;
        const CbHeapPage *pg = pages[pi].get();
        if ((pg->present[si >> 6] & (1ULL << (si & 63u))) == 0)
            return false;
        out = pg->slots[si];
        return out.buf != 0;
    }

    void clear(uint32_t idx)
    {
        const uint32_t pi = idx >> 10;
        if (pi >= pages.size() || !pages[pi])
            return;
        const uint32_t si = idx & 1023u;
        pages[pi]->present[si >> 6] &= ~(1ULL << (si & 63u));
        pages[pi]->slots[si] = {};
    }

    bool erase_buffer(uint64_t buf)
    {
        if (buf == 0)
            return false;
        bool removed = false;
        for (const auto &pg_ptr : pages)
        {
            if (!pg_ptr)
                continue;
            for (uint32_t w = 0; w < 16u; ++w)
            {
                uint64_t active = pg_ptr->present[w];
                while (active != 0)
                {
                    const uint32_t b = static_cast<uint32_t>(std::countr_zero(active));
                    const uint32_t si = (w << 6) + b;
                    if (pg_ptr->slots[si].buf == buf)
                    {
                        pg_ptr->present[w] &= ~(1ULL << b);
                        pg_ptr->slots[si] = {};
                        removed = true;
                    }
                    active &= (active - 1ULL);
                }
            }
        }
        return removed;
    }

    bool has_any_in_range(uint32_t start, uint32_t count) const
    {
        uint32_t pos = start;
        const uint32_t end = start + count;
        while (pos < end)
        {
            const uint32_t pi = pos >> 10;
            if (pi >= pages.size())
                return false;
            const CbHeapPage *pg = pages[pi].get();
            const uint32_t page_end = std::min(end, (pi + 1u) << 10);
            if (!pg)
            {
                pos = page_end;
                continue;
            }
            const uint32_t w = (pos & 1023u) >> 6;
            const uint32_t bit_lo = pos & 63u;
            const uint32_t word_end = std::min(page_end, (pos & ~63u) + 64u);
            const uint32_t nbits = word_end - pos;
            const uint64_t mask = (nbits >= 64u) ? (~0ULL << bit_lo) : (((1ULL << nbits) - 1ULL) << bit_lo);
            if ((pg->present[w] & mask) != 0)
                return true;
            pos = word_end;
        }
        return false;
    }
};

struct TlCmdTable
{
    uint64_t cmd = 0;
    BoundSlot table{};
};
thread_local std::array<TlCmdTable, 4> tl_cmd_cb{};
thread_local uint32_t tl_cmd_cb_next = 0;
thread_local std::array<TlCmdTable, 4> tl_cmd_ps_cb{};
thread_local uint32_t tl_cmd_ps_cb_next = 0;

std::mutex g_cb_mutex;
constexpr size_t kMaxFastCbHeaps = 512;
std::array<std::atomic<uint64_t>, kMaxFastCbHeaps> g_cb_heaps{};
std::atomic<uint32_t> g_cb_heap_count{0};
std::unordered_map<uint64_t, CbHeapTable> g_cb_heap_slots;
std::unordered_map<uint64_t, TrackedCbBuf> g_cb_buf_info;
std::atomic<bool> g_has_cb_buf_info{false};
std::atomic<uint64_t> g_cb_buf_gen{1};
std::unordered_map<uint64_t, BoundSlot> g_cmd_cb_table;
uint32_t g_cb_table_param = UINT32_MAX;
uint32_t g_cb0_slot = UINT32_MAX;  // User/METAR (768..10528 B)
uint32_t g_cb1_slot = UINT32_MAX;  // Global (4864 B)
uint32_t g_cb2_slot = UINT32_MAX;  // PostProcess (256 B)
std::atomic<uint64_t> g_cb0_expected_size{0};
std::atomic<uint64_t> g_cb1_expected_size{0};
std::atomic<uint64_t> g_cb2_expected_size{0};
std::atomic<uint64_t> g_snow_cb1_expected_size{0};
std::atomic<uint64_t> g_snow_cb2_expected_size{0};
CbBinding g_last_cb0{};
CbBinding g_last_cb1{};
CbBinding g_last_cb2{};
bool g_cb1_needs_barrier = false;
bool g_cb2_needs_barrier = false;
std::atomic<bool> g_metar_rain_logged{false};

bool pre_capture_pending()
{
    if (!g_capture_done.load(std::memory_order_relaxed))
        return true;
    return !g_snow_capture_done.load(std::memory_order_relaxed) && g_has_snow_pso.load(std::memory_order_relaxed);
}

bool is_supported_snow_fmt(reshade::api::format fmt)
{
    return fmt == reshade::api::format::r8_unorm || fmt == reshade::api::format::r16_unorm ||
           fmt == reshade::api::format::r16_float || fmt == reshade::api::format::r32_float ||
           fmt == reshade::api::format::r8g8_unorm || fmt == reshade::api::format::r16g16_unorm ||
           fmt == reshade::api::format::r16g16_float || fmt == reshade::api::format::r8g8b8a8_unorm ||
           fmt == reshade::api::format::b8g8r8a8_unorm || fmt == reshade::api::format::r32g32b32a32_float;
}

bool matches_target_cb_size(uint64_t sz, uint64_t s0, uint64_t s1, uint64_t s2, uint64_t s3, uint64_t s4, uint64_t s5)
{
    if (sz == UINT64_MAX)
        return true;
    if (s1 == 0 || s2 == 0)
        return true;
    if (sz == s1 || sz == s2)
        return true;
    if (s0 != 0 && sz == s0)
        return true;
    if (s3 != 0 && sz == s3)
        return true;
    if (s4 != 0 && sz == s4)
        return true;
    if (s5 != 0 && sz == s5)
        return true;
    return false;
}

void note_cb_buffer_live(reshade::api::device *dev, reshade::api::resource buf)
{
    if (!dev || buf.handle == 0)
        return;
    const uint64_t gen = g_cb_buf_gen.load(std::memory_order_acquire);
    struct SeenBuf
    {
        uint64_t buf = 0;
        uint64_t gen = 0;
    };
    thread_local std::array<SeenBuf, 16> tl_seen{};
    thread_local uint32_t tl_next = 0;
    for (const auto &e : tl_seen)
    {
        if (e.buf == buf.handle && e.gen == gen)
            return;
    }
    {
        const std::lock_guard lock(g_cb_mutex);
        if (g_cb_buf_info.find(buf.handle) != g_cb_buf_info.end())
        {
            tl_seen[tl_next++ & 15u] = { buf.handle, g_cb_buf_gen.load(std::memory_order_relaxed) };
            return;
        }
    }
    const auto d = dev->get_resource_desc(buf);
    TrackedCbBuf info{};
    if (d.type == reshade::api::resource_type::buffer)
    {
        info.bytes = d.buffer.size;
        info.is_upload = (d.heap == reshade::api::memory_heap::upload);
        info.is_default = (d.heap == reshade::api::memory_heap::default_);
    }
    const std::lock_guard lock(g_cb_mutex);
    if (g_cb_buf_gen.load(std::memory_order_relaxed) != gen)
        return;
    g_cb_buf_info.try_emplace(buf.handle, info);
    g_has_cb_buf_info.store(true, std::memory_order_release);
    tl_seen[tl_next++ & 15u] = { buf.handle, gen };
}

bool is_cb_descriptor(reshade::api::descriptor_type t)
{
    return t == reshade::api::descriptor_type::constant_buffer ||
           t == reshade::api::descriptor_type::constant_buffer_with_dynamic_offset;
}

bool is_known_cb_heap(uint64_t heap)
{
    if (heap == 0)
        return false;
    const uint32_t raw_n = g_cb_heap_count.load(std::memory_order_acquire);
    const uint32_t n = std::min<uint32_t>(raw_n, kMaxFastCbHeaps);
    for (uint32_t i = 0; i < n; ++i)
    {
        if (g_cb_heaps[i].load(std::memory_order_relaxed) == heap)
            return true;
    }
    if (raw_n >= kMaxFastCbHeaps)
    {
        const std::lock_guard lock(g_cb_mutex);
        return g_cb_heap_slots.find(heap) != g_cb_heap_slots.end();
    }
    return false;
}

void register_cb_heap_locked(uint64_t heap)
{
    if (heap == 0)
        return;
    const uint32_t n = g_cb_heap_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < std::min<uint32_t>(n, kMaxFastCbHeaps); ++i)
    {
        if (g_cb_heaps[i].load(std::memory_order_relaxed) == heap)
            return;
    }
    if (n < kMaxFastCbHeaps)
    {
        g_cb_heaps[n].store(heap, std::memory_order_relaxed);
        g_cb_heap_count.store(n + 1, std::memory_order_release);
    }
    else
    {
        g_cb_heap_count.store(kMaxFastCbHeaps + 1, std::memory_order_release);
    }
}

struct CapturedTargets
{
    std::array<reshade::api::resource, 2> cloud_maps = {{ {0}, {0} }};
    std::array<reshade::api::resource, 2> rain_maps = {{ {0}, {0} }};
    std::array<reshade::api::resource, 2> backup_cloud = {{ {0}, {0} }};
    std::array<reshade::api::resource, 2> backup_rain = {{ {0}, {0} }};
    reshade::api::format cloud_fmt = reshade::api::format::unknown;
    reshade::api::format rain_fmt = reshade::api::format::unknown;

    std::array<reshade::api::resource, 2> snow_maps = {{ {0}, {0} }};
    std::array<reshade::api::resource, 2> backup_snow = {{ {0}, {0} }};
    reshade::api::format snow_fmt = reshade::api::format::unknown;
    uint32_t snow_w = 0;
    uint32_t snow_h = 0;
} g_targets;

reshade::api::resource g_upload_buf = {0};
reshade::api::resource g_snow_upload_buf = {0};
uint64_t g_snow_upload_buf_bytes = 0;
reshade::api::resource g_cb_readback = {0};
reshade::api::device *g_upload_dev = nullptr;
constexpr uint64_t kUploadCloudBytes = 256u * 256u * 32u * 4u;  // worst-case 8 MB slice offset
constexpr uint64_t kUploadRainBytes = 256u * 256u * 16u;        // worst-case 1 MB
constexpr uint64_t kUploadTotalBytes = kUploadCloudBytes + kUploadRainBytes;
constexpr uint64_t kCbReadbackBytes = 1024u;

uint32_t g_snow_cb_param = UINT32_MAX;
uint32_t g_snow_cb1_slot = UINT32_MAX;
uint32_t g_snow_cb2_slot = UINT32_MAX;
CbBinding g_snow_last_cb1{};
CbBinding g_snow_last_cb2{};
bool g_snow_cb1_needs_barrier = false;
bool g_snow_cb2_needs_barrier = false;
bool g_snow_logged_cb = false;
bool g_snow_logged_target = false;
bool g_snow_backup_initialized = false;
bool g_snow_injected_active = false;
bool g_snow_gpu_upload_pending = false;
ULONGLONG g_snow_last_cb_read_ms = 0;
CbBinding g_snow_last_read_cb1{};
CbBinding g_snow_last_read_cb2{};
CbTransform g_snow_last_read_cb{};

std::mutex g_snow_transform_mutex;
CbTransform g_snow_cb_snap;
std::atomic<uint64_t> g_snow_cb_snap_seq{0};

std::mutex g_snow_staging_mutex;
std::vector<uint8_t> g_snow_staging;
reshade::api::format g_snow_staging_fmt = reshade::api::format::unknown;
uint32_t g_snow_staging_w = 0;
uint32_t g_snow_staging_h = 0;
uint32_t g_snow_staging_row_len = 0;
double g_snow_staging_lat = NAN;
double g_snow_staging_lon = NAN;
CbTransform g_snow_staging_cb{};
uint64_t g_snow_staging_cb_seq = 0;
std::atomic<uint64_t> g_snow_staging_ready_seq{0};
uint64_t g_snow_uploaded_seq = 0;
double g_snow_uploaded_lat = NAN;
double g_snow_uploaded_lon = NAN;
CbTransform g_snow_uploaded_cb{};
std::vector<uint8_t> g_snow_sync_grid_table(cswx::kMaxGridTableBytes);
std::vector<uint8_t> g_snow_sync_buf;
uint32_t g_snow_sync_row_len = 0;

bool g_cb_copy_pending = false;
ULONGLONG g_cb_copy_ms = 0;
bool g_logged_cb_transform = false;
bool g_logged_cb_mode = false;
bool g_logged_target = false;
bool g_logged_wait_provider = false;
bool g_backup_initialized = false;
bool g_injected_active = false;
bool g_gpu_upload_pending = false;
ULONGLONG g_last_cb_read_ms = 0;
CbBinding g_last_read_cb1{};
CbBinding g_last_read_cb2{};
CbTransform g_last_read_cb{};
std::atomic<ULONGLONG> g_last_redirect_log_ms{0};
thread_local bool tl_in_own_copy = false;

// Background weather builder & double-buffered CPU staging (zero render-thread math)
std::mutex g_transform_mutex;
CbTransform g_cb_snap;
std::atomic<uint64_t> g_cb_snap_seq{0};

std::mutex g_staging_mutex;
std::vector<uint8_t> g_staging_clouds;
std::vector<uint8_t> g_staging_rain;
reshade::api::format g_staging_cloud_fmt = reshade::api::format::unknown;
reshade::api::format g_staging_rain_fmt = reshade::api::format::unknown;
double g_staging_lat = NAN;
double g_staging_lon = NAN;
CbTransform g_staging_cb{};
uint64_t g_staging_cb_seq = 0;
std::atomic<uint64_t> g_staging_ready_seq{0};
uint64_t g_uploaded_seq = 0;
double g_uploaded_lat = NAN;
double g_uploaded_lon = NAN;
CbTransform g_uploaded_cb{};
bool g_uploaded_has_rain = false;
std::vector<uint8_t> g_sync_grid_table(cswx::kMaxGridTableBytes);
std::vector<uint8_t> g_sync_clouds;
std::vector<uint8_t> g_sync_rain;
std::thread g_build_thread;

bool is_cloud_pso(uint64_t handle)
{
    if (handle == 0 || !g_has_cloud_pso.load(std::memory_order_relaxed))
        return false;
    if (handle == g_fast_cloud_pso.load(std::memory_order_relaxed))
        return true;
    const std::lock_guard lock(g_pso_mutex);
    return g_cloud_psos.find(handle) != g_cloud_psos.end();
}

bool is_snow_pso(uint64_t handle)
{
    if (handle == 0 || !g_has_snow_pso.load(std::memory_order_relaxed))
        return false;
    if (handle == g_fast_snow_pso.load(std::memory_order_relaxed))
        return true;
    const std::lock_guard lock(g_pso_mutex);
    return g_snow_psos.find(handle) != g_snow_psos.end();
}

bool is_gbuffer_pso(uint64_t handle)
{
    if (handle == 0 || !g_has_gbuffer_pso.load(std::memory_order_relaxed))
        return false;
    if (handle == g_fast_gbuffer_pso.load(std::memory_order_relaxed))
        return true;
    const uint64_t gen = g_gbuffer_pso_gen.load(std::memory_order_acquire);
    struct GbufPsoSlot
    {
        uint64_t pso = 0;
        uint64_t gen = 0;
        bool is_gbuf = false;
    };
    thread_local std::array<GbufPsoSlot, 8> tl_cache{};
    const size_t idx = (handle >> 4) & 7u;
    if (tl_cache[idx].pso == handle && tl_cache[idx].gen == gen)
        return tl_cache[idx].is_gbuf;

    bool hit = false;
    {
        const std::lock_guard lock(g_pso_mutex);
        hit = (g_gbuffer_psos.find(handle) != g_gbuffer_psos.end());
    }
    tl_cache[idx] = { handle, gen, hit };
    return hit;
}

bool is_atmo_pso(uint64_t handle)
{
    if (!g_has_atmo_pso.load(std::memory_order_relaxed))
        return false;
    const uint64_t gen = g_atmo_pso_gen.load(std::memory_order_acquire);
    struct AtmoPsoSlot
    {
        uint64_t pso = 0;
        uint64_t gen = 0;
        bool is_atmo = false;
    };
    thread_local std::array<AtmoPsoSlot, 16> tl_cache{};
    const size_t idx = (handle >> 4) & 15u;
    if (tl_cache[idx].pso == handle && tl_cache[idx].gen == gen)
        return tl_cache[idx].is_atmo;

    bool hit = false;
    {
        const std::lock_guard lock(g_pso_mutex);
        hit = (g_atmo_psos.find(handle) != g_atmo_psos.end());
    }
    tl_cache[idx] = { handle, gen, hit };
    return hit;
}

bool is_atmo_ps_pso(uint64_t handle)
{
    if (!g_has_atmo_ps_pso.load(std::memory_order_relaxed))
        return false;
    const uint64_t gen = g_atmo_ps_pso_gen.load(std::memory_order_acquire);
    struct AtmoPsSlot
    {
        uint64_t pso = 0;
        uint64_t gen = 0;
        bool is_atmo = false;
    };
    thread_local std::array<AtmoPsSlot, 16> tl_cache{};
    const size_t idx = (handle >> 4) & 15u;
    if (tl_cache[idx].pso == handle && tl_cache[idx].gen == gen)
        return tl_cache[idx].is_atmo;

    bool hit = false;
    {
        const std::lock_guard lock(g_pso_mutex);
        hit = (g_atmo_ps_psos.find(handle) != g_atmo_ps_psos.end());
    }
    tl_cache[idx] = { handle, gen, hit };
    return hit;
}

void on_init_pipeline(reshade::api::device *, reshade::api::pipeline_layout, uint32_t count,
                      const reshade::api::pipeline_subobject *subobjects, reshade::api::pipeline pso)
{
    static constexpr char kCloudMarker[] = "ch_cloudDensity";
    static constexpr char kSnowMarker[] = "ch_snowIceBlend";
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!subobjects[i].data)
            continue;
        if (subobjects[i].type == reshade::api::pipeline_subobject_type::compute_shader)
        {
            const auto *sd = static_cast<const reshade::api::shader_desc *>(subobjects[i].data);
            if (!sd->code || sd->code_size < sizeof(kCloudMarker) - 1)
                continue;
            const auto *beg = static_cast<const char *>(sd->code);
            const auto *end = beg + sd->code_size;
            if (std::search(beg, end, kCloudMarker, kCloudMarker + sizeof(kCloudMarker) - 1) != end)
            {
                const std::lock_guard lock(g_pso_mutex);
                g_cloud_psos[pso.handle] = true;
                if (g_fast_cloud_pso.load(std::memory_order_relaxed) == 0)
                    g_fast_cloud_pso.store(pso.handle, std::memory_order_relaxed);
                g_has_cloud_pso.store(true, std::memory_order_relaxed);
                log_msg("discovered ch_cloudDensity compute PSO (0x%llx, %zu bytes)",
                        static_cast<unsigned long long>(pso.handle), sd->code_size);
            }
            else if (std::search(beg, end, kSnowMarker, kSnowMarker + sizeof(kSnowMarker) - 1) != end)
            {
                const std::lock_guard lock(g_pso_mutex);
                g_snow_psos[pso.handle] = true;
                if (g_fast_snow_pso.load(std::memory_order_relaxed) == 0)
                    g_fast_snow_pso.store(pso.handle, std::memory_order_relaxed);
                g_has_snow_pso.store(true, std::memory_order_relaxed);
                log_msg("discovered ch_snowIceBlend compute PSO (0x%llx, %zu bytes)",
                        static_cast<unsigned long long>(pso.handle), sd->code_size);
            }
            else
            {
                static constexpr const char *kAtmoMarkers[] = {
                    "ch_camera_volume",       "ch_transmittance_lut",   "ch_multi_scatt", "ch_sky_view",
                    "ch_atmosphereLight",     "ch_sky",                 "ph_globalCloudAtmospherics",
                    "ch_sunMoonExtinctionMap", "ch_volumetric_clouds_render", "ch_cloudLightMap",
                };
                for (const char *mk : kAtmoMarkers)
                {
                    const size_t mlen = std::strlen(mk);
                    if (sd->code_size >= mlen && std::search(beg, end, mk, mk + mlen) != end)
                    {
                        const std::lock_guard lock(g_pso_mutex);
                        g_atmo_psos[pso.handle] = true;
                        g_has_atmo_pso.store(true, std::memory_order_relaxed);
                        g_atmo_pso_gen.fetch_add(1, std::memory_order_release);
                        break;
                    }
                }
            }
        }
        else if (subobjects[i].type == reshade::api::pipeline_subobject_type::pixel_shader)
        {
            const auto *sd = static_cast<const reshade::api::shader_desc *>(subobjects[i].data);
            static constexpr char kGbufMarker[] = "ph_base_gbuffer";
            if (!sd->code || sd->code_size < sizeof(kGbufMarker) - 1)
                continue;
            const auto *beg = static_cast<const char *>(sd->code);
            const auto *end = beg + sd->code_size;
            if (std::search(beg, end, kGbufMarker, kGbufMarker + sizeof(kGbufMarker) - 1) != end)
            {
                const std::lock_guard lock(g_pso_mutex);
                g_gbuffer_psos[pso.handle] = true;
                if (g_fast_gbuffer_pso.load(std::memory_order_relaxed) == 0)
                    g_fast_gbuffer_pso.store(pso.handle, std::memory_order_relaxed);
                g_has_gbuffer_pso.store(true, std::memory_order_relaxed);
                g_gbuffer_pso_gen.fetch_add(1, std::memory_order_release);
                if (!g_wet_logged_first_pso)
                {
                    g_wet_logged_first_pso = true;
                    log_msg("discovered ph_base_gbuffer pixel PSO (0x%llx, %zu bytes)",
                            static_cast<unsigned long long>(pso.handle), sd->code_size);
                }
            }
            else
            {
                static constexpr const char *kAtmoPsMarkers[] = {
                    "ps_deferredRendering",
                    "ph_volumetric_clouds_merge",
                };
                for (const char *mk : kAtmoPsMarkers)
                {
                    const size_t mlen = std::strlen(mk);
                    if (sd->code_size >= mlen && std::search(beg, end, mk, mk + mlen) != end)
                    {
                        const std::lock_guard lock(g_pso_mutex);
                        g_atmo_ps_psos[pso.handle] = true;
                        g_has_atmo_ps_pso.store(true, std::memory_order_relaxed);
                        g_atmo_ps_pso_gen.fetch_add(1, std::memory_order_release);
                        break;
                    }
                }
            }
        }
    }
}

void on_destroy_pipeline(reshade::api::device *, reshade::api::pipeline pso)
{
    if (!g_has_cloud_pso.load(std::memory_order_relaxed) && !g_has_snow_pso.load(std::memory_order_relaxed) &&
        !g_has_gbuffer_pso.load(std::memory_order_relaxed))
        return;
    const std::lock_guard lock(g_pso_mutex);
    if (g_cloud_psos.erase(pso.handle) > 0)
    {
        if (g_fast_cloud_pso.load(std::memory_order_relaxed) == pso.handle)
            g_fast_cloud_pso.store(g_cloud_psos.empty() ? 0 : g_cloud_psos.begin()->first, std::memory_order_relaxed);
        if (g_cloud_psos.empty())
            g_has_cloud_pso.store(false, std::memory_order_relaxed);
    }
    if (g_snow_psos.erase(pso.handle) > 0)
    {
        if (g_fast_snow_pso.load(std::memory_order_relaxed) == pso.handle)
            g_fast_snow_pso.store(g_snow_psos.empty() ? 0 : g_snow_psos.begin()->first, std::memory_order_relaxed);
        if (g_snow_psos.empty())
            g_has_snow_pso.store(false, std::memory_order_relaxed);
    }
    if (g_gbuffer_psos.erase(pso.handle) > 0)
    {
        if (g_fast_gbuffer_pso.load(std::memory_order_relaxed) == pso.handle)
            g_fast_gbuffer_pso.store(g_gbuffer_psos.empty() ? 0 : g_gbuffer_psos.begin()->first,
                                     std::memory_order_relaxed);
        if (g_gbuffer_psos.empty())
            g_has_gbuffer_pso.store(false, std::memory_order_relaxed);
        g_gbuffer_pso_gen.fetch_add(1, std::memory_order_release);
    }
}

void on_init_device(reshade::api::device *dev)
{
    if (dev->get_api() != reshade::api::device_api::d3d12)
        return;
    const std::lock_guard lock(g_gpu_mutex);
    if (g_upload_buf.handle == 0)
    {
        reshade::api::resource_desc desc(kUploadTotalBytes, reshade::api::memory_heap::upload,
                                         reshade::api::resource_usage::copy_source);
        if (dev->create_resource(desc, nullptr, reshade::api::resource_usage::cpu_access, &g_upload_buf))
        {
            g_upload_dev = dev;
            log_msg("created 9 MB GPU weather-map upload buffer");
        }
        else
        {
            log_msg("WARNING: failed to create GPU upload buffer");
        }
    }
    if (dev == g_upload_dev && g_cb_readback.handle == 0)
    {
        reshade::api::resource_desc rdesc(kCbReadbackBytes, reshade::api::memory_heap::readback,
                                          reshade::api::resource_usage::copy_dest);
        if (!dev->create_resource(rdesc, nullptr, reshade::api::resource_usage::copy_dest, &g_cb_readback))
            log_msg("WARNING: failed to create CB readback buffer");
    }
}

void on_destroy_device(reshade::api::device *dev)
{
    if (dev != g_upload_dev)
        return;
    {
        const std::lock_guard lock(g_pso_mutex);
        g_cloud_psos.clear();
        g_fast_cloud_pso.store(0, std::memory_order_relaxed);
        g_has_cloud_pso.store(false, std::memory_order_relaxed);
        g_active_cloud_cmd.store(0, std::memory_order_relaxed);
        g_snow_psos.clear();
        g_fast_snow_pso.store(0, std::memory_order_relaxed);
        g_has_snow_pso.store(false, std::memory_order_relaxed);
        g_active_snow_cmd.store(0, std::memory_order_relaxed);
        g_gbuffer_psos.clear();
        g_fast_gbuffer_pso.store(0, std::memory_order_relaxed);
        g_has_gbuffer_pso.store(false, std::memory_order_relaxed);
        g_gbuffer_pso_gen.fetch_add(1, std::memory_order_release);
        g_atmo_psos.clear();
        g_has_atmo_pso.store(false, std::memory_order_relaxed);
        g_atmo_pso_gen.fetch_add(1, std::memory_order_release);
        g_atmo_ps_psos.clear();
        g_has_atmo_ps_pso.store(false, std::memory_order_relaxed);
        g_atmo_ps_pso_gen.fetch_add(1, std::memory_order_release);
    }
    {
        const std::lock_guard lock(g_cb_mutex);
        g_cb_heap_slots.clear();
        g_cb_buf_info.clear();
        g_has_cb_buf_info.store(false, std::memory_order_relaxed);
        g_cb_buf_gen.fetch_add(1, std::memory_order_release);
        g_cmd_cb_table.clear();
        for (auto &a : g_cb_heaps)
            a.store(0, std::memory_order_relaxed);
        g_cb_heap_count.store(0, std::memory_order_release);
        g_cb_table_param = UINT32_MAX;
        g_cb0_slot = UINT32_MAX;
        g_cb1_slot = UINT32_MAX;
        g_cb2_slot = UINT32_MAX;
        g_cb0_expected_size.store(0, std::memory_order_relaxed);
        g_cb1_expected_size.store(0, std::memory_order_relaxed);
        g_cb2_expected_size.store(0, std::memory_order_relaxed);
        g_last_cb0 = {};
        g_metar_rain_logged.store(false, std::memory_order_relaxed);
        g_snow_cb1_expected_size.store(0, std::memory_order_relaxed);
        g_snow_cb2_expected_size.store(0, std::memory_order_relaxed);
        g_wet_cb1_expected_size.store(0, std::memory_order_relaxed);
        g_wet_param_mask.store(0, std::memory_order_relaxed);
        g_wet_is_upload.store(false, std::memory_order_relaxed);
        g_has_pending_wet_cbs.store(false, std::memory_order_relaxed);
        g_snow_cb_param = UINT32_MAX;
        g_snow_cb1_slot = UINT32_MAX;
        g_snow_cb2_slot = UINT32_MAX;
        g_snow_last_cb1 = {};
        g_snow_last_cb2 = {};
        g_snow_cb1_needs_barrier = false;
        g_snow_cb2_needs_barrier = false;
        g_wet_cb_slot = 1u;
        g_wet_logged_patch.store(false, std::memory_order_relaxed);
        g_wet_logged_nonzero.store(false, std::memory_order_relaxed);
        g_wet_logged_first_pso = false;
        {
            const std::lock_guard wlock(g_wet_exec_mutex);
            g_wet_exec_dev = nullptr;
            g_cmd_wet_uploads.clear();
            g_pending_wet_cbs.clear();
            g_pending_fog_cbs.clear();
            g_pending_light_cbs.clear();
            g_has_pending_wet_cbs.store(false, std::memory_order_release);
            g_has_pending_fog_cbs.store(false, std::memory_order_release);
            g_has_pending_light_cbs.store(false, std::memory_order_release);
            g_fog_logged_patch.store(false, std::memory_order_relaxed);
            g_light_logged_patch.store(false, std::memory_order_relaxed);
        }
        g_last_cb1 = {};
        g_last_cb2 = {};
        g_cb1_needs_barrier = false;
        g_cb2_needs_barrier = false;
        g_cb_copy_pending = false;
    }
    {
        const std::lock_guard lock(g_transform_mutex);
        g_cb_snap = {};
    }
    {
        const std::lock_guard lock(g_snow_transform_mutex);
        g_snow_cb_snap = {};
    }
    const std::lock_guard lock(g_gpu_mutex);
    if (dev == g_upload_dev)
    {
        if (g_upload_buf.handle != 0)
            dev->destroy_resource(g_upload_buf);
        if (g_snow_upload_buf.handle != 0)
            dev->destroy_resource(g_snow_upload_buf);
        if (g_wet_upload_buf.handle != 0)
            dev->destroy_resource(g_wet_upload_buf);
        if (g_cb_readback.handle != 0)
            dev->destroy_resource(g_cb_readback);
        for (auto &b : g_targets.backup_cloud)
            if (b.handle != 0)
                dev->destroy_resource(b);
        for (auto &b : g_targets.backup_rain)
            if (b.handle != 0)
                dev->destroy_resource(b);
        for (auto &b : g_targets.backup_snow)
            if (b.handle != 0)
                dev->destroy_resource(b);
        g_upload_buf = {0};
        g_snow_upload_buf = {0};
        g_wet_upload_buf = {0};
        g_snow_upload_buf_bytes = 0;
        g_cb_readback = {0};
        g_upload_dev = nullptr;
    }
    g_capture_done.store(false, std::memory_order_relaxed);
    g_snow_capture_done.store(false, std::memory_order_relaxed);
    g_wet_capture_done.store(false, std::memory_order_relaxed);
    update_tracking_cb();
    g_targets = {};
    g_uploaded_seq = 0;
    g_uploaded_lat = NAN;
    g_uploaded_lon = NAN;
    g_uploaded_cb = {};
    g_uploaded_has_rain = false;
    g_backup_initialized = false;
    g_injected_active = false;
    g_gpu_upload_pending = false;
    g_last_cb_read_ms = 0;
    g_last_read_cb1 = {};
    g_last_read_cb2 = {};
    g_last_read_cb = {};
    g_snow_uploaded_seq = 0;
    g_snow_uploaded_lat = NAN;
    g_snow_uploaded_lon = NAN;
    g_snow_uploaded_cb = {};
    g_snow_backup_initialized = false;
    g_snow_injected_active = false;
    g_snow_gpu_upload_pending = false;
    g_snow_last_cb_read_ms = 0;
    g_snow_last_read_cb1 = {};
    g_snow_last_read_cb2 = {};
    g_snow_last_read_cb = {};
    g_snow_logged_cb = false;
    g_snow_logged_target = false;
    g_redirect_backups.store(false, std::memory_order_relaxed);
    g_redirect_snow_backups.store(false, std::memory_order_relaxed);
    g_logged_cb_transform = false;
    g_logged_cb_mode = false;
    g_logged_target = false;
    g_logged_wait_provider = false;
    g_cb_lat.store(NAN, std::memory_order_relaxed);
    g_cb_lon.store(NAN, std::memory_order_relaxed);
    {
        const std::lock_guard st_lock(g_staging_mutex);
        g_staging_cb = {};
        g_staging_cb_seq = 0;
        g_staging_lat = NAN;
        g_staging_lon = NAN;
        g_staging_ready_seq.store(0, std::memory_order_relaxed);
    }
    {
        const std::lock_guard sst_lock(g_snow_staging_mutex);
        g_snow_staging_cb = {};
        g_snow_staging_cb_seq = 0;
        g_snow_staging_lat = NAN;
        g_snow_staging_lon = NAN;
        g_snow_staging_ready_seq.store(0, std::memory_order_relaxed);
    }
    g_view_to_res.clear();
    g_res_descs.clear();
    g_heap_slots.clear();
    tl_cmd_states.clear();
    g_active_grid_n.store(0, std::memory_order_relaxed);
    g_hook_active.store(false, std::memory_order_relaxed);
    log_msg("primary D3D12 device destroyed, ClearStream state reset");
}

void on_destroy_resource(reshade::api::device *dev, reshade::api::resource res)
{
    if (res.handle == 0)
        return;
    if (g_capture_done.load(std::memory_order_relaxed) &&
        (res.handle == g_targets.cloud_maps[0].handle || res.handle == g_targets.cloud_maps[1].handle ||
         res.handle == g_targets.rain_maps[0].handle || res.handle == g_targets.rain_maps[1].handle))
    {
        g_capture_done.store(false, std::memory_order_relaxed);
        g_hook_active.store(false, std::memory_order_relaxed);
        update_tracking_cb();
        const std::lock_guard lock(g_gpu_mutex);
        if (dev == g_upload_dev)
        {
            for (auto &b : g_targets.backup_cloud)
                if (b.handle != 0)
                    dev->destroy_resource(b);
            for (auto &b : g_targets.backup_rain)
                if (b.handle != 0)
                    dev->destroy_resource(b);
        }
        g_targets.cloud_maps = {{ {0}, {0} }};
        g_targets.rain_maps = {{ {0}, {0} }};
        g_targets.backup_cloud = {{ {0}, {0} }};
        g_targets.backup_rain = {{ {0}, {0} }};
        g_targets.cloud_fmt = reshade::api::format::unknown;
        g_targets.rain_fmt = reshade::api::format::unknown;
        g_uploaded_seq = 0;
        g_uploaded_lat = NAN;
        g_uploaded_lon = NAN;
        g_uploaded_cb = {};
        g_backup_initialized = false;
        g_injected_active = false;
        g_gpu_upload_pending = false;
        g_last_cb_read_ms = 0;
        g_last_read_cb1 = {};
        g_last_read_cb2 = {};
        g_last_read_cb = {};
        g_redirect_backups.store(false, std::memory_order_relaxed);
        g_logged_cb_transform = false;
        g_logged_target = false;
        g_logged_wait_provider = false;
        log_msg("intent [rearm]: weather-map resource destroyed, re-arming capture");
    }
    if (g_snow_capture_done.load(std::memory_order_relaxed) &&
        (res.handle == g_targets.snow_maps[0].handle || res.handle == g_targets.snow_maps[1].handle))
    {
        g_snow_capture_done.store(false, std::memory_order_relaxed);
        update_tracking_cb();
        const std::lock_guard lock(g_gpu_mutex);
        if (dev == g_upload_dev)
        {
            for (auto &b : g_targets.backup_snow)
                if (b.handle != 0)
                    dev->destroy_resource(b);
        }
        g_targets.snow_maps = {{ {0}, {0} }};
        g_targets.backup_snow = {{ {0}, {0} }};
        g_targets.snow_fmt = reshade::api::format::unknown;
        g_targets.snow_w = 0;
        g_targets.snow_h = 0;
        g_snow_uploaded_seq = 0;
        g_snow_uploaded_lat = NAN;
        g_snow_uploaded_lon = NAN;
        g_snow_uploaded_cb = {};
        g_snow_backup_initialized = false;
        g_snow_injected_active = false;
        g_snow_gpu_upload_pending = false;
        g_snow_last_cb_read_ms = 0;
        g_snow_last_read_cb1 = {};
        g_snow_last_read_cb2 = {};
        g_snow_last_read_cb = {};
        g_snow_logged_cb = false;
        g_snow_logged_target = false;
        g_redirect_snow_backups.store(false, std::memory_order_relaxed);
        log_msg("intent [rearm-snow]: snow-map resource destroyed, re-arming capture");
    }
    if (g_has_cb_buf_info.load(std::memory_order_acquire))
    {
        const std::lock_guard lock(g_cb_mutex);
        if (g_cb_buf_info.erase(res.handle) > 0)
        {
            for (auto &[h, tbl] : g_cb_heap_slots)
                tbl.erase_buffer(res.handle);
            if (g_last_cb1.buf == res.handle)
                g_last_cb1 = {};
            if (g_last_cb2.buf == res.handle)
                g_last_cb2 = {};
            if (g_snow_last_cb1.buf == res.handle)
                g_snow_last_cb1 = {};
            if (g_snow_last_cb2.buf == res.handle)
                g_snow_last_cb2 = {};
            g_cb_buf_gen.fetch_add(1, std::memory_order_release);
            {
                const std::lock_guard wlock(g_wet_exec_mutex);
                if (!g_pending_wet_cbs.empty())
                {
                    g_pending_wet_cbs.erase(
                        std::remove_if(g_pending_wet_cbs.begin(), g_pending_wet_cbs.end(),
                                       [&](const FrameWetCb &e) { return e.buf == res.handle; }),
                        g_pending_wet_cbs.end());
                    if (g_pending_wet_cbs.empty())
                        g_has_pending_wet_cbs.store(false, std::memory_order_release);
                }
                if (!g_pending_fog_cbs.empty())
                {
                    for (auto it = g_pending_fog_cbs.begin(); it != g_pending_fog_cbs.end();)
                    {
                        std::erase_if(it->second, [&](const FrameWetCb &e) { return e.buf == res.handle; });
                        it = it->second.empty() ? g_pending_fog_cbs.erase(it) : std::next(it);
                    }
                    if (g_pending_fog_cbs.empty())
                        g_has_pending_fog_cbs.store(false, std::memory_order_release);
                }
                if (!g_pending_light_cbs.empty())
                {
                    for (auto it = g_pending_light_cbs.begin(); it != g_pending_light_cbs.end();)
                    {
                        std::erase_if(it->second, [&](const FrameWetCb &e) { return e.buf == res.handle; });
                        it = it->second.empty() ? g_pending_light_cbs.erase(it) : std::next(it);
                    }
                    if (g_pending_light_cbs.empty())
                        g_has_pending_light_cbs.store(false, std::memory_order_release);
                }
            }
            if (g_cb_buf_info.empty())
                g_has_cb_buf_info.store(false, std::memory_order_relaxed);
            {
                const std::lock_guard wlock(g_wet_exec_mutex);
                for (auto &[cname, vec] : g_cmd_wet_uploads)
                {
                    (void)cname;
                    std::erase_if(vec, [&](const WetUploadTarget &t) { return t.buf == res.handle; });
                }
            }
        }
    }
}

reshade::api::resource find_backup_for_target(uint64_t handle)
{
    if (handle == 0)
        return {0};
    const bool redir_clouds = g_redirect_backups.load(std::memory_order_relaxed);
    const bool redir_snow = g_redirect_snow_backups.load(std::memory_order_relaxed);
    for (size_t i = 0; i < 2; ++i)
    {
        if (redir_clouds)
        {
            if (g_targets.cloud_maps[i].handle == handle)
                return g_targets.backup_cloud[i];
            if (g_targets.rain_maps[i].handle == handle)
                return g_targets.backup_rain[i];
        }
        if (redir_snow && g_targets.snow_maps[i].handle == handle)
            return g_targets.backup_snow[i];
    }
    return {0};
}

void log_backup_redirect(const char *op)
{
    const ULONGLONG now_ms = GetTickCount64();
    ULONGLONG prev = g_last_redirect_log_ms.load(std::memory_order_relaxed);
    if ((prev == 0 || now_ms - prev >= 10000ULL) &&
        g_last_redirect_log_ms.compare_exchange_weak(prev, now_ms, std::memory_order_relaxed))
    {
        log_msg("intent [backup-redirect]: intercepted MSFS %s -> GPU backup (keeping ClearStream active)", op);
    }
}

bool on_copy_buffer_to_texture(reshade::api::command_list *cmd, reshade::api::resource source, uint64_t source_offset,
                               uint32_t row_length, uint32_t slice_height, reshade::api::resource dest,
                               uint32_t dest_subresource, const reshade::api::subresource_box *dest_box)
{
    if (tl_in_own_copy || (!g_redirect_backups.load(std::memory_order_relaxed) &&
                           !g_redirect_snow_backups.load(std::memory_order_relaxed)))
        return false;
    const reshade::api::resource backup = find_backup_for_target(dest.handle);
    if (backup.handle == 0)
        return false;
    log_backup_redirect("buffer->texture update");
    tl_in_own_copy = true;
    cmd->copy_buffer_to_texture(source, source_offset, row_length, slice_height, backup, dest_subresource, dest_box);
    tl_in_own_copy = false;
    return true;
}

bool on_copy_texture_region(reshade::api::command_list *cmd, reshade::api::resource source, uint32_t source_subresource,
                            const reshade::api::subresource_box *source_box, reshade::api::resource dest,
                            uint32_t dest_subresource, const reshade::api::subresource_box *dest_box,
                            reshade::api::filter_mode filter)
{
    if (tl_in_own_copy || (!g_redirect_backups.load(std::memory_order_relaxed) &&
                           !g_redirect_snow_backups.load(std::memory_order_relaxed)))
        return false;
    const reshade::api::resource backup_dst = find_backup_for_target(dest.handle);
    if (backup_dst.handle == 0)
        return false;
    log_backup_redirect("texture->texture copy");
    const reshade::api::resource backup_src = find_backup_for_target(source.handle);
    const reshade::api::resource actual_src = (backup_src.handle != 0) ? backup_src : source;
    tl_in_own_copy = true;
    if (backup_src.handle != 0)
        cmd->barrier(backup_src, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::copy_source);
    cmd->copy_texture_region(actual_src, source_subresource, source_box, backup_dst, dest_subresource, dest_box, filter);
    if (backup_src.handle != 0)
        cmd->barrier(backup_src, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::copy_dest);
    tl_in_own_copy = false;
    return true;
}

bool on_copy_resource(reshade::api::command_list *cmd, reshade::api::resource source, reshade::api::resource dest)
{
    if (tl_in_own_copy || (!g_redirect_backups.load(std::memory_order_relaxed) &&
                           !g_redirect_snow_backups.load(std::memory_order_relaxed)))
        return false;
    const reshade::api::resource backup_dst = find_backup_for_target(dest.handle);
    if (backup_dst.handle == 0)
        return false;
    log_backup_redirect("resource copy");
    const reshade::api::resource backup_src = find_backup_for_target(source.handle);
    const reshade::api::resource actual_src = (backup_src.handle != 0) ? backup_src : source;
    tl_in_own_copy = true;
    if (backup_src.handle != 0)
        cmd->barrier(backup_src, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::copy_source);
    cmd->copy_resource(actual_src, backup_dst);
    if (backup_src.handle != 0)
        cmd->barrier(backup_src, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::copy_dest);
    tl_in_own_copy = false;
    return true;
}

bool is_weather_candidate_desc(const reshade::api::resource_desc &desc)
{
    if (desc.type == reshade::api::resource_type::texture_3d)
        return !g_capture_done.load(std::memory_order_relaxed) &&
               desc.texture.width == 256 && desc.texture.height == 256 && desc.texture.depth_or_layers == 32;
    if (desc.type == reshade::api::resource_type::texture_2d)
    {
        if (!g_capture_done.load(std::memory_order_relaxed) &&
            desc.texture.width == 256 && desc.texture.height == 256)
            return true;
        return desc.texture.depth_or_layers == 1 && desc.texture.levels == 1 &&
               desc.texture.width >= 128 && desc.texture.width <= 1024 &&
               desc.texture.width == desc.texture.height && is_supported_snow_fmt(desc.texture.format);
    }
    return false;
}

void on_init_resource_view(reshade::api::device *dev, reshade::api::resource res, reshade::api::resource_usage,
                           const reshade::api::resource_view_desc &, reshade::api::resource_view view)
{
    if (!pre_capture_pending() || res.handle == 0 || view.handle == 0)
        return;
    const auto desc = dev->get_resource_desc(res);
    if (!is_weather_candidate_desc(desc))
        return;
    const std::lock_guard lock(g_gpu_mutex);
    g_view_to_res[view.handle] = res.handle;
    g_res_descs[res.handle] = desc;
}

void on_destroy_resource_view(reshade::api::device *, reshade::api::resource_view view)
{
    if (!pre_capture_pending())
        return;
    const std::lock_guard lock(g_gpu_mutex);
    g_view_to_res.erase(view.handle);
}

void write_descriptor_entry(reshade::api::descriptor_type type, const void *raw_desc, uint32_t idx, DescriptorEntry &out)
{
    out.type = type;
    if (is_cb_descriptor(type))
    {
        const auto &br = static_cast<const reshade::api::buffer_range *>(raw_desc)[idx];
        out.view_or_buf = br.buffer.handle;
        out.buf_offset = br.offset;
        out.buf_size = br.size;
    }
    else if (type == reshade::api::descriptor_type::shader_resource_view ||
             type == reshade::api::descriptor_type::unordered_access_view)
    {
        out.view_or_buf = static_cast<const reshade::api::resource_view *>(raw_desc)[idx].handle;
    }
    else if (type == reshade::api::descriptor_type::sampler_with_resource_view)
    {
        out.view_or_buf = static_cast<const reshade::api::sampler_with_resource_view *>(raw_desc)[idx].view.handle;
    }
    else
    {
        out.view_or_buf = 0;
    }
}

void patch_upload_cbs_batch(reshade::api::device *dev, const std::vector<FrameWetCb> &cbs, float target_wet,
                            uint64_t param_mask)
{
    if (!dev || cbs.empty() || !(target_wet > 0.0f))
        return;
    constexpr uint64_t kWetByteOffset = 26ULL * 16ULL + 12ULL;  // cb1[26].w
    const size_t n = cbs.size();
    for (size_t i = 0; i < n; ++i)
    {
        const uint64_t buf = cbs[i].buf;
        if (buf == 0)
            continue;
        bool seen_buf = false;
        for (size_t prev = 0; prev < i; ++prev)
        {
            if (cbs[prev].buf == buf)
            {
                seen_buf = true;
                break;
            }
        }
        if (seen_buf)
            continue;

        uint64_t min_off = cbs[i].offset;
        uint64_t max_off = cbs[i].offset;
        for (size_t j = i + 1; j < n; ++j)
        {
            if (cbs[j].buf == buf)
            {
                if (cbs[j].offset < min_off)
                    min_off = cbs[j].offset;
                if (cbs[j].offset > max_off)
                    max_off = cbs[j].offset;
            }
        }

        const uint64_t map_off = min_off + kWetByteOffset;
        const uint64_t map_sz = (max_off - min_off) + 4ULL;
        void *p_raw = nullptr;
        if (!dev->map_buffer_region({ buf }, map_off, map_sz, reshade::api::map_access::read_write, &p_raw) || !p_raw)
            continue;
        uint8_t *base = static_cast<uint8_t *>(p_raw);
        for (size_t j = i; j < n; ++j)
        {
            if (cbs[j].buf != buf)
                continue;
            bool dup_off = false;
            for (size_t prev = i; prev < j; ++prev)
            {
                if (cbs[prev].buf == buf && cbs[prev].offset == cbs[j].offset)
                {
                    dup_off = true;
                    break;
                }
            }
            if (dup_off)
                continue;

            uint8_t *dst = base + (cbs[j].offset - min_off);
            float stock_wet = 0.0f;
            std::memcpy(&stock_wet, dst, 4);
            const bool sane_stock = std::isfinite(stock_wet) && stock_wet >= 0.0f && stock_wet <= 10.0f;
            const bool apply = sane_stock && (target_wet > stock_wet);
            if (apply)
                std::memcpy(dst, &target_wet, 4);

            if (sane_stock && !g_wet_logged_patch.exchange(true, std::memory_order_relaxed))
            {
                log_msg("ground wetness CB patch active (upload batch): stock cb1[26].w=%.3f -> %s=%.3f params=0x%llx",
                        stock_wet, apply ? "ClearStream" : "kept-stock", apply ? target_wet : stock_wet,
                        static_cast<unsigned long long>(param_mask));
            }
            if (apply && target_wet > 0.01f && !g_wet_logged_nonzero.exchange(true, std::memory_order_relaxed))
            {
                log_msg("ground wetness CB patch >0 active: stock cb1[26].w=%.3f -> ClearStream=%.3f params=0x%llx",
                        stock_wet, target_wet, static_cast<unsigned long long>(param_mask));
            }
        }
        dev->unmap_buffer_region({ buf });
    }
}

void patch_fog_cbs_batch(reshade::api::device *dev, const std::vector<FrameWetCb> &cbs, const cswx::FogOutput &fog)
{
    if (!dev || cbs.empty() || !fog.active || (!fog.patch_atmo && !fog.patch_mie))
        return;
    // CBufferSkyAtmosphereConstant_Z (208 bytes, 256-byte CBV):
    //   reg[0].xyz (off +0):  ozone_absorption_rgb (km^-1)
    //   reg[1].xyz (off +16): rayleigh_scattering_rgb (km^-1)
    //   reg[1].w   (off +28): mie_phase_g
    //   reg[2].xyz (off +32): mie_scattering_rgb (km^-1)
    //   reg[2].w   (off +44): bottom_radius_km (~6360.0) [fingerprint]
    //   reg[3].xyz (off +48): mie_extinction_rgb (km^-1)
    //   reg[4].w   (off +76): mie_exp_scale (-1 / scale_height_km)
    //   reg[5].w   (off +92): rayleigh_exp_scale (~-0.125) [fingerprint]
    constexpr uint64_t kFogMapStart = 0ULL;
    constexpr uint64_t kFogMapEnd = 96ULL;
    const size_t n = cbs.size();
    for (size_t i = 0; i < n; ++i)
    {
        const uint64_t buf = cbs[i].buf;
        if (buf == 0)
            continue;
        bool seen_buf = false;
        for (size_t prev = 0; prev < i; ++prev)
        {
            if (cbs[prev].buf == buf)
            {
                seen_buf = true;
                break;
            }
        }
        if (seen_buf)
            continue;

        uint64_t min_off = cbs[i].offset;
        uint64_t max_off = cbs[i].offset;
        for (size_t j = i + 1; j < n; ++j)
        {
            if (cbs[j].buf == buf)
            {
                if (cbs[j].offset < min_off)
                    min_off = cbs[j].offset;
                if (cbs[j].offset > max_off)
                    max_off = cbs[j].offset;
            }
        }

        const uint64_t map_off = min_off + kFogMapStart;
        const uint64_t map_sz = (max_off - min_off) + (kFogMapEnd - kFogMapStart);
        void *p_raw = nullptr;
        if (!dev->map_buffer_region({ buf }, map_off, map_sz, reshade::api::map_access::read_write, &p_raw) || !p_raw)
            continue;
        uint8_t *base = static_cast<uint8_t *>(p_raw);
        for (size_t j = i; j < n; ++j)
        {
            if (cbs[j].buf != buf)
                continue;
            bool dup_off = false;
            for (size_t prev = i; prev < j; ++prev)
            {
                if (cbs[prev].buf == buf && cbs[prev].offset == cbs[j].offset)
                {
                    dup_off = true;
                    break;
                }
            }
            if (dup_off)
                continue;

            uint8_t *cb = base + (cbs[j].offset - min_off);
            float bottom_r = 0.0f;
            float ray_scale = 0.0f;
            std::memcpy(&bottom_r, cb + 44ULL, 4);
            std::memcpy(&ray_scale, cb + 92ULL, 4);
            if (!(bottom_r >= 6300.0f && bottom_r <= 6420.0f && ray_scale <= -0.05f && ray_scale >= -0.25f))
                continue;

            if (fog.patch_atmo)
            {
                std::memcpy(cb + 0ULL, fog.ozone_rgb, 12);
                std::memcpy(cb + 16ULL, fog.rayleigh_rgb, 12);
            }
            if (fog.patch_mie)
            {
                std::memcpy(cb + 28ULL, &fog.mie_phase_g, 4);
                std::memcpy(cb + 32ULL, fog.mie_scat_rgb, 12);
                std::memcpy(cb + 48ULL, fog.mie_ext_rgb, 12);
                std::memcpy(cb + 76ULL, &fog.mie_exp_scale, 4);
            }

            if (!g_fog_logged_patch.exchange(true, std::memory_order_relaxed))
            {
                log_msg("SkyAtmosphere CB patch active: atmo=%d(O3=%.0fDU) fog=%d(vis=%.2fkm mie_ext=%.3f/km "
                        "sh=%.2fkm g=%.2f)",
                        fog.patch_atmo ? 1 : 0, fog.ozone_du, fog.patch_mie ? 1 : 0, fog.vis_km, fog.mie_ext_rgb[1],
                        -1.0f / std::min(-0.01f, fog.mie_exp_scale), fog.mie_phase_g);
            }
        }
        dev->unmap_buffer_region({ buf });
    }
}

void patch_twilight_light_cbs_batch(reshade::api::device *dev, const std::vector<FrameWetCb> &cbs, float sun_mul,
                                    float moon_mul)
{
    const bool patch_sun = (sun_mul > 0.0f && sun_mul < 0.995f);
    const bool patch_moon = (moon_mul > 0.0f && std::abs(moon_mul - 1.0f) > 0.005f);
    if (!dev || cbs.empty() || (!patch_sun && !patch_moon))
        return;
    // CBufferLightConstant_Z (176 bytes, 256-byte CBV) in SkyAtmosphere passes:
    //   reg[0].xyz (off +0):  sun_dir (unit vector)  [fingerprint]
    //   reg[1].xyz (off +16): sun_illuminance_rgb    [neutral twilight brightness scale]
    //   reg[2].xyz (off +32): moon_dir (unit vector) [fingerprint]
    //   reg[3].xyz (off +48): moon_illuminance_rgb   [neutral night moonlight scale]
    constexpr uint64_t kLightMapEnd = 64ULL;
    const size_t n = cbs.size();
    for (size_t i = 0; i < n; ++i)
    {
        const uint64_t buf = cbs[i].buf;
        if (buf == 0)
            continue;
        bool seen_buf = false;
        for (size_t prev = 0; prev < i; ++prev)
        {
            if (cbs[prev].buf == buf)
            {
                seen_buf = true;
                break;
            }
        }
        if (seen_buf)
            continue;

        uint64_t min_off = cbs[i].offset;
        uint64_t max_off = cbs[i].offset;
        for (size_t j = i + 1; j < n; ++j)
        {
            if (cbs[j].buf == buf)
            {
                if (cbs[j].offset < min_off)
                    min_off = cbs[j].offset;
                if (cbs[j].offset > max_off)
                    max_off = cbs[j].offset;
            }
        }

        void *p_raw = nullptr;
        if (!dev->map_buffer_region({ buf }, min_off, (max_off - min_off) + kLightMapEnd,
                                    reshade::api::map_access::read_write, &p_raw) ||
            !p_raw)
            continue;
        uint8_t *base = static_cast<uint8_t *>(p_raw);
        for (size_t j = i; j < n; ++j)
        {
            if (cbs[j].buf != buf)
                continue;
            bool dup_off = false;
            for (size_t prev = i; prev < j; ++prev)
            {
                if (cbs[prev].buf == buf && cbs[prev].offset == cbs[j].offset)
                {
                    dup_off = true;
                    break;
                }
            }
            if (dup_off)
                continue;

            uint8_t *cb = base + (cbs[j].offset - min_off);
            float sdir[3] = {}, scol[3] = {}, mdir[3] = {}, mcol[3] = {};
            std::memcpy(sdir, cb + 0ULL, 12);
            std::memcpy(scol, cb + 16ULL, 12);
            std::memcpy(mdir, cb + 32ULL, 12);
            std::memcpy(mcol, cb + 48ULL, 12);
            const float slen2 = sdir[0] * sdir[0] + sdir[1] * sdir[1] + sdir[2] * sdir[2];
            const float mlen2 = mdir[0] * mdir[0] + mdir[1] * mdir[1] + mdir[2] * mdir[2];
            if (!(slen2 >= 0.96f && slen2 <= 1.04f && mlen2 >= 0.96f && mlen2 <= 1.04f))
                continue;
            if (!(std::isfinite(scol[0]) && std::isfinite(scol[1]) && std::isfinite(scol[2]) &&
                  scol[0] >= 0.0f && scol[1] >= 0.0f && scol[2] >= 0.0f && scol[0] < 1e6f))
                continue;
            const bool valid_moon = std::isfinite(mcol[0]) && std::isfinite(mcol[1]) && std::isfinite(mcol[2]) &&
                                    mcol[0] >= 0.0f && mcol[1] >= 0.0f && mcol[2] >= 0.0f && mcol[0] < 1e6f;

            // Idempotent LightCB scaling: cache (buf, offset) -> (stock orig, last written) for both
            // sun and moon so multi-pass / multi-command-list execution NEVER compounds multipliers.
            struct LightCbCacheEntry
            {
                uint64_t buf = 0;
                uint64_t offset = 0;
                bool has_sun = false;
                bool has_moon = false;
                float orig_sun[3] = {};
                float written_sun[3] = {};
                float orig_moon[3] = {};
                float written_moon[3] = {};
            };
            static std::mutex s_light_cache_mutex;
            static std::array<LightCbCacheEntry, 256> s_light_cache{};
            static size_t s_light_cache_next = 0;

            float desired_sun[3] = {};
            float desired_moon[3] = {};
            bool need_write_sun = false;
            bool need_write_moon = false;
            {
                const std::lock_guard lck(s_light_cache_mutex);
                LightCbCacheEntry *slot = nullptr;
                for (auto &e : s_light_cache)
                {
                    if (e.buf == buf && e.offset == cbs[j].offset)
                    {
                        slot = &e;
                        break;
                    }
                }
                auto approx_eq = [](const float a[3], const float b[3]) {
                    for (int c = 0; c < 3; ++c)
                    {
                        const float tol = std::max(1e-5f, std::abs(b[c]) * 1e-3f);
                        if (std::abs(a[c] - b[c]) > tol)
                            return false;
                    }
                    return true;
                };
                if (!slot)
                {
                    slot = &s_light_cache[s_light_cache_next++ & 255u];
                    *slot = LightCbCacheEntry{};
                    slot->buf = buf;
                    slot->offset = cbs[j].offset;
                }
                if (patch_sun)
                {
                    if (slot->has_sun && approx_eq(scol, slot->written_sun))
                    {
                        for (int c = 0; c < 3; ++c)
                            desired_sun[c] = slot->orig_sun[c] * sun_mul;
                        if (!approx_eq(scol, desired_sun))
                        {
                            for (int c = 0; c < 3; ++c)
                                slot->written_sun[c] = desired_sun[c];
                            need_write_sun = true;
                        }
                    }
                    else
                    {
                        slot->has_sun = true;
                        for (int c = 0; c < 3; ++c)
                        {
                            slot->orig_sun[c] = scol[c];
                            desired_sun[c] = scol[c] * sun_mul;
                            slot->written_sun[c] = desired_sun[c];
                        }
                        need_write_sun = true;
                    }
                }
                if (patch_moon && valid_moon)
                {
                    if (slot->has_moon && approx_eq(mcol, slot->written_moon))
                    {
                        for (int c = 0; c < 3; ++c)
                            desired_moon[c] = slot->orig_moon[c] * moon_mul;
                        if (!approx_eq(mcol, desired_moon))
                        {
                            for (int c = 0; c < 3; ++c)
                                slot->written_moon[c] = desired_moon[c];
                            need_write_moon = true;
                        }
                    }
                    else
                    {
                        slot->has_moon = true;
                        for (int c = 0; c < 3; ++c)
                        {
                            slot->orig_moon[c] = mcol[c];
                            desired_moon[c] = mcol[c] * moon_mul;
                            slot->written_moon[c] = desired_moon[c];
                        }
                        need_write_moon = true;
                    }
                }
            }
            if (need_write_sun)
                std::memcpy(cb + 16ULL, desired_sun, 12);
            if (need_write_moon)
                std::memcpy(cb + 48ULL, desired_moon, 12);
            if ((need_write_sun || need_write_moon) && !g_light_logged_patch.exchange(true, std::memory_order_relaxed))
            {
                log_msg("sky light CB patch active (sun*=%.2f moon*=%.2f)", sun_mul, moon_mul);
            }
        }
        dev->unmap_buffer_region({ buf });
    }
}

bool on_update_descriptor_tables(reshade::api::device *dev, uint32_t count, const reshade::api::descriptor_table_update *updates)
{
    const bool captured = !pre_capture_pending();
    if (captured)
    {
        if (!g_tracking_cb.load(std::memory_order_relaxed))
            return false;

        const uint64_t s0 = g_cb0_expected_size.load(std::memory_order_relaxed);
        const uint64_t s1 = g_cb1_expected_size.load(std::memory_order_relaxed);
        const uint64_t s2 = g_cb2_expected_size.load(std::memory_order_relaxed);
        const uint64_t s3 = g_snow_cb1_expected_size.load(std::memory_order_relaxed);
        const uint64_t s4 = g_snow_cb2_expected_size.load(std::memory_order_relaxed);
        const uint64_t s5 = g_wet_cb1_expected_size.load(std::memory_order_relaxed);
        const uint32_t wet_bits = (s5 != 0 && g_wet_capture_done.load(std::memory_order_relaxed) &&
                                   g_wet_is_upload.load(std::memory_order_relaxed) &&
                                   g_wet_override_active.load(std::memory_order_relaxed))
                                      ? g_wet_target_bits.load(std::memory_order_acquire)
                                      : 0u;
        struct QueuedCbUpdate
        {
            uint64_t heap;
            uint32_t slot;
            CbBinding cb;
        };
        thread_local std::vector<QueuedCbUpdate> tl_updates;
        thread_local std::vector<FrameWetCb> tl_wet_cbs;
        tl_updates.clear();
        tl_wet_cbs.clear();

        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &u = updates[i];
            if (!is_cb_descriptor(u.type) || u.count == 0)
                continue;
            const auto *br = static_cast<const reshade::api::buffer_range *>(u.descriptors);
            bool any_match = false;
            for (uint32_t k = 0; k < u.count; ++k)
            {
                if (br[k].buffer.handle != 0 && matches_target_cb_size(br[k].size, s0, s1, s2, s3, s4, s5))
                {
                    any_match = true;
                    break;
                }
            }
            if (!any_match)
                continue;

            reshade::api::descriptor_heap heap = {0};
            uint32_t base_off = 0;
            dev->get_descriptor_heap_offset(u.table, u.binding, u.array_offset, &heap, &base_off);
            if (heap.handle == 0)
                continue;

            for (uint32_t k = 0; k < u.count; ++k)
            {
                if (br[k].buffer.handle != 0 &&
                    (matches_target_cb_size(br[k].size, s0, s1, s2, s3, s4, s5) ||
                     (k == 0 && s0 != 0 && br[k].size >= 256u && br[k].size <= 16384u)))
                {
                    note_cb_buffer_live(dev, br[k].buffer);
                    tl_updates.push_back({ heap.handle, base_off + k, { br[k].buffer.handle, br[k].offset, br[k].size } });
                    if (wet_bits != 0 && br[k].size == s5)
                        tl_wet_cbs.push_back({ br[k].buffer.handle, br[k].offset });
                }
                else if (is_known_cb_heap(heap.handle))
                {
                    tl_updates.push_back({ heap.handle, base_off + k, {} });
                }
            }
        }

        if (tl_updates.empty())
            return false;

        thread_local std::vector<FrameWetCb> tl_wet_valid;
        tl_wet_valid.clear();
        {
            const std::lock_guard lock(g_cb_mutex);
            uint64_t last_h = 0;
            CbHeapTable *last_tbl = nullptr;
            for (const auto &q : tl_updates)
            {
                if (q.heap != last_h)
                {
                    register_cb_heap_locked(q.heap);
                    last_h = q.heap;
                    last_tbl = &g_cb_heap_slots[q.heap];
                }
                if (q.cb.buf != 0)
                    last_tbl->set(q.slot, q.cb);
                else
                    last_tbl->clear(q.slot);
            }
            if (!tl_wet_cbs.empty())
            {
                constexpr uint64_t kWetByteOffset = 26ULL * 16ULL + 12ULL;
                for (const auto &w : tl_wet_cbs)
                {
                    const auto bit = g_cb_buf_info.find(w.buf);
                    if (bit != g_cb_buf_info.end() && bit->second.is_upload &&
                        w.offset + kWetByteOffset + 4ULL <= bit->second.bytes)
                    {
                        tl_wet_valid.push_back(w);
                    }
                }
            }
        }
        if (!tl_wet_valid.empty())
        {
            const std::lock_guard wlock(g_wet_exec_mutex);
            if (dev == g_wet_exec_dev)
            {
                if (g_pending_wet_cbs.size() > 4096u)
                    g_pending_wet_cbs.erase(g_pending_wet_cbs.begin(), g_pending_wet_cbs.begin() + 2048);
                g_pending_wet_cbs.insert(g_pending_wet_cbs.end(), tl_wet_valid.begin(), tl_wet_valid.end());
                g_has_pending_wet_cbs.store(true, std::memory_order_release);
            }
        }
        return false;
    }

    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &u = updates[i];
        const bool is_cb = is_cb_descriptor(u.type);

        reshade::api::descriptor_heap heap = {0};
        uint32_t base_off = 0;
        dev->get_descriptor_heap_offset(u.table, u.binding, u.array_offset, &heap, &base_off);

        if (is_cb)
        {
            const auto *br = static_cast<const reshade::api::buffer_range *>(u.descriptors);
            for (uint32_t k = 0; k < u.count; ++k)
            {
                if (br[k].buffer.handle != 0 &&
                    ((br[k].size >= 4608 && br[k].size <= 5120) || br[k].size == UINT64_MAX))
                    note_cb_buffer_live(dev, br[k].buffer);
            }
            const std::lock_guard lock(g_cb_mutex);
            register_cb_heap_locked(heap.handle);
            CbHeapTable &tbl = g_cb_heap_slots[heap.handle];
            for (uint32_t k = 0; k < u.count; ++k)
            {
                if (br[k].buffer.handle != 0)
                    tbl.set(base_off + k, { br[k].buffer.handle, br[k].offset, br[k].size });
                else
                    tbl.clear(base_off + k);
            }
        }
        else
        {
            const std::lock_guard lock(g_gpu_mutex);
            if (g_view_to_res.empty())
                continue;
            for (uint32_t k = 0; k < u.count; ++k)
            {
                DescriptorEntry e{};
                write_descriptor_entry(u.type, u.descriptors, k, e);
                if (e.view_or_buf != 0 && g_view_to_res.find(e.view_or_buf) != g_view_to_res.end())
                    g_heap_slots[heap.handle][base_off + k] = e;
            }
        }
    }
    return false;
}

bool on_copy_descriptor_tables(reshade::api::device *dev, uint32_t count, const reshade::api::descriptor_table_copy *copies)
{
    const bool captured = !pre_capture_pending();
    if (captured)
    {
        if (!g_tracking_cb.load(std::memory_order_relaxed) || g_cb_heap_count.load(std::memory_order_relaxed) == 0)
            return false;

        struct CopyCand
        {
            uint32_t ci;
            uint64_t src_h;
            uint32_t src_off;
            uint64_t dst_h;
            uint32_t dst_off;
        };
        thread_local std::vector<CopyCand> tl_cands;
        thread_local std::vector<CopyCand> tl_hits;
        tl_cands.clear();

        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &c = copies[i];
            if (c.count == 0)
                continue;
            reshade::api::descriptor_heap src_h = {0};
            uint32_t src_off = 0;
            dev->get_descriptor_heap_offset(c.source_table, c.source_binding, c.source_array_offset, &src_h, &src_off);
            if (is_known_cb_heap(src_h.handle))
                tl_cands.push_back({ i, src_h.handle, src_off, 0, 0 });
        }
        if (tl_cands.empty())
            return false;

        tl_hits.clear();
        {
            const std::lock_guard lock(g_cb_mutex);
            for (const auto &cand : tl_cands)
            {
                const auto sit = g_cb_heap_slots.find(cand.src_h);
                if (sit != g_cb_heap_slots.end() && sit->second.has_any_in_range(cand.src_off, copies[cand.ci].count))
                    tl_hits.push_back(cand);
            }
        }
        if (tl_hits.empty())
            return false;

        for (auto &h : tl_hits)
        {
            const auto &c = copies[h.ci];
            reshade::api::descriptor_heap dst_h = {0};
            uint32_t dst_off = 0;
            dev->get_descriptor_heap_offset(c.dest_table, c.dest_binding, c.dest_array_offset, &dst_h, &dst_off);
            h.dst_h = dst_h.handle;
            h.dst_off = dst_off;
        }

        struct PendingCb
        {
            uint32_t dslot;
            CbBinding b;
        };
        thread_local std::vector<PendingCb> tl_pending;

        const std::lock_guard lock(g_cb_mutex);
        for (const auto &h : tl_hits)
        {
            const uint32_t n = copies[h.ci].count;
            if (h.dst_h == 0 || (h.src_h == h.dst_h && h.src_off == h.dst_off))
                continue;
            const auto sit = g_cb_heap_slots.find(h.src_h);
            if (sit == g_cb_heap_slots.end())
                continue;
            const CbHeapTable &src_tbl = sit->second;

            auto copy_cb_slots = [&](auto &&emit) {
                const uint32_t start = h.src_off;
                const uint32_t end = h.src_off + n;
                uint32_t pos = start;
                while (pos < end)
                {
                    const uint32_t pi = pos >> 10;
                    if (pi >= src_tbl.pages.size())
                        break;
                    const CbHeapPage *pg = src_tbl.pages[pi].get();
                    const uint32_t page_end = std::min(end, (pi + 1u) << 10);
                    if (!pg)
                    {
                        pos = page_end;
                        continue;
                    }
                    const uint32_t w = (pos & 1023u) >> 6;
                    const uint32_t bit_lo = pos & 63u;
                    const uint32_t word_end = std::min(page_end, (pos & ~63u) + 64u);
                    const uint32_t nbits = word_end - pos;
                    const uint64_t mask = (nbits >= 64u) ? (~0ULL << bit_lo) : (((1ULL << nbits) - 1ULL) << bit_lo);
                    uint64_t active = pg->present[w] & mask;
                    while (active != 0)
                    {
                        const uint32_t b = static_cast<uint32_t>(std::countr_zero(active));
                        const uint32_t si = (w << 6) + b;
                        const uint32_t rel = ((pi << 10) + si) - start;
                        emit(h.dst_off + rel, pg->slots[si]);
                        active &= (active - 1ULL);
                    }
                    pos = word_end;
                }
            };

            bool copied_cb = false;
            if (h.src_h != h.dst_h)
            {
                CbHeapTable *dst_tbl = nullptr;
                copy_cb_slots([&](uint32_t dslot, const CbBinding &b) {
                    if (!dst_tbl)
                        dst_tbl = &g_cb_heap_slots[h.dst_h];
                    dst_tbl->set(dslot, b);
                    copied_cb = true;
                });
            }
            else
            {
                tl_pending.clear();
                copy_cb_slots([&](uint32_t dslot, const CbBinding &b) { tl_pending.push_back({ dslot, b }); });
                if (!tl_pending.empty())
                {
                    CbHeapTable &self_tbl = g_cb_heap_slots[h.dst_h];
                    for (const auto &p : tl_pending)
                        self_tbl.set(p.dslot, p.b);
                    copied_cb = true;
                }
            }
            if (copied_cb)
                register_cb_heap_locked(h.dst_h);
        }
        return false;
    }

    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &c = copies[i];
        if (c.count == 0)
            continue;
        reshade::api::descriptor_heap src_h = {0}, dst_h = {0};
        uint32_t src_off = 0, dst_off = 0;
        dev->get_descriptor_heap_offset(c.source_table, c.source_binding, c.source_array_offset, &src_h, &src_off);
        dev->get_descriptor_heap_offset(c.dest_table, c.dest_binding, c.dest_array_offset, &dst_h, &dst_off);

        if (is_known_cb_heap(src_h.handle) && !(src_h.handle == dst_h.handle && src_off == dst_off))
        {
            const std::lock_guard lock(g_cb_mutex);
            const auto sit = g_cb_heap_slots.find(src_h.handle);
            if (sit != g_cb_heap_slots.end())
            {
                const CbHeapTable &src_tbl = sit->second;
                CbHeapTable *dst_tbl = nullptr;
                bool copied_cb = false;
                for (uint32_t k = 0; k < c.count; ++k)
                {
                    CbBinding b{};
                    if (src_tbl.get(src_off + k, b))
                    {
                        if (!dst_tbl)
                            dst_tbl = &g_cb_heap_slots[dst_h.handle];
                        dst_tbl->set(dst_off + k, b);
                        copied_cb = true;
                    }
                }
                if (copied_cb)
                    register_cb_heap_locked(dst_h.handle);
            }
        }
        {
            const std::lock_guard lock(g_gpu_mutex);
            const auto sit = g_heap_slots.find(src_h.handle);
            if (sit == g_heap_slots.end() || sit->second.empty())
                continue;
            auto &dst_slots = g_heap_slots[dst_h.handle];
            for (uint32_t k = 0; k < c.count; ++k)
            {
                const auto eit = sit->second.find(src_off + k);
                if (eit != sit->second.end())
                    dst_slots[dst_off + k] = eit->second;
            }
        }
    }
    return false;
}

thread_local uint64_t tl_wet_pending_cmd = 0;

void capture_gbuffer_cb1(reshade::api::command_list *cmd, uint64_t cmd_native)
{
    if (g_wet_capture_done.load(std::memory_order_acquire))
        return;
    const auto cit = tl_gfx_tables.find(cmd_native);
    if (cit == tl_gfx_tables.end() || cit->second.empty())
        return;

    uint64_t param_mask = 0;
    uint32_t found_param = UINT32_MAX;
    uint32_t found_slot = 1u;
    CbBinding found_cb{};
    {
        const std::lock_guard cblock(g_cb_mutex);
        for (const auto &[param, slot] : cit->second)
        {
            if (slot.heap == 0 || !is_known_cb_heap(slot.heap))
                continue;
            const auto hit = g_cb_heap_slots.find(slot.heap);
            if (hit == g_cb_heap_slots.end())
                continue;
            CbBinding b1{};
            if (hit->second.get(slot.offset + 1u, b1) && b1.buf != 0 && b1.size >= 4608 && b1.size <= 5120)
            {
                if (param < 64u)
                    param_mask |= (1ULL << param);
                if (found_param == UINT32_MAX)
                {
                    found_param = param;
                    found_cb = b1;
                }
            }
        }
    }
    if (found_param == UINT32_MAX || found_cb.buf == 0)
        return;

    reshade::api::device *dev = cmd->get_device();
    const auto desc = dev->get_resource_desc({ found_cb.buf });
    if (desc.type != reshade::api::resource_type::buffer ||
        (desc.heap != reshade::api::memory_heap::upload && desc.heap != reshade::api::memory_heap::default_))
        return;
    const bool needs_barrier = (desc.heap == reshade::api::memory_heap::default_);
    note_cb_buffer_live(dev, { found_cb.buf });
    if (needs_barrier && g_wet_upload_buf.handle == 0)
    {
        reshade::api::resource_desc udesc(256, reshade::api::memory_heap::upload,
                                          reshade::api::resource_usage::copy_source);
        reshade::api::resource up = {0};
        if (dev->create_resource(udesc, nullptr, reshade::api::resource_usage::cpu_access, &up))
        {
            const std::lock_guard glock(g_gpu_mutex);
            if (g_wet_upload_buf.handle == 0)
                g_wet_upload_buf = up;
            else
                dev->destroy_resource(up);
        }
    }

    {
        const std::lock_guard cblock(g_cb_mutex);
        if (g_wet_capture_done.load(std::memory_order_relaxed))
            return;
        g_wet_cb_slot = found_slot;
        if (found_cb.size != 0 && found_cb.size != UINT64_MAX)
            g_wet_cb1_expected_size.store(found_cb.size, std::memory_order_relaxed);
        g_wet_param_mask.fetch_or(param_mask, std::memory_order_release);
        {
            const std::lock_guard wlock(g_wet_exec_mutex);
            g_wet_exec_dev = dev;
        }
        g_wet_is_upload.store(!needs_barrier, std::memory_order_release);
        g_wet_capture_done.store(true, std::memory_order_release);
    }
    update_tracking_cb();
    tl_gfx_tables.clear();
    tl_wet_pending_cmd = 0;
    log_msg("captured ph_base_gbuffer GlobalCB cleanly: param=%u mask=0x%llx slot=%u buf=0x%llx off=%llu size=%llu heap=%s",
            found_param, static_cast<unsigned long long>(param_mask), found_slot,
            static_cast<unsigned long long>(found_cb.buf), static_cast<unsigned long long>(found_cb.offset),
            static_cast<unsigned long long>(found_cb.size), needs_barrier ? "default" : "upload");
}

void write_wetness_to_upload_cb(reshade::api::device *dev, uint64_t buf_handle, uint64_t buf_offset, float target_wet,
                                uint64_t param_mask)
{
    constexpr uint64_t kWetByteOffset = 26ULL * 16ULL + 12ULL;  // cb1[26].w
    void *p_raw = nullptr;
    if (!dev->map_buffer_region({ buf_handle }, 0, UINT64_MAX, reshade::api::map_access::read_write, &p_raw) || !p_raw)
        return;

    uint8_t *dst = static_cast<uint8_t *>(p_raw) + buf_offset + kWetByteOffset;
    float stock_wet = 0.0f;
    std::memcpy(&stock_wet, dst, 4);

    const bool sane_stock = std::isfinite(stock_wet) && stock_wet >= 0.0f && stock_wet <= 10.0f;
    const bool apply = sane_stock && (target_wet > stock_wet);
    if (apply)
        std::memcpy(dst, &target_wet, 4);
    dev->unmap_buffer_region({ buf_handle });

    if (sane_stock && !g_wet_logged_patch.exchange(true, std::memory_order_relaxed))
    {
        log_msg("ground wetness CB patch active (upload): stock cb1[26].w=%.3f -> %s=%.3f params=0x%llx",
                stock_wet, apply ? "ClearStream" : "kept-stock", apply ? target_wet : stock_wet,
                static_cast<unsigned long long>(param_mask));
    }
    if (apply && target_wet > 0.01f && !g_wet_logged_nonzero.exchange(true, std::memory_order_relaxed))
    {
        log_msg("ground wetness CB patch >0 active: stock cb1[26].w=%.3f -> ClearStream=%.3f params=0x%llx",
                stock_wet, target_wet, static_cast<unsigned long long>(param_mask));
    }
}

void patch_wetness_table(reshade::api::command_list *cmd, reshade::api::descriptor_table tbl)
{
    const uint32_t target_bits = g_wet_target_bits.load(std::memory_order_acquire);
    if (target_bits == 0)
        return;

    reshade::api::device *dev = cmd->get_device();
    reshade::api::descriptor_heap heap = {0};
    uint32_t off = 0;
    dev->get_descriptor_heap_offset(tbl, 0, 0, &heap, &off);
    if (heap.handle == 0 || !is_known_cb_heap(heap.handle))
        return;

    const uint64_t cmd_native = cmd->get_native();
    constexpr uint64_t kWetByteOffset = 26ULL * 16ULL + 12ULL;  // cb1[26].w
    CbBinding cb{};
    TrackedCbBuf buf_info{};
    {
        const std::lock_guard lock(g_cb_mutex);
        const auto hit = g_cb_heap_slots.find(heap.handle);
        if (hit == g_cb_heap_slots.end() || !hit->second.get(off + g_wet_cb_slot, cb))
            return;
        if (cb.buf == 0 || cb.size < 4608 || cb.size > 5120)
            return;
        const auto bit = g_cb_buf_info.find(cb.buf);
        if (bit == g_cb_buf_info.end())
            return;
        buf_info = bit->second;
    }
    if (cb.offset + kWetByteOffset + 4ULL > buf_info.bytes)
        return;
    if (!buf_info.is_upload && !buf_info.is_default)
        return;

    if (buf_info.is_upload)
    {
        bool already_recorded = false;
        {
            const std::lock_guard wlock(g_wet_exec_mutex);
            auto &vec = g_cmd_wet_uploads[cmd_native];
            for (auto &t : vec)
            {
                if (t.buf == cb.buf && t.offset == cb.offset)
                {
                    if (t.bits == target_bits)
                        already_recorded = true;
                    else
                        t.bits = target_bits;
                    break;
                }
            }
            if (!already_recorded && vec.size() < 64u)
            {
                bool found = false;
                for (const auto &t : vec)
                {
                    if (t.buf == cb.buf && t.offset == cb.offset)
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                    vec.push_back({ cb.buf, cb.offset, target_bits });
            }
        }
        if (!already_recorded)
        {
            write_wetness_to_upload_cb(dev, cb.buf, cb.offset, std::bit_cast<float>(target_bits),
                                       g_wet_param_mask.load(std::memory_order_relaxed));
        }
    }
    else if (buf_info.is_default && g_wet_upload_buf.handle != 0)
    {
        const float target_wet = std::bit_cast<float>(target_bits);
        if (!(target_wet > 0.0f))
            return;
        const uint64_t mask = g_wet_param_mask.load(std::memory_order_relaxed);
        void *up_raw = nullptr;
        if (dev->map_buffer_region(g_wet_upload_buf, 0, 16, reshade::api::map_access::write_only, &up_raw) && up_raw)
        {
            std::memcpy(up_raw, &target_wet, 4);
            dev->unmap_buffer_region(g_wet_upload_buf);
            cmd->barrier({ cb.buf }, reshade::api::resource_usage::constant_buffer,
                         reshade::api::resource_usage::copy_dest);
            cmd->copy_buffer_region(g_wet_upload_buf, 0, { cb.buf }, cb.offset + kWetByteOffset, 4);
            cmd->barrier({ cb.buf }, reshade::api::resource_usage::copy_dest,
                         reshade::api::resource_usage::constant_buffer);
            if (!g_wet_logged_patch.exchange(true, std::memory_order_relaxed))
            {
                log_msg("ground wetness CB patch active (copy_buffer fallback): ClearStream cb1[26].w=%.3f params=0x%llx",
                        target_wet, static_cast<unsigned long long>(mask));
            }
        }
    }
}

void on_reset_command_list(reshade::api::command_list *cmd)
{
    const uint64_t native = cmd->get_native();
    if (tl_wet_gbuffer_cmd == native)
        tl_wet_gbuffer_cmd = 0;
    if (tl_atmo_cmd == native)
        tl_atmo_cmd = 0;
    if (tl_atmo_ps_cmd == native)
        tl_atmo_ps_cmd = 0;
    if (tl_wet_pending_cmd == native)
        tl_wet_pending_cmd = 0;
    if (!tl_gfx_tables.empty())
        tl_gfx_tables.erase(native);
    if (g_has_pending_fog_cbs.load(std::memory_order_relaxed) ||
        g_has_pending_light_cbs.load(std::memory_order_relaxed))
    {
        const std::lock_guard wlock(g_wet_exec_mutex);
        g_pending_fog_cbs.erase(native);
        if (g_pending_fog_cbs.empty())
            g_has_pending_fog_cbs.store(false, std::memory_order_release);
        g_pending_light_cbs.erase(native);
        if (g_pending_light_cbs.empty())
            g_has_pending_light_cbs.store(false, std::memory_order_release);
    }
    if (!tl_wet_pending_tbls.empty())
        tl_wet_pending_tbls.erase(native);
    if (!g_wet_is_upload.load(std::memory_order_relaxed))
    {
        const std::lock_guard wlock(g_wet_exec_mutex);
        if (!g_cmd_wet_uploads.empty())
            g_cmd_wet_uploads.erase(native);
    }
}

void on_execute_command_list(reshade::api::command_queue *queue, reshade::api::command_list *cmd)
{
    if (!queue || !cmd)
        return;

    const uint64_t cmd_native = cmd->get_native();

    // 1. Volumetric Fog, Mist & Haze (SkyAtmosphere CB per-command-list batch — prevents cross-queue races)
    if (g_fog_override_active.load(std::memory_order_acquire) &&
        g_has_pending_fog_cbs.load(std::memory_order_acquire))
    {
        reshade::api::device *dev = queue->get_device();
        if (dev)
        {
            thread_local std::vector<FrameWetCb> tl_fog_snap;
            tl_fog_snap.clear();
            {
                const std::lock_guard wlock(g_wet_exec_mutex);
                if (dev == g_upload_dev || dev == g_wet_exec_dev)
                {
                    const auto it = g_pending_fog_cbs.find(cmd_native);
                    if (it != g_pending_fog_cbs.end())
                    {
                        tl_fog_snap.swap(it->second);
                        g_pending_fog_cbs.erase(it);
                    }
                }
                if (g_pending_fog_cbs.empty())
                    g_has_pending_fog_cbs.store(false, std::memory_order_release);
            }
            if (!tl_fog_snap.empty())
            {
                cswx::FogOutput fo{};
                {
                    const std::lock_guard flock(g_fog_param_mutex);
                    fo = g_fog_target;
                }
                patch_fog_cbs_batch(dev, tl_fog_snap, fo);
            }
        }
    }

    // 1b. Neutral twilight sky brightness scaling (LightCB per-command-list, never double-multiplied)
    if (g_fog_override_active.load(std::memory_order_acquire) &&
        g_has_pending_light_cbs.load(std::memory_order_acquire))
    {
        reshade::api::device *dev = queue->get_device();
        if (dev)
        {
            thread_local std::vector<FrameWetCb> tl_l_snap;
            tl_l_snap.clear();
            {
                const std::lock_guard wlock(g_wet_exec_mutex);
                if (dev == g_upload_dev || dev == g_wet_exec_dev)
                {
                    const auto it = g_pending_light_cbs.find(cmd_native);
                    if (it != g_pending_light_cbs.end())
                    {
                        tl_l_snap.swap(it->second);
                        g_pending_light_cbs.erase(it);
                    }
                }
                if (g_pending_light_cbs.empty())
                    g_has_pending_light_cbs.store(false, std::memory_order_release);
            }
            if (!tl_l_snap.empty())
            {
                float sun_mul = 1.0f;
                float moon_mul = 1.0f;
                {
                    const std::lock_guard flock(g_fog_param_mutex);
                    if (g_fog_target.patch_atmo)
                    {
                        sun_mul = g_fog_target.twilight_sun_mul;
                        moon_mul = g_fog_target.moon_mul;
                    }
                }
                if (sun_mul < 0.995f || std::abs(moon_mul - 1.0f) > 0.005f)
                    patch_twilight_light_cbs_batch(dev, tl_l_snap, sun_mul, moon_mul);
            }
        }
    }

    // 2. Ground Wetness (GlobalCB drain-once batch)
    if (!g_wet_capture_done.load(std::memory_order_acquire) ||
        !g_wet_override_active.load(std::memory_order_acquire))
        return;

    const uint32_t target_bits = g_wet_target_bits.load(std::memory_order_acquire);
    if (target_bits == 0)
        return;

    reshade::api::device *dev = queue->get_device();
    if (!dev)
        return;

    const float target_wet = std::bit_cast<float>(target_bits);
    const uint64_t mask = g_wet_param_mask.load(std::memory_order_relaxed);
    if (g_wet_is_upload.load(std::memory_order_relaxed))
    {
        if (!g_has_pending_wet_cbs.load(std::memory_order_acquire))
            return;
        thread_local std::vector<FrameWetCb> tl_snap;
        tl_snap.clear();
        {
            const std::lock_guard wlock(g_wet_exec_mutex);
            if (dev != g_wet_exec_dev || g_pending_wet_cbs.empty())
            {
                g_has_pending_wet_cbs.store(false, std::memory_order_release);
                return;
            }
            tl_snap.swap(g_pending_wet_cbs);
            g_has_pending_wet_cbs.store(false, std::memory_order_release);
        }
        patch_upload_cbs_batch(dev, tl_snap, target_wet, mask);
        return;
    }

    std::vector<WetUploadTarget> targets;
    {
        const std::lock_guard wlock(g_wet_exec_mutex);
        if (dev != g_wet_exec_dev || g_cmd_wet_uploads.empty())
            return;
        const auto it = g_cmd_wet_uploads.find(cmd->get_native());
        if (it == g_cmd_wet_uploads.end() || it->second.empty())
            return;
        targets = std::move(it->second);
        g_cmd_wet_uploads.erase(it);
    }

    for (const auto &t : targets)
    {
        if (t.buf != 0)
            write_wetness_to_upload_cb(dev, t.buf, t.offset, target_wet, mask);
    }
}

void on_bind_pipeline(reshade::api::command_list *cmd, reshade::api::pipeline_stage stages, reshade::api::pipeline pso)
{
    if ((stages & reshade::api::pipeline_stage::pixel_shader) == reshade::api::pipeline_stage::pixel_shader)
    {
        if (g_has_atmo_ps_pso.load(std::memory_order_relaxed) &&
            g_fog_override_active.load(std::memory_order_relaxed))
        {
            const uint64_t native = cmd->get_native();
            if (is_atmo_ps_pso(pso.handle))
                tl_atmo_ps_cmd = native;
            else if (tl_atmo_ps_cmd == native)
                tl_atmo_ps_cmd = 0;
        }
        else if (tl_atmo_ps_cmd != 0)
        {
            tl_atmo_ps_cmd = 0;
        }
    }
    if ((stages & reshade::api::pipeline_stage::pixel_shader) == reshade::api::pipeline_stage::pixel_shader &&
        g_has_gbuffer_pso.load(std::memory_order_relaxed))
    {
        const bool wet_captured = g_wet_capture_done.load(std::memory_order_relaxed);
        const bool wet_on = wet_captured
                                ? (!g_wet_is_upload.load(std::memory_order_relaxed) &&
                                   g_wet_override_active.load(std::memory_order_relaxed) &&
                                   g_wet_target_bits.load(std::memory_order_relaxed) != 0)
                                : g_session_active.load(std::memory_order_relaxed);
        if (wet_on)
        {
            const uint64_t native = cmd->get_native();
            if (is_gbuffer_pso(pso.handle))
            {
                if (!wet_captured)
                {
                    tl_wet_pending_cmd = native;
                    capture_gbuffer_cb1(cmd, native);
                }
                else
                {
                    tl_wet_gbuffer_cmd = native;
                    if (!tl_wet_pending_tbls.empty())
                    {
                        const auto pit = tl_wet_pending_tbls.find(native);
                        if (pit != tl_wet_pending_tbls.end())
                        {
                            for (const auto &pt : pit->second)
                            {
                                if (pt.tbl.handle != 0)
                                    patch_wetness_table(cmd, pt.tbl);
                            }
                        }
                    }
                }
            }
            else
            {
                if (tl_wet_gbuffer_cmd == native)
                    tl_wet_gbuffer_cmd = 0;
                if (tl_wet_pending_cmd == native)
                    tl_wet_pending_cmd = 0;
            }
        }
    }

    if ((stages & reshade::api::pipeline_stage::compute_shader) != reshade::api::pipeline_stage::compute_shader ||
        (!g_has_cloud_pso.load(std::memory_order_relaxed) && !g_has_snow_pso.load(std::memory_order_relaxed) &&
         !g_has_atmo_pso.load(std::memory_order_relaxed)))
        return;
    if (!g_session_active.load(std::memory_order_relaxed))
    {
        tl_cloud_cmd = 0;
        tl_snow_cmd = 0;
        tl_atmo_cmd = 0;
        return;
    }
    const uint64_t native = cmd->get_native();
    if (is_cloud_pso(pso.handle))
    {
        tl_cloud_cmd = native;
        g_active_cloud_cmd.store(native, std::memory_order_relaxed);
        if (tl_snow_cmd == native)
            tl_snow_cmd = 0;
        if (tl_atmo_cmd == native)
            tl_atmo_cmd = 0;
    }
    else if (is_snow_pso(pso.handle))
    {
        tl_snow_cmd = native;
        g_active_snow_cmd.store(native, std::memory_order_relaxed);
        if (tl_cloud_cmd == native)
            tl_cloud_cmd = 0;
        if (tl_atmo_cmd == native)
            tl_atmo_cmd = 0;
    }
    else if (is_atmo_pso(pso.handle))
    {
        tl_atmo_cmd = native;
        if (tl_cloud_cmd == native)
            tl_cloud_cmd = 0;
        if (tl_snow_cmd == native)
            tl_snow_cmd = 0;
    }
    else
    {
        if (tl_cloud_cmd == native)
            tl_cloud_cmd = 0;
        if (g_active_cloud_cmd.load(std::memory_order_relaxed) == native)
            g_active_cloud_cmd.store(0, std::memory_order_relaxed);
        if (tl_snow_cmd == native)
            tl_snow_cmd = 0;
        if (g_active_snow_cmd.load(std::memory_order_relaxed) == native)
            g_active_snow_cmd.store(0, std::memory_order_relaxed);
        if (tl_atmo_cmd == native)
            tl_atmo_cmd = 0;
    }
}

void on_bind_descriptor_tables(reshade::api::command_list *cmd, reshade::api::shader_stage stages,
                               reshade::api::pipeline_layout layout, uint32_t first, uint32_t count,
                               const reshade::api::descriptor_table *tables, uint32_t, const uint32_t *)
{
    if ((stages & reshade::api::shader_stage::pixel) == reshade::api::shader_stage::pixel)
    {
        if (g_fog_override_active.load(std::memory_order_relaxed) &&
            g_has_atmo_ps_pso.load(std::memory_order_relaxed) &&
            2u >= first && 2u < first + count)
        {
            const uint32_t idx2 = 2u - first;
            if (tables[idx2].handle != 0)
            {
                reshade::api::descriptor_heap heap = {0};
                uint32_t off = 0;
                cmd->get_device()->get_descriptor_heap_offset(tables[idx2], 0, 0, &heap, &off);
                const uint64_t cmd_native = cmd->get_native();
                bool stored = false;
                for (auto &e : tl_cmd_ps_cb)
                {
                    if (e.cmd == cmd_native)
                    {
                        e.table = { heap.handle, off, 16 };
                        stored = true;
                        break;
                    }
                }
                if (!stored)
                    tl_cmd_ps_cb[tl_cmd_ps_cb_next++ & 3u] = { cmd_native, { heap.handle, off, 16 } };
            }
        }
        if (!g_wet_capture_done.load(std::memory_order_relaxed))
        {
            if (g_session_active.load(std::memory_order_relaxed) && g_has_gbuffer_pso.load(std::memory_order_relaxed))
            {
                reshade::api::device *dev = cmd->get_device();
                const uint64_t cmd_native = cmd->get_native();
                auto &tbl_map = tl_gfx_tables[cmd_native];
                for (uint32_t i = 0; i < count; ++i)
                {
                    reshade::api::descriptor_heap heap = {0};
                    uint32_t off = 0;
                    if (tables[i].handle != 0)
                        dev->get_descriptor_heap_offset(tables[i], 0, 0, &heap, &off);
                    tbl_map[first + i] = { heap.handle, off, 16 };
                }
                if (tl_wet_pending_cmd == cmd_native)
                    capture_gbuffer_cb1(cmd, cmd_native);
            }
        }
        else if (!g_wet_is_upload.load(std::memory_order_relaxed) &&
                 g_wet_override_active.load(std::memory_order_relaxed) &&
                 g_wet_target_bits.load(std::memory_order_relaxed) != 0)
        {
            const uint64_t pmask = g_wet_param_mask.load(std::memory_order_relaxed);
            if (pmask != 0)
            {
                const uint64_t cmd_native = cmd->get_native();
                const bool gbuf_active = (tl_wet_gbuffer_cmd == cmd_native);
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t param = first + i;
                    if (param >= 64u || tables[i].handle == 0 || (pmask & (1ULL << param)) == 0)
                        continue;
                    auto &vec = tl_wet_pending_tbls[cmd_native];
                    bool updated = false;
                    for (auto &pt : vec)
                    {
                        if (pt.param == param)
                        {
                            pt.tbl = tables[i];
                            updated = true;
                            break;
                        }
                    }
                    if (!updated && vec.size() < 16u)
                        vec.push_back({ param, tables[i] });
                    if (gbuf_active)
                        patch_wetness_table(cmd, tables[i]);
                }
            }
        }
    }

    if ((stages & reshade::api::shader_stage::compute) != reshade::api::shader_stage::compute)
        return;
    if (pre_capture_pending())
    {
        if (!g_session_active.load(std::memory_order_relaxed))
            return;
        reshade::api::device *dev = cmd->get_device();
        CmdState &cs = tl_cmd_states[cmd->get_native()];
        cs.compute_layout = layout;
        for (uint32_t i = 0; i < count; ++i)
        {
            reshade::api::descriptor_heap heap = {0};
            uint32_t off = 0;
            if (tables[i].handle != 0)
                dev->get_descriptor_heap_offset(tables[i], 0, 0, &heap, &off);
            cs.tables[first + i] = { heap.handle, off, 64 };
        }
        return;
    }

    if (!g_tracking_cb.load(std::memory_order_relaxed))
        return;

    const uint32_t cb_param = (g_cb_table_param != UINT32_MAX) ? g_cb_table_param : g_snow_cb_param;
    const uint32_t cb_param2 = g_snow_cb_param;
    uint32_t matched_idx = UINT32_MAX;
    if (cb_param >= first && cb_param < first + count)
        matched_idx = cb_param - first;
    else if (cb_param2 != UINT32_MAX && cb_param2 != cb_param && cb_param2 >= first && cb_param2 < first + count)
        matched_idx = cb_param2 - first;

    if (matched_idx != UINT32_MAX)
    {
        reshade::api::descriptor_heap heap = {0};
        uint32_t off = 0;
        if (tables[matched_idx].handle != 0)
            cmd->get_device()->get_descriptor_heap_offset(tables[matched_idx], 0, 0, &heap, &off);
        const uint64_t cmd_native = cmd->get_native();
        for (auto &e : tl_cmd_cb)
        {
            if (e.cmd == cmd_native)
            {
                e.table = { heap.handle, off, 16 };
                return;
            }
        }
        tl_cmd_cb[tl_cmd_cb_next++ & 3u] = { cmd_native, { heap.handle, off, 16 } };
    }
}

inline float hash2d_01(int64_t ix, int64_t iy)
{
    uint32_t h = static_cast<uint32_t>(ix) * 374761393u + static_cast<uint32_t>(iy) * 668265263u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    h ^= (h >> 16u);
    return static_cast<float>(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

inline float value_noise_2d(double x, double y)
{
    const int64_t ix = static_cast<int64_t>(std::floor(x));
    const int64_t iy = static_cast<int64_t>(std::floor(y));
    const float fx = static_cast<float>(x - static_cast<double>(ix));
    const float fy = static_cast<float>(y - static_cast<double>(iy));
    const float ux = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
    const float uy = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
    const float a = hash2d_01(ix, iy);
    const float b = hash2d_01(ix + 1, iy);
    const float c = hash2d_01(ix, iy + 1);
    const float d = hash2d_01(ix + 1, iy + 1);
    const float v0 = a + ux * (b - a);
    const float v1 = c + ux * (d - c);
    return v0 + uy * (v1 - v0);
}

inline float c_to_sky_fraction(float c)
{
    if (c <= 0.0f)
        return 0.0f;
    if (c <= 0.21f)
        return 0.10f + 0.10f * (c / 0.21f);
    if (c <= 0.38f)
        return 0.20f + 0.25f * ((c - 0.21f) / 0.17f);
    if (c <= 0.58f)
        return 0.45f + 0.30f * ((c - 0.38f) / 0.20f);
    return std::min(1.0f, 0.75f + 0.25f * ((c - 0.58f) / 0.42f));
}

struct SampleGridCtx
{
    int gn = 0;
    float clon = 0.0f;
    float clat = 0.0f;
    float half_g = 0.0f;
    float inv_step = 0.0f;
    float n_lon = 0.0f;
    const float *cells = nullptr;
    float eff_blend = 0.0f;
    float wm = 0.0f;
    float st = 0.0f;
    float vb_amt = 0.0f;
    float w1 = 0.0f, w2 = 0.0f, w3 = 0.0f;
    float w_inv_sum = 1.0f;
    float meso_inv_scale = 1.0f;

    bool init(const uint8_t *table, const cswx::WeatherSettings &s)
    {
        uint32_t hdr[4];
        float p0[4], p1[4];
        std::memcpy(hdr, table + 0, 16);
        std::memcpy(p0, table + 16, 16);
        std::memcpy(p1, table + 32, 16);
        gn = static_cast<int>(hdr[1]);
        if (hdr[0] != cswx::kGridMagic || gn < 2 || gn > cswx::kMaxGridN)
            return false;
        clon = p0[0];
        clat = p0[1];
        half_g = p0[2];
        inv_step = p0[3];
        n_lon = p1[2];
        cells = reinterpret_cast<const float *>(table + 64);

        eff_blend = s.cell_blend * (1.0f - s.grid_smooth);
        wm = eff_blend * 0.32f;
        st = std::clamp(s.cloud_structure, 0.0f, 1.0f);
        vb_amt = std::clamp(s.vert_bleed, 0.0f, 1.0f);
        const float sc = std::clamp(s.scatter, 0.0f, 1.0f);
        w1 = 0.65f * (1.0f - sc) + 0.15f * sc;
        w2 = 0.25f * (1.0f - sc) + 0.35f * sc;
        w3 = 0.10f * (1.0f - sc) + 0.50f * sc;
        const float w_sum = w1 + w2 + w3;
        w_inv_sum = 1.0f / w_sum;
        const float w_std = std::sqrt(w1 * w1 + w2 * w2 + w3 * w3) * w_inv_sum;
        meso_inv_scale = 1.0f / (0.68f * w_std);
        return true;
    }
};

// Sample pre-parsed N x N x 32 float weather grid at (lat_deg, lon_deg) and synthesize world-locked mesoscale
// cloud cluster structure so MSFS renders coherent decks, bands, and gaps rather than uniform popcorn.
inline void sample_grid_fast(const SampleGridCtx &ctx, double lat_deg, double lon_deg, double cos_lat_col,
                             float *out_31_c, float &out_rain_mmh)
{
    const int gn = ctx.gn;
    const float wgx0 = static_cast<float>(lon_deg) * ctx.inv_step;
    const float wgy = static_cast<float>(lat_deg) * ctx.inv_step;
    float dx = wgx0 - ctx.clon;
    if (dx > 0.5f * ctx.n_lon)
        dx -= ctx.n_lon;
    if (dx < -0.5f * ctx.n_lon)
        dx += ctx.n_lon;
    const float dy = wgy - ctx.clat;
    const float gx0 = ctx.half_g + dx;
    const float gy0 = ctx.half_g + dy;
    const float wgx = ctx.clon + dx;

    const float gxw = (ctx.wm > 0.0f) ? (gx0 + ctx.wm * std::sin(wgy * 2.7f + wgx)) : gx0;
    const float gyw = (ctx.wm > 0.0f) ? (gy0 + ctx.wm * std::cos(wgx * 2.9f + wgy)) : gy0;
    const float gx = std::clamp(gxw, 0.0f, static_cast<float>(gn - 1));
    const float gy = std::clamp(gyw, 0.0f, static_cast<float>(gn - 1));

    const int ix0 = std::min(static_cast<int>(gx), gn - 1);
    const int iy0 = std::min(static_cast<int>(gy), gn - 1);
    const int ix1 = std::min(ix0 + 1, gn - 1);
    const int iy1 = std::min(iy0 + 1, gn - 1);
    const float fxl = gx - static_cast<float>(ix0);
    const float fyl = gy - static_cast<float>(iy0);
    const float fx = fxl + ctx.eff_blend * (fxl * fxl * (3.0f - 2.0f * fxl) - fxl);
    const float fy = fyl + ctx.eff_blend * (fyl * fyl * (3.0f - 2.0f * fyl) - fyl);
    const float fx1 = 1.0f - fx;
    const float fy1 = 1.0f - fy;
    const float w00 = fx1 * fy1;
    const float w10 = fx * fy1;
    const float w01 = fx1 * fy;
    const float w11 = fx * fy;

    const float *c00 = ctx.cells + (iy0 * gn + ix0) * cswx::kGridCellFloats;
    const float *c10 = ctx.cells + (iy0 * gn + ix1) * cswx::kGridCellFloats;
    const float *c01 = ctx.cells + (iy1 * gn + ix0) * cswx::kGridCellFloats;
    const float *c11 = ctx.cells + (iy1 * gn + ix1) * cswx::kGridCellFloats;

    const float st = ctx.st;
    float meso = 0.5f;
    if (st > 0.0f)
    {
        const double km_n = lat_deg * 111.12;
        const double km_e = lon_deg * 111.12 * cos_lat_col;
        const float n1 = value_noise_2d(km_e * (1.0 / 48.0), km_n * (1.0 / 48.0));
        const float n2 = value_noise_2d((0.8 * km_e - 0.6 * km_n) * (1.0 / 20.0) + 17.3,
                                        (0.6 * km_e + 0.8 * km_n) * (1.0 / 20.0) + 31.7);
        const float n3 = value_noise_2d((0.6 * km_e + 0.8 * km_n) * (1.0 / 9.0) + 53.1,
                                        (-0.8 * km_e + 0.6 * km_n) * (1.0 / 9.0) + 11.9);

        const float raw = (ctx.w1 * n1 + ctx.w2 * n2 + ctx.w3 * n3) * ctx.w_inv_sum;
        meso = std::clamp((raw - 0.5f) * ctx.meso_inv_scale + 0.5f, 0.0f, 1.0f);
    }

    const float rb0 = w00 * c00[31] + w10 * c10[31] + w01 * c01[31] + w11 * c11[31];
    const float rb = std::min(rb0 + 0.025f * rb0 * rb0, 150.0f);
    const float rain_struct = rb * (0.65f + 0.85f * meso);
    out_rain_mmh = rb + st * (rain_struct - rb);
    const float rain_boost = std::min(out_rain_mmh * 0.008f, 0.06f);
    const float struct_hi = 0.04f * (meso - 0.35f) + rain_boost;

    for (int k = 0; k < 31; ++k)
    {
        const float vb = w00 * c00[k] + w10 * c10[k] + w01 * c01[k] + w11 * c11[k];
        if (vb <= 0.015f)
        {
            out_31_c[k] = 0.0f;
            continue;
        }
        const float raw_c = std::min(vb + rain_boost, 0.99f);
        if (st <= 0.0f)
        {
            out_31_c[k] = raw_c;
            continue;
        }

        const float f_sky = c_to_sky_fraction(vb);
        float struct_c = 0.0f;
        if (f_sky >= 0.92f)
        {
            struct_c = std::clamp(vb + struct_hi, 0.90f, 1.0f);
        }
        else
        {
            const float thresh = 1.0f - f_sky;
            const float t = std::clamp((meso - thresh + 0.06f) * (1.0f / 0.22f), 0.0f, 1.0f);
            if (t > 0.0f)
            {
                const float ts = t * t * (3.0f - 2.0f * t);
                const float core_min = 0.45f + 0.30f * f_sky;
                const float core_max = std::clamp(0.86f + 0.11f * f_sky, 0.86f, 0.97f);
                struct_c = std::min(core_min + (core_max - core_min) * ts + rain_boost, 0.99f);
            }
        }
        out_31_c[k] = raw_c + st * (struct_c - raw_c);
    }
    if (ctx.vb_amt > 0.0f)
    {
        const float vb_amt = ctx.vb_amt;
        float orig[31];
        std::memcpy(orig, out_31_c, sizeof(orig));
        for (int k = 0; k < 31; ++k)
        {
            float nb = 0.0f;
            if (k > 0)
                nb = std::max(nb, orig[k - 1] * vb_amt);
            if (k < 30)
                nb = std::max(nb, orig[k + 1] * vb_amt);
            out_31_c[k] = std::max(orig[k], nb);
        }
    }
}

inline uint16_t float_to_f16(float f)
{
    if (!(f > 0.0f))
        return 0;
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    const uint32_t sign = (u >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x7FFFFFu;
    if (exp <= 0)
    {
        if (exp < -10)
            return static_cast<uint16_t>(sign);
        mant = (mant | 0x800000u) >> (1 - exp);
        return static_cast<uint16_t>(sign + ((mant + 0x1000u) >> 13));
    }
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | ((static_cast<uint32_t>(exp) << 10) + ((mant + 0x1000u) >> 13)));
}

inline void pack_texel(reshade::api::format fmt, float val_r, uint8_t *dst)
{
    if (fmt == reshade::api::format::r8_unorm)
    {
        dst[0] = static_cast<uint8_t>(std::clamp(val_r * 255.0f + 0.5f, 0.0f, 255.0f));
    }
    else if (fmt == reshade::api::format::r16_unorm)
    {
        const uint16_t u = static_cast<uint16_t>(std::clamp(val_r * 65535.0f + 0.5f, 0.0f, 65535.0f));
        std::memcpy(dst, &u, 2);
    }
    else if (fmt == reshade::api::format::r16_float)
    {
        const uint16_t h = float_to_f16(val_r);
        std::memcpy(dst, &h, 2);
    }
    else if (fmt == reshade::api::format::r8g8_unorm)
    {
        const uint8_t b = static_cast<uint8_t>(std::clamp(val_r * 255.0f + 0.5f, 0.0f, 255.0f));
        dst[0] = b;
        dst[1] = b;
    }
    else if (fmt == reshade::api::format::r16g16_unorm)
    {
        const uint16_t u = static_cast<uint16_t>(std::clamp(val_r * 65535.0f + 0.5f, 0.0f, 65535.0f));
        const uint16_t pair[2] = { u, u };
        std::memcpy(dst, pair, 4);
    }
    else if (fmt == reshade::api::format::r16g16_float)
    {
        const uint16_t h = float_to_f16(val_r);
        const uint16_t pair[2] = { h, h };
        std::memcpy(dst, pair, 4);
    }
    else if (fmt == reshade::api::format::r8g8b8a8_unorm || fmt == reshade::api::format::b8g8r8a8_unorm)
    {
        const uint8_t b = static_cast<uint8_t>(std::clamp(val_r * 255.0f + 0.5f, 0.0f, 255.0f));
        dst[0] = b;
        dst[1] = b;
        dst[2] = b;
        dst[3] = 255;
    }
    else if (fmt == reshade::api::format::r32_float)
    {
        std::memcpy(dst, &val_r, 4);
    }
    else if (fmt == reshade::api::format::r32g32b32a32_float)
    {
        float rgba[4] = { val_r, val_r, val_r, 1.0f };
        std::memcpy(dst, rgba, 16);
    }
}

size_t format_bpp(reshade::api::format fmt)
{
    if (fmt == reshade::api::format::r8_unorm)
        return 1;
    if (fmt == reshade::api::format::r16_unorm || fmt == reshade::api::format::r16_float ||
        fmt == reshade::api::format::r8g8_unorm)
        return 2;
    if (fmt == reshade::api::format::r8g8b8a8_unorm || fmt == reshade::api::format::b8g8r8a8_unorm ||
        fmt == reshade::api::format::r32_float || fmt == reshade::api::format::r16g16_unorm ||
        fmt == reshade::api::format::r16g16_float)
        return 4;
    if (fmt == reshade::api::format::r32g32b32a32_float)
        return 16;
    return 0;
}

bool decode_cb_center(const CbTransform &cb, double &out_lat, double &out_lon)
{
    if (!cb.valid)
        return false;
    const double Y = -static_cast<double>(cb.g117[1]);
    const double px0 = static_cast<double>(cb.g110[1]) * Y + cb.g110[3];
    const double py0 = static_cast<double>(cb.g111[1]) * Y + cb.g111[3];
    const double pz0 = static_cast<double>(cb.g112[1]) * Y + cb.g112[3];
    const double n0 = std::sqrt(px0 * px0 + py0 * py0 + pz0 * pz0);
    if (!std::isfinite(n0) || !(n0 > 0.1))
        return false;
    out_lat = std::asin(std::clamp(pz0 / n0, -1.0, 1.0)) * kRadToDeg;
    out_lon = std::atan2(py0, px0) * kRadToDeg;
    return std::isfinite(out_lat) && std::isfinite(out_lon);
}

void compute_uv_cam(const CbTransform &cb, double &out_u_frac, double &out_v_frac)
{
    const double Y = -static_cast<double>(cb.g117[1]);
    const double u_cam = static_cast<double>(cb.p0[1]) * Y + static_cast<double>(cb.p0[3]);
    const double v_cam = static_cast<double>(cb.p2[1]) * Y + static_cast<double>(cb.p2[3]);
    out_u_frac = u_cam - std::floor(u_cam);
    out_v_frac = v_cam - std::floor(v_cam);
}

double wrap_unit_delta(double a, double b)
{
    double d = a - b;
    if (d > 0.5)
        d -= 1.0;
    else if (d < -0.5)
        d += 1.0;
    return std::abs(d);
}

const char *detect_transform_divergence(const CbTransform &cur, const CbTransform &ref, double cur_lat, double cur_lon,
                                        double ref_lat, double ref_lon, double u_tol = 0.0012, double deg_tol = 0.010)
{
    if (!ref.valid || !std::isfinite(ref_lat) || !std::isfinite(ref_lon))
        return "init";
    if (!cur.valid || !std::isfinite(cur_lat) || !std::isfinite(cur_lon))
        return nullptr;
    if (std::abs(cur_lat - ref_lat) >= deg_tol || std::abs(cur_lon - ref_lon) >= deg_tol)
        return "geo-jump";
    if (std::abs(cur.p0[0] - ref.p0[0]) > 5e-8f || std::abs(cur.p0[2] - ref.p0[2]) > 5e-8f ||
        std::abs(cur.p2[0] - ref.p2[0]) > 5e-8f || std::abs(cur.p2[2] - ref.p2[2]) > 5e-8f)
        return "origin-rebase";
    for (int i = 0; i < 3; ++i)
    {
        if (std::abs(cur.g110[i] - ref.g110[i]) > 2e-4f || std::abs(cur.g111[i] - ref.g111[i]) > 2e-4f ||
            std::abs(cur.g112[i] - ref.g112[i]) > 2e-4f)
            return "axis-rotate";
    }
    double cu = 0.0, cv = 0.0, ru = 0.0, rv = 0.0;
    compute_uv_cam(cur, cu, cv);
    compute_uv_cam(ref, ru, rv);
    if (wrap_unit_delta(cu, ru) >= u_tol || wrap_unit_delta(cv, rv) >= u_tol)
        return "uv-shift";
    return nullptr;
}

bool generate_weather_staging(const cswx::WeatherSettings &s, const CbTransform &cb, reshade::api::format cloud_fmt,
                              reshade::api::format rain_fmt, double &out_lat, double &out_lon,
                              std::vector<uint8_t> &grid_table, std::vector<uint8_t> &clouds_out,
                              std::vector<uint8_t> &rain_out)
{
    const size_t c_bpp = format_bpp(cloud_fmt);
    const size_t r_bpp = format_bpp(rain_fmt);
    if (c_bpp == 0 || !decode_cb_center(cb, out_lat, out_lon))
        return false;

    bool grid_ready = false;
    if (s.provider == cswx::Provider::DwdIcon)
        grid_ready = dwd_icon::fill_grid_table(out_lat, out_lon, grid_table.data());
    else
        grid_ready = noaa_gfs::fill_grid_table(out_lat, out_lon, grid_table.data());
    if (!grid_ready)
        return false;

    uint32_t gn_hdr[4] = {};
    std::memcpy(gn_hdr, grid_table.data(), 16);
    g_active_grid_n.store(gn_hdr[1], std::memory_order_relaxed);

    SampleGridCtx ctx;
    if (!ctx.init(grid_table.data(), s))
        return false;

    if (ctx.gn >= 2)
    {
        const int mid = ctx.gn / 2;
        const float center_rain =
            ctx.cells[(static_cast<size_t>(mid) * ctx.gn + mid) * cswx::kGridCellFloats + cswx::kWeatherSlices];
        g_live_rain_bits.store(std::bit_cast<uint32_t>(std::max(0.0f, center_rain)), std::memory_order_relaxed);
    }

    const size_t plane_bytes = static_cast<size_t>(256u) * 256u * c_bpp;
    clouds_out.resize(plane_bytes * 32u);
    std::memset(clouds_out.data() + plane_bytes * 31u, 0, plane_bytes);
    if (r_bpp > 0)
        rain_out.resize(static_cast<size_t>(256u) * 256u * r_bpp);
    else
        rain_out.clear();

    const double Y = -static_cast<double>(cb.g117[1]);
    double u_cam_frac = 0.0, v_cam_frac = 0.0;
    compute_uv_cam(cb, u_cam_frac, v_cam_frac);
    const double det = static_cast<double>(cb.p0[0]) * cb.p2[2] - static_cast<double>(cb.p0[2]) * cb.p2[0];
    const double norm_prod =
        std::hypot(static_cast<double>(cb.p0[0]), static_cast<double>(cb.p0[2])) *
        std::hypot(static_cast<double>(cb.p2[0]), static_cast<double>(cb.p2[2]));
    const bool have_2x2 = (norm_prod > 1e-20) && (std::abs(det) > 1e-4 * norm_prod);
    const double cos_lat = std::max(0.2, std::cos(out_lat / kRadToDeg));

    if (!g_logged_cb_transform)
    {
        g_logged_cb_transform = true;
        log_msg("live transform decoded: cb=(%.3f,%.3f) u_cam=%.4f v_cam=%.4f Y=%.0f det=%.3e have_2x2=%d "
                "P0=(%.3e,%.3e,%.3e,%.3f) P2=(%.3e,%.3e,%.3e,%.3f)",
                out_lat, out_lon, u_cam_frac, v_cam_frac, Y, det, have_2x2 ? 1 : 0, cb.p0[0], cb.p0[1], cb.p0[2],
                cb.p0[3], cb.p2[0], cb.p2[1], cb.p2[2], cb.p2[3]);
    }

    const size_t row_bytes = 256u * c_bpp;
    thread_local std::vector<uint8_t> tl_row_buf;
    tl_row_buf.resize(31u * row_bytes);

    float slice_c[31];
    for (int y = 0; y < 256; ++y)
    {
        const double vf = (static_cast<double>(y) + 0.5) / 256.0;
        double dv = vf - v_cam_frac;
        if (dv > 0.5)
            dv -= 1.0;
        if (dv < -0.5)
            dv += 1.0;

        for (int x = 0; x < 256; ++x)
        {
            const double uf = (static_cast<double>(x) + 0.5) / 256.0;
            double du = uf - u_cam_frac;
            if (du > 0.5)
                du -= 1.0;
            if (du < -0.5)
                du += 1.0;

            double pt_lat = out_lat;
            double pt_lon = out_lon;
            double cos_col = cos_lat;
            if (have_2x2)
            {
                const double wx = (du * cb.p2[2] - dv * cb.p0[2]) / det;
                const double wz = (cb.p0[0] * dv - cb.p2[0] * du) / det;
                const double px = static_cast<double>(cb.g110[0]) * wx + static_cast<double>(cb.g110[1]) * Y +
                                  static_cast<double>(cb.g110[2]) * wz + cb.g110[3];
                const double py = static_cast<double>(cb.g111[0]) * wx + static_cast<double>(cb.g111[1]) * Y +
                                  static_cast<double>(cb.g111[2]) * wz + cb.g111[3];
                const double pz = static_cast<double>(cb.g112[0]) * wx + static_cast<double>(cb.g112[1]) * Y +
                                  static_cast<double>(cb.g112[2]) * wz + cb.g112[3];
                const double xy2 = px * px + py * py;
                const double n = std::sqrt(xy2 + pz * pz);
                if (n > 0.1)
                {
                    pt_lat = std::asin(std::clamp(pz / n, -1.0, 1.0)) * kRadToDeg;
                    pt_lon = std::atan2(py, px) * kRadToDeg;
                    cos_col = std::max(0.2, std::sqrt(xy2) / n);
                }
            }
            else
            {
                const double span_deg = 9.0;
                pt_lat = out_lat + dv * span_deg;
                pt_lon = out_lon + (du * span_deg) / cos_lat;
            }

            float rain_mmh = 0.0f;
            sample_grid_fast(ctx, pt_lat, pt_lon, cos_col, slice_c, rain_mmh);

            for (int z = 0; z < 31; ++z)
                pack_texel(cloud_fmt, slice_c[z], tl_row_buf.data() + static_cast<size_t>(z) * row_bytes + x * c_bpp);
            if (r_bpp > 0)
            {
                const size_t roff = (static_cast<size_t>(y) * 256u + x) * r_bpp;
                pack_texel(rain_fmt, rain_mmh, rain_out.data() + roff);
            }
        }
        const size_t y_off = static_cast<size_t>(y) * row_bytes;
        for (int z = 0; z < 31; ++z)
        {
            std::memcpy(clouds_out.data() + static_cast<size_t>(z) * plane_bytes + y_off,
                        tl_row_buf.data() + static_cast<size_t>(z) * row_bytes, row_bytes);
        }
    }
    return true;
}

inline float h_to_snow_cover(float snow_m)
{
    if (!(snow_m > 0.05f))
        return 0.0f;
    return std::clamp((snow_m - 0.05f) / 0.45f, 0.0f, 1.0f);
}

bool generate_snow_staging(const cswx::WeatherSettings &s, const CbTransform &cb, uint32_t tex_w, uint32_t tex_h,
                           reshade::api::format snow_fmt, double &out_lat, double &out_lon,
                           std::vector<uint8_t> &grid_table, std::vector<uint8_t> &snow_out, uint32_t &out_row_len,
                           uint32_t &out_nz, float &out_max_val)
{
    out_nz = 0;
    out_max_val = 0.0f;
    out_row_len = 0;
    const size_t s_bpp = format_bpp(snow_fmt);
    if (s_bpp == 0 || tex_w == 0 || tex_h == 0 || s.provider != cswx::Provider::DwdIcon || !s.inject_snow)
        return false;
    if (!decode_cb_center(cb, out_lat, out_lon))
        return false;
    if (!dwd_icon::fill_grid_table(out_lat, out_lon, grid_table.data()))
        return false;

    uint32_t hdr[4] = {};
    float p0[4] = {}, p1[4] = {};
    std::memcpy(hdr, grid_table.data() + 0, 16);
    std::memcpy(p0, grid_table.data() + 16, 16);
    std::memcpy(p1, grid_table.data() + 32, 16);
    const int gn = static_cast<int>(hdr[1]);
    if (hdr[0] != cswx::kGridMagic || gn < 2 || gn > cswx::kMaxGridN || hdr[3] == 0)
        return false;

    const float clon = p0[0], clat = p0[1], half_g = p0[2], inv_step = p0[3], n_lon = p1[2];
    const float *cells = reinterpret_cast<const float *>(grid_table.data() + 64);

    const uint32_t row_pitch = static_cast<uint32_t>(((tex_w * s_bpp + 255u) / 256u) * 256u);
    out_row_len = static_cast<uint32_t>(row_pitch / s_bpp);
    snow_out.assign(static_cast<size_t>(row_pitch) * tex_h, 0);

    const double Y = -static_cast<double>(cb.g117[1]);
    const double u_cam = static_cast<double>(cb.p0[1]) * Y + static_cast<double>(cb.p0[3]);
    const double v_cam = static_cast<double>(cb.p2[1]) * Y + static_cast<double>(cb.p2[3]);
    const bool toroidal = (u_cam < -0.25 || u_cam > 1.25 || v_cam < -0.25 || v_cam > 1.25);
    const double u_ref = toroidal ? (u_cam - std::floor(u_cam)) : u_cam;
    const double v_ref = toroidal ? (v_cam - std::floor(v_cam)) : v_cam;

    const double det = static_cast<double>(cb.p0[0]) * cb.p2[2] - static_cast<double>(cb.p0[2]) * cb.p2[0];
    const double norm_prod =
        std::hypot(static_cast<double>(cb.p0[0]), static_cast<double>(cb.p0[2])) *
        std::hypot(static_cast<double>(cb.p2[0]), static_cast<double>(cb.p2[2]));
    const bool have_2x2 = (norm_prod > 1e-20) && (std::abs(det) > 1e-4 * norm_prod);
    const double cos_lat = std::max(0.2, std::cos(out_lat / kRadToDeg));

    for (uint32_t y = 0; y < tex_h; ++y)
    {
        const double vf = (static_cast<double>(y) + 0.5) / static_cast<double>(tex_h);
        double dv = vf - v_ref;
        if (toroidal)
        {
            if (dv > 0.5)
                dv -= 1.0;
            if (dv < -0.5)
                dv += 1.0;
        }
        uint8_t *row_dst = snow_out.data() + static_cast<size_t>(y) * row_pitch;

        for (uint32_t x = 0; x < tex_w; ++x)
        {
            const double uf = (static_cast<double>(x) + 0.5) / static_cast<double>(tex_w);
            double du = uf - u_ref;
            if (toroidal)
            {
                if (du > 0.5)
                    du -= 1.0;
                if (du < -0.5)
                    du += 1.0;
            }

            double pt_lat = out_lat;
            double pt_lon = out_lon;
            if (have_2x2)
            {
                const double wx = (du * cb.p2[2] - dv * cb.p0[2]) / det;
                const double wz = (cb.p0[0] * dv - cb.p2[0] * du) / det;
                const double px = static_cast<double>(cb.g110[0]) * wx + static_cast<double>(cb.g110[1]) * Y +
                                  static_cast<double>(cb.g110[2]) * wz + cb.g110[3];
                const double py = static_cast<double>(cb.g111[0]) * wx + static_cast<double>(cb.g111[1]) * Y +
                                  static_cast<double>(cb.g111[2]) * wz + cb.g111[3];
                const double pz = static_cast<double>(cb.g112[0]) * wx + static_cast<double>(cb.g112[1]) * Y +
                                  static_cast<double>(cb.g112[2]) * wz + cb.g112[3];
                const double n = std::sqrt(px * px + py * py + pz * pz);
                if (n > 0.1)
                {
                    pt_lat = std::asin(std::clamp(pz / n, -1.0, 1.0)) * kRadToDeg;
                    pt_lon = std::atan2(py, px) * kRadToDeg;
                }
            }
            else
            {
                const double span_deg = 9.0;
                pt_lat = out_lat + dv * span_deg;
                pt_lon = out_lon + (du * span_deg) / cos_lat;
            }

            const float wgx0 = static_cast<float>(pt_lon) * inv_step;
            const float wgy = static_cast<float>(pt_lat) * inv_step;
            float dx = wgx0 - clon;
            if (dx > 0.5f * n_lon)
                dx -= n_lon;
            if (dx < -0.5f * n_lon)
                dx += n_lon;
            const float dy = wgy - clat;
            const float gx = std::clamp(half_g + dx, 0.0f, static_cast<float>(gn - 1));
            const float gy = std::clamp(half_g + dy, 0.0f, static_cast<float>(gn - 1));

            const int ix0 = std::min(static_cast<int>(gx), gn - 1);
            const int iy0 = std::min(static_cast<int>(gy), gn - 1);
            const int ix1 = std::min(ix0 + 1, gn - 1);
            const int iy1 = std::min(iy0 + 1, gn - 1);
            const float fx = gx - static_cast<float>(ix0);
            const float fy = gy - static_cast<float>(iy0);
            const float s00 = cells[(iy0 * gn + ix0) * cswx::kGridCellFloats + cswx::kWeatherSlices + 1];
            const float s10 = cells[(iy0 * gn + ix1) * cswx::kGridCellFloats + cswx::kWeatherSlices + 1];
            const float s01 = cells[(iy1 * gn + ix0) * cswx::kGridCellFloats + cswx::kWeatherSlices + 1];
            const float s11 = cells[(iy1 * gn + ix1) * cswx::kGridCellFloats + cswx::kWeatherSlices + 1];
            const float s0 = s00 + fx * (s10 - s00);
            const float s1 = s01 + fx * (s11 - s01);
            const float snow_m = s0 + fy * (s1 - s0);
            const float cover = h_to_snow_cover(snow_m);
            if (cover > 0.0f)
            {
                ++out_nz;
                if (cover > out_max_val)
                    out_max_val = cover;
            }
            pack_texel(snow_fmt, cover, row_dst + x * s_bpp);
        }
    }
    return true;
}

void build_worker()
{
    log_msg("weather builder worker started");
    std::vector<uint8_t> grid_table(cswx::kMaxGridTableBytes);
    std::vector<uint8_t> local_clouds;
    std::vector<uint8_t> local_rain;

    uint64_t built_settings_ver = 0;
    uint64_t built_prov_ver = 0;
    int64_t built_utc_min = -1;
    double built_lat = NAN;
    double built_lon = NAN;
    CbTransform built_cb{};
    ULONGLONG last_build_ms = 0;

    std::vector<uint8_t> snow_grid_table(cswx::kMaxGridTableBytes);
    std::vector<uint8_t> local_snow;
    uint64_t snow_built_settings_ver = 0;
    uint64_t snow_built_prov_ver = 0;
    int64_t snow_built_utc_min = -1;
    double snow_built_lat = NAN;
    double snow_built_lon = NAN;
    CbTransform snow_built_cb{};
    ULONGLONG snow_last_build_ms = 0;

    std::vector<uint8_t> ui_grid_buf(cswx::kMaxGridTableBytes);
    uint64_t ui_grid_prov_ver = 0;
    int64_t ui_grid_utc_min = -1;
    uint32_t ui_grid_prov = UINT32_MAX;
    bool ui_grid_eu = false;
    double ui_grid_lat = NAN, ui_grid_lon = NAN;
    ULONGLONG ui_grid_last_ms = 0;

    while (!g_stop_threads.load(std::memory_order_relaxed))
    {
        {
            std::unique_lock lk(g_build_wake_mutex);
            g_build_cv.wait_for(lk, std::chrono::milliseconds(250),
                                [] { return g_stop_threads.load(std::memory_order_relaxed); });
        }
        if (g_stop_threads.load(std::memory_order_relaxed))
            break;
        if (!g_session_active.load(std::memory_order_acquire))
            continue;

        cswx::WeatherSettings s;
        {
            const std::lock_guard lock(g_state_mutex);
            s = g_settings;
        }
        const ULONGLONG now_ms = GetTickCount64();
        const uint64_t prov_ver =
            (s.provider == cswx::Provider::DwdIcon) ? dwd_icon::data_version() : noaa_gfs::data_version();
        const int64_t utc_min = s.historical ? (g_sim_utc_s.load(std::memory_order_relaxed) / 60LL) : 0LL;

        // Publish raw unsmoothed grid and route vertical profile for the companion UI when connected.
        if (g_ui_connected.load(std::memory_order_relaxed))
        {
            const double plat = std::isfinite(g_cb_lat.load(std::memory_order_relaxed))
                                    ? g_cb_lat.load(std::memory_order_relaxed)
                                    : g_plane_lat.load(std::memory_order_relaxed);
            const double plon = std::isfinite(g_cb_lon.load(std::memory_order_relaxed))
                                    ? g_cb_lon.load(std::memory_order_relaxed)
                                    : g_plane_lon.load(std::memory_order_relaxed);
            const uint32_t p_u32 = static_cast<uint32_t>(s.provider);
            const bool ui_need_grid =
                g_grid_ipc.ptr() && std::isfinite(plat) && std::isfinite(plon) &&
                (ui_grid_prov_ver != prov_ver || ui_grid_utc_min != utc_min || ui_grid_prov != p_u32 ||
                 ui_grid_eu != s.icon_eu || !std::isfinite(ui_grid_lat) ||
                 std::abs(plat - ui_grid_lat) > 0.05 || std::abs(plon - ui_grid_lon) > 0.05 ||
                 (now_ms - ui_grid_last_ms) >= 2000ULL);
            if (ui_need_grid)
            {
                const bool ok = (s.provider == cswx::Provider::DwdIcon)
                                    ? dwd_icon::fill_grid_table(plat, plon, ui_grid_buf.data(), false)
                                    : noaa_gfs::fill_grid_table(plat, plon, ui_grid_buf.data(), false);
                if (ok)
                {
                    std::memcpy(g_grid_ipc.ptr(), ui_grid_buf.data(), cswx::kMaxGridTableBytes);
                    g_ipc_grid_seq.fetch_add(1, std::memory_order_release);
                    ui_grid_prov_ver = prov_ver;
                    ui_grid_utc_min = utc_min;
                    ui_grid_prov = p_u32;
                    ui_grid_eu = s.icon_eu;
                    ui_grid_lat = plat;
                    ui_grid_lon = plon;
                    ui_grid_last_ms = now_ms;
                }
            }
            if (auto *rp = g_route_ipc.ptr())
            {
                const uint32_t req = rp->req_seq;
                if (req != 0 && req != rp->resp_seq && rp->magic == cswx::kIpcMagic && rp->version == cswx::kIpcVersion)
                {
                    const uint32_t n = std::min(rp->count, cswx::kMaxRouteSamples);
                    if (n > 0)
                    {
                        const bool sok = (s.provider == cswx::Provider::DwdIcon)
                                             ? dwd_icon::sample_columns(rp->lats, rp->lons, n, rp->cols)
                                             : noaa_gfs::sample_columns(rp->lats, rp->lons, n, rp->cols);
                        rp->valid = sok ? 1u : 0u;
                    }
                    else
                    {
                        rp->valid = 0u;
                    }
                    std::atomic_thread_fence(std::memory_order_release);
                    rp->resp_seq = req;
                }
            }
        }

        if (!s.dynamic_clouds)
            continue;

        const uint64_t s_ver = g_settings_ver.load(std::memory_order_relaxed);

        // 1. Async snow staging build (when DWD ICON + snow injection + ch_snowIceBlend captured)
        if (g_snow_capture_done.load(std::memory_order_acquire) && s.provider == cswx::Provider::DwdIcon &&
            s.inject_snow)
        {
            CbTransform scb{};
            uint64_t scb_seq = 0;
            {
                const std::lock_guard lock(g_snow_transform_mutex);
                scb = g_snow_cb_snap;
                scb_seq = g_snow_cb_snap_seq.load(std::memory_order_acquire);
            }
            double slat = NAN, slon = NAN;
            if (decode_cb_center(scb, slat, slon))
            {
                const char *s_div =
                    detect_transform_divergence(scb, snow_built_cb, slat, slon, snow_built_lat, snow_built_lon);
                bool suv_moved = false;
                if (s_div == nullptr && snow_built_cb.valid)
                {
                    double cu = 0.0, cv = 0.0, bu = 0.0, bv = 0.0;
                    compute_uv_cam(scb, cu, cv);
                    compute_uv_cam(snow_built_cb, bu, bv);
                    suv_moved = (wrap_unit_delta(cu, bu) >= 0.002 || wrap_unit_delta(cv, bv) >= 0.002);
                }
                const bool s_moved =
                    (s_div == nullptr) &&
                    (suv_moved || std::abs(slat - snow_built_lat) > 0.015 || std::abs(slon - snow_built_lon) > 0.015);
                const bool s_first = (g_snow_staging_ready_seq.load(std::memory_order_relaxed) == 0);
                const bool s_set = (s_ver != snow_built_settings_ver);
                const bool s_prov = (prov_ver != snow_built_prov_ver);
                const bool s_time = (utc_min != snow_built_utc_min);
                const bool s_per = ((now_ms - snow_last_build_ms) >= 15000ULL);
                if (s_first || s_set || s_prov || s_time || s_div || s_moved || s_per)
                {
                    const uint32_t sw = g_targets.snow_w;
                    const uint32_t sh = g_targets.snow_h;
                    const auto sfmt = g_targets.snow_fmt;
                    uint32_t row_len = 0, nz = 0;
                    float max_val = 0.0f;
                    if (generate_snow_staging(s, scb, sw, sh, sfmt, slat, slon, snow_grid_table, local_snow, row_len,
                                              nz, max_val))
                    {
                        const std::lock_guard lock(g_snow_staging_mutex);
                        g_snow_staging.swap(local_snow);
                        g_snow_staging_fmt = sfmt;
                        g_snow_staging_w = sw;
                        g_snow_staging_h = sh;
                        g_snow_staging_row_len = row_len;
                        g_snow_staging_lat = slat;
                        g_snow_staging_lon = slon;
                        g_snow_staging_cb = scb;
                        g_snow_staging_cb_seq = scb_seq;
                        g_snow_staging_ready_seq.fetch_add(1, std::memory_order_release);
                        snow_built_settings_ver = s_ver;
                        snow_built_prov_ver = prov_ver;
                        snow_built_utc_min = utc_min;
                        snow_built_lat = slat;
                        snow_built_lon = slon;
                        snow_built_cb = scb;
                        snow_last_build_ms = now_ms;
                    }
                }
            }
        }

        if (!g_capture_done.load(std::memory_order_acquire))
            continue;

        CbTransform cb;
        uint64_t cb_seq = 0;
        {
            const std::lock_guard lock(g_transform_mutex);
            cb = g_cb_snap;
            cb_seq = g_cb_snap_seq.load(std::memory_order_acquire);
        }
        double grid_lat = NAN, grid_lon = NAN;
        if (!decode_cb_center(cb, grid_lat, grid_lon))
            continue;
        const char *div_reason = detect_transform_divergence(cb, built_cb, grid_lat, grid_lon, built_lat, built_lon);
        bool uv_moved = false;
        if (div_reason == nullptr && built_cb.valid)
        {
            double cu = 0.0, cv = 0.0, bu = 0.0, bv = 0.0;
            compute_uv_cam(cb, cu, cv);
            compute_uv_cam(built_cb, bu, bv);
            uv_moved = (wrap_unit_delta(cu, bu) >= 0.001 || wrap_unit_delta(cv, bv) >= 0.001);
        }
        const bool moved = (div_reason == nullptr) &&
                           (uv_moved || std::abs(grid_lat - built_lat) > 0.008 || std::abs(grid_lon - built_lon) > 0.008);
        const bool first_build = (g_staging_ready_seq.load(std::memory_order_relaxed) == 0);
        const bool settings_changed = (s_ver != built_settings_ver);
        const bool prov_changed = (prov_ver != built_prov_ver);
        const bool hist_time_changed = (utc_min != built_utc_min);
        const bool periodic = ((now_ms - last_build_ms) >= 15000ULL);
        const char *build_reason = first_build       ? "init"
                                 : settings_changed  ? "settings"
                                 : prov_changed      ? "provider-data"
                                 : hist_time_changed ? "sim-time"
                                 : div_reason        ? div_reason
                                 : moved             ? "move"
                                 : periodic          ? "periodic"
                                                     : nullptr;
        if (!build_reason)
            continue;

        const auto cloud_fmt = g_targets.cloud_fmt;
        const auto rain_fmt = g_targets.rain_fmt;
        const auto t0 = std::chrono::steady_clock::now();
        if (!generate_weather_staging(s, cb, cloud_fmt, rain_fmt, grid_lat, grid_lon, grid_table, local_clouds, local_rain))
            continue;
        const double built_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        // Discard if the camera jumped/rebased while building asynchronously.
        CbTransform latest_cb{};
        double latest_lat = NAN, latest_lon = NAN;
        {
            const std::lock_guard lock(g_transform_mutex);
            latest_cb = g_cb_snap;
        }
        if (decode_cb_center(latest_cb, latest_lat, latest_lon))
        {
            const char *stale_div =
                detect_transform_divergence(latest_cb, cb, latest_lat, latest_lon, grid_lat, grid_lon, 0.0012, 0.010);
            if (stale_div != nullptr)
            {
                log_msg("intent [async-discard]: dropped stale async build (%s, built %.3f,%.3f vs live %.3f,%.3f)",
                        stale_div, grid_lat, grid_lon, latest_lat, latest_lon);
                continue;
            }
        }

        uint64_t new_seq = 0;
        bool discarded = false;
        {
            const std::lock_guard lock(g_staging_mutex);
            if (cb_seq < g_staging_cb_seq && g_staging_cb.valid &&
                detect_transform_divergence(g_staging_cb, cb, g_staging_lat, g_staging_lon, grid_lat, grid_lon, 0.0012,
                                            0.010) != nullptr)
            {
                discarded = true;
            }
            else
            {
                g_staging_clouds.swap(local_clouds);
                g_staging_rain.swap(local_rain);
                g_staging_cloud_fmt = cloud_fmt;
                g_staging_rain_fmt = rain_fmt;
                g_staging_lat = grid_lat;
                g_staging_lon = grid_lon;
                g_staging_cb = cb;
                g_staging_cb_seq = cb_seq;
                new_seq = g_staging_ready_seq.fetch_add(1, std::memory_order_release) + 1;
            }
        }
        if (discarded)
        {
            log_msg("intent [async-discard]: dropped stale async build (cb_seq %llu superseded by sync %llu)",
                    static_cast<unsigned long long>(cb_seq), static_cast<unsigned long long>(g_staging_cb_seq));
            continue;
        }
        if (std::strcmp(build_reason, "periodic") != 0)
        {
            double cu = 0.0, cv = 0.0;
            compute_uv_cam(cb, cu, cv);
            log_msg("intent [async-build]: reason=%s cb=(%.3f,%.3f) u=(%.4f,%.4f) staged seq=%llu in %.1f ms",
                    build_reason, grid_lat, grid_lon, cu, cv, static_cast<unsigned long long>(new_seq), built_ms);
        }

        built_settings_ver = s_ver;
        built_prov_ver = prov_ver;
        built_utc_min = utc_min;
        built_lat = grid_lat;
        built_lon = grid_lon;
        built_cb = cb;
        last_build_ms = now_ms;
    }
}

void ensure_backup_textures(reshade::api::device *dev)
{
    auto clone_tex = [&](reshade::api::resource src, reshade::api::resource &dst) {
        if (src.handle == 0 || dst.handle != 0)
            return;
        reshade::api::resource_desc bd = dev->get_resource_desc(src);
        bd.heap = reshade::api::memory_heap::default_;
        bd.usage = reshade::api::resource_usage::copy_dest | reshade::api::resource_usage::copy_source;
        bd.flags = reshade::api::resource_flags::none;
        dev->create_resource(bd, nullptr, reshade::api::resource_usage::copy_dest, &dst);
    };
    for (size_t i = 0; i < 2; ++i)
    {
        clone_tex(g_targets.cloud_maps[i], g_targets.backup_cloud[i]);
        clone_tex(g_targets.rain_maps[i], g_targets.backup_rain[i]);
    }
}

void ensure_snow_backup_textures(reshade::api::device *dev)
{
    auto clone_tex = [&](reshade::api::resource src, reshade::api::resource &dst) {
        if (src.handle == 0 || dst.handle != 0)
            return;
        reshade::api::resource_desc bd = dev->get_resource_desc(src);
        bd.heap = reshade::api::memory_heap::default_;
        bd.usage = reshade::api::resource_usage::copy_dest | reshade::api::resource_usage::copy_source;
        bd.flags = reshade::api::resource_flags::none;
        dev->create_resource(bd, nullptr, reshade::api::resource_usage::copy_dest, &dst);
    };
    for (size_t i = 0; i < 2; ++i)
        clone_tex(g_targets.snow_maps[i], g_targets.backup_snow[i]);
}

void snapshot_snow_to_backup(reshade::api::command_list *cmd)
{
    tl_in_own_copy = true;
    for (size_t i = 0; i < 2; ++i)
    {
        const auto src = g_targets.snow_maps[i];
        const auto dst = g_targets.backup_snow[i];
        if (src.handle == 0 || dst.handle == 0)
            continue;
        cmd->barrier(src, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_source);
        cmd->copy_texture_region(src, 0, nullptr, dst, 0, nullptr);
        cmd->barrier(src, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::shader_resource);
    }
    tl_in_own_copy = false;
    g_snow_backup_initialized = true;
}

void restore_snow_from_backup(reshade::api::command_list *cmd)
{
    tl_in_own_copy = true;
    for (size_t i = 0; i < 2; ++i)
    {
        const auto src = g_targets.backup_snow[i];
        const auto dst = g_targets.snow_maps[i];
        if (src.handle == 0 || dst.handle == 0)
            continue;
        cmd->barrier(src, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::copy_source);
        cmd->barrier(dst, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_dest);
        cmd->copy_texture_region(src, 0, nullptr, dst, 0, nullptr);
        cmd->barrier(dst, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::shader_resource);
        cmd->barrier(src, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::copy_dest);
    }
    tl_in_own_copy = false;
}

void snapshot_targets_to_backup(reshade::api::command_list *cmd)
{
    tl_in_own_copy = true;
    auto copy_Pair = [&](reshade::api::resource src, reshade::api::resource dst) {
        if (src.handle == 0 || dst.handle == 0)
            return;
        cmd->barrier(src, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_source);
        cmd->copy_texture_region(src, 0, nullptr, dst, 0, nullptr);
        cmd->barrier(src, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::shader_resource);
    };
    for (size_t i = 0; i < 2; ++i)
    {
        copy_Pair(g_targets.cloud_maps[i], g_targets.backup_cloud[i]);
        copy_Pair(g_targets.rain_maps[i], g_targets.backup_rain[i]);
    }
    tl_in_own_copy = false;
    g_backup_initialized = true;
}

void restore_backup_to_targets(reshade::api::command_list *cmd)
{
    tl_in_own_copy = true;
    auto copy_Pair = [&](reshade::api::resource src, reshade::api::resource dst) {
        if (src.handle == 0 || dst.handle == 0)
            return;
        cmd->barrier(src, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::copy_source);
        cmd->barrier(dst, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_dest);
        cmd->copy_texture_region(src, 0, nullptr, dst, 0, nullptr);
        cmd->barrier(dst, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::shader_resource);
        cmd->barrier(src, reshade::api::resource_usage::copy_source, reshade::api::resource_usage::copy_dest);
    };
    for (size_t i = 0; i < 2; ++i)
    {
        copy_Pair(g_targets.backup_cloud[i], g_targets.cloud_maps[i]);
        copy_Pair(g_targets.backup_rain[i], g_targets.rain_maps[i]);
    }
    tl_in_own_copy = false;
}

bool read_cb_transform_direct(reshade::api::device *dev, const CbBinding &cb1, const CbBinding &cb2, CbTransform &out)
{
    if (g_cb1_needs_barrier || g_cb2_needs_barrier || cb1.buf == 0 || cb2.buf == 0)
        return false;

    void *p2_raw = nullptr;
    if (!dev->map_buffer_region({ cb2.buf }, 0, UINT64_MAX, reshade::api::map_access::read_only, &p2_raw) || !p2_raw)
        return false;

    const auto *b2 = static_cast<const uint8_t *>(p2_raw) + cb2.offset;
    std::memcpy(out.p0, b2 + 0, 16);
    std::memcpy(out.p2, b2 + 32, 16);

    if (cb1.buf == cb2.buf)
    {
        const auto *b1 = static_cast<const uint8_t *>(p2_raw) + cb1.offset + 110u * 16u;
        std::memcpy(out.g110, b1 + 0, 16);
        std::memcpy(out.g111, b1 + 16, 16);
        std::memcpy(out.g112, b1 + 32, 16);
        std::memcpy(out.g117, b1 + 112, 16);
        dev->unmap_buffer_region({ cb2.buf });
    }
    else
    {
        dev->unmap_buffer_region({ cb2.buf });
        void *p1_raw = nullptr;
        if (!dev->map_buffer_region({ cb1.buf }, 0, UINT64_MAX, reshade::api::map_access::read_only, &p1_raw) || !p1_raw)
            return false;
        const auto *b1 = static_cast<const uint8_t *>(p1_raw) + cb1.offset + 110u * 16u;
        std::memcpy(out.g110, b1 + 0, 16);
        std::memcpy(out.g111, b1 + 16, 16);
        std::memcpy(out.g112, b1 + 32, 16);
        std::memcpy(out.g117, b1 + 112, 16);
        dev->unmap_buffer_region({ cb1.buf });
    }

    const double p0_norm = std::hypot(std::hypot(out.p0[0], out.p0[1]), out.p0[2]);
    if (!std::isfinite(p0_norm) || !(p0_norm > 1e-9))
        return false;
    out.valid = true;
    double tmp_lat = 0.0, tmp_lon = 0.0;
    if (!decode_cb_center(out, tmp_lat, tmp_lon))
    {
        out.valid = false;
        return false;
    }
    return true;
}

void resolve_live_cbs(uint64_t cmd_native, uint32_t slot1, const CbBinding &fb1, CbBinding &out1,
                      uint32_t slot2, const CbBinding &fb2, CbBinding &out2,
                      uint32_t slot0 = UINT32_MAX, const CbBinding *fb0 = nullptr, CbBinding *out0 = nullptr)
{
    out1 = fb1;
    out2 = fb2;
    if (out0 && fb0)
        *out0 = *fb0;
    if (slot1 == UINT32_MAX && slot2 == UINT32_MAX && slot0 == UINT32_MAX)
        return;

    BoundSlot slot{};
    for (const auto &e : tl_cmd_cb)
    {
        if (e.cmd == cmd_native && e.table.heap != 0)
        {
            slot = e.table;
            break;
        }
    }

    const std::lock_guard lock(g_cb_mutex);
    if (slot.heap == 0)
    {
        const auto cit = g_cmd_cb_table.find(cmd_native);
        if (cit != g_cmd_cb_table.end() && cit->second.heap != 0)
            slot = cit->second;
    }
    if (slot.heap != 0)
    {
        const auto hit = g_cb_heap_slots.find(slot.heap);
        if (hit != g_cb_heap_slots.end())
        {
            CbBinding tmp{};
            if (out0 && slot0 != UINT32_MAX && hit->second.get(slot.offset + slot0, tmp))
                *out0 = tmp;
            if (slot1 != UINT32_MAX && hit->second.get(slot.offset + slot1, tmp))
                out1 = tmp;
            if (slot2 != UINT32_MAX && hit->second.get(slot.offset + slot2, tmp))
                out2 = tmp;
        }
    }
}

void neutralize_metar_rain_bubbles(reshade::api::device *dev, const CbBinding &cb0)
{
    if (!dev || cb0.buf == 0)
        return;
    const auto desc = dev->get_resource_desc({ cb0.buf });
    if (desc.heap != reshade::api::memory_heap::upload)
        return;
    const uint64_t avail = (cb0.offset < desc.buffer.size) ? (desc.buffer.size - cb0.offset) : 0ULL;
    const uint64_t cb_len = (cb0.size != 0 && cb0.size != UINT64_MAX) ? std::min(cb0.size, avail) : avail;
    if (cb_len < 176ULL) // Need at least cb0[6].x (off 96) + 1 entry cb0[10] (off 160..175)
        return;
    const uint64_t map_len = std::min<uint64_t>(cb_len, 2208ULL); // up to 128 METAR entries (cb0[10..137])
    void *ptr = nullptr;
    if (!dev->map_buffer_region({ cb0.buf }, cb0.offset, map_len, reshade::api::map_access::read_write, &ptr) || !ptr)
        return;
    auto *bytes = static_cast<uint8_t *>(ptr);
    int32_t num_metars = 0;
    std::memcpy(&num_metars, bytes + 96, sizeof(int32_t));
    int patched = 0;
    if (num_metars > 0 && num_metars <= 256)
    {
        const int max_entries = static_cast<int>((map_len - 160ULL) / 16ULL);
        const int n = std::min(static_cast<int>(num_metars), std::min(128, max_entries));
        const float kNoMetarRain = -1.0f;
        for (int i = 0; i < n; ++i)
        {
            const size_t off = 160u + static_cast<size_t>(i) * 16u + 8u; // cb0[10 + i].z
            float cur = -1.0f;
            std::memcpy(&cur, bytes + off, sizeof(float));
            if (cur != kNoMetarRain)
            {
                std::memcpy(bytes + off, &kNoMetarRain, sizeof(float));
                ++patched;
            }
        }
    }
    dev->unmap_buffer_region({ cb0.buf });
    if (patched > 0 && !g_metar_rain_logged.exchange(true, std::memory_order_relaxed))
    {
        log_msg("neutralized %d airport METAR rain bubble(s) in ch_cloudDensity cb0 (num_metars=%d)", patched, num_metars);
    }
}

bool handle_snow_dispatch(reshade::api::command_list *cmd, uint64_t cmd_native, uint32_t gx, uint32_t gy, uint32_t gz)
{
    const bool session_on = g_session_active.load(std::memory_order_acquire);
    if (!g_snow_capture_done.load(std::memory_order_acquire))
    {
        if (!session_on)
            return false;
        const std::lock_guard lock(g_gpu_mutex);
        if (g_upload_dev != cmd->get_device())
            return false;
        auto it = tl_cmd_states.find(cmd_native);
        if (it == tl_cmd_states.end())
        {
            log_msg("ch_snowIceBlend dispatch (%ux%ux%u): no cmd descriptor state yet", gx, gy, gz);
            return false;
        }

        std::array<reshade::api::resource, 8> srv_slot_res{};
        std::vector<reshade::api::resource> tex2d_snow;
        uint32_t cb_param = UINT32_MAX, cb0_slot = UINT32_MAX, cb1_slot = UINT32_MAX, cb2_slot = UINT32_MAX;
        CbBinding cb0_found{}, cb1_found{}, cb2_found{};

        for (const auto &[param, slot] : it->second.tables)
        {
            const auto hit = g_heap_slots.find(slot.heap);
            if (hit != g_heap_slots.end())
            {
                for (uint32_t k = 0; k < 32; ++k)
                {
                    const auto eit = hit->second.find(slot.offset + k);
                    if (eit == hit->second.end() || eit->second.view_or_buf == 0)
                        continue;
                    if (eit->second.type == reshade::api::descriptor_type::unordered_access_view)
                        continue;
                    const auto vit = g_view_to_res.find(eit->second.view_or_buf);
                    if (vit == g_view_to_res.end())
                        continue;
                    const auto rit = g_res_descs.find(vit->second);
                    if (rit == g_res_descs.end())
                        continue;
                    const auto &d = rit->second;
                    const reshade::api::resource r = { vit->second };
                    if (d.type == reshade::api::resource_type::texture_2d && d.texture.levels == 1 &&
                        d.texture.width == d.texture.height && is_supported_snow_fmt(d.texture.format))
                    {
                        log_msg("ch_snowIceBlend SRV param=%u idx=%u res=0x%llx (%ux%u fmt=%u)", param, k,
                                static_cast<unsigned long long>(r.handle), d.texture.width, d.texture.height,
                                static_cast<unsigned>(d.texture.format));
                        if (param == 1 && k < 8)
                            srv_slot_res[k] = r;
                        if (std::find(tex2d_snow.begin(), tex2d_snow.end(), r) == tex2d_snow.end())
                            tex2d_snow.push_back(r);
                    }
                }
            }
            if (param == 2)
            {
                const std::lock_guard cblock(g_cb_mutex);
                const auto cbhit = g_cb_heap_slots.find(slot.heap);
                if (cbhit != g_cb_heap_slots.end())
                {
                    for (uint32_t k = 0; k < 16; ++k)
                    {
                        CbBinding b{};
                        if (!cbhit->second.get(slot.offset + k, b))
                            continue;
                        log_msg("ch_snowIceBlend CB slot param=%u idx=%u buf=0x%llx off=%llu size=%llu", param, k,
                                static_cast<unsigned long long>(b.buf), static_cast<unsigned long long>(b.offset),
                                static_cast<unsigned long long>(b.size));
                        if (k == 0 && ((b.size >= 256 && b.size <= 16384) || b.size == UINT64_MAX))
                        {
                            cb_param = param;
                            cb0_slot = k;
                            cb0_found = b;
                        }
                        else if (k == 1 && (b.size >= 4608 || b.size == UINT64_MAX))
                        {
                            cb_param = param;
                            cb1_slot = k;
                            cb1_found = b;
                        }
                        else if (k == 2 && (b.size >= 128 || b.size == UINT64_MAX))
                        {
                            cb_param = param;
                            cb2_slot = k;
                            cb2_found = b;
                        }
                    }
                }
            }
        }

        if (srv_slot_res[0].handle && srv_slot_res[1].handle)
        {
            g_targets.snow_maps[0] = srv_slot_res[0];
            g_targets.snow_maps[1] = srv_slot_res[1];
        }
        else if (tex2d_snow.size() >= 2)
        {
            g_targets.snow_maps[0] = tex2d_snow[0];
            g_targets.snow_maps[1] = tex2d_snow[1];
        }
        else
        {
            log_msg("ch_snowIceBlend dispatch (%ux%ux%u): tex2d_snow=%zu (<2), waiting", gx, gy, gz,
                    tex2d_snow.size());
            return false;
        }

        const auto &sd0 = g_res_descs[g_targets.snow_maps[0].handle];
        g_targets.snow_fmt = sd0.texture.format;
        g_targets.snow_w = sd0.texture.width;
        g_targets.snow_h = sd0.texture.height;

        const size_t sbpp = format_bpp(g_targets.snow_fmt);
        const uint64_t row_pitch = ((static_cast<uint64_t>(g_targets.snow_w) * sbpp + 255ull) / 256ull) * 256ull;
        const uint64_t need_bytes = std::max<uint64_t>(row_pitch * g_targets.snow_h, 4096ull);
        if (g_snow_upload_buf.handle == 0 || g_snow_upload_buf_bytes < need_bytes)
        {
            if (g_snow_upload_buf.handle != 0)
                cmd->get_device()->destroy_resource(g_snow_upload_buf);
            reshade::api::resource_desc desc(need_bytes, reshade::api::memory_heap::upload,
                                             reshade::api::resource_usage::copy_source);
            if (!cmd->get_device()->create_resource(desc, nullptr, reshade::api::resource_usage::cpu_access,
                                                    &g_snow_upload_buf))
            {
                log_msg("WARNING: failed to create snow GPU upload buffer");
                return false;
            }
            g_snow_upload_buf_bytes = need_bytes;
        }

        {
            const std::lock_guard cblock(g_cb_mutex);
            g_snow_cb_param = cb_param;
            g_snow_cb1_slot = cb1_slot;
            g_snow_cb2_slot = cb2_slot;
            g_snow_cb1_expected_size.store((cb1_found.size != 0 && cb1_found.size != UINT64_MAX) ? cb1_found.size : 0,
                                           std::memory_order_relaxed);
            g_snow_cb2_expected_size.store((cb2_found.size != 0 && cb2_found.size != UINT64_MAX) ? cb2_found.size : 0,
                                           std::memory_order_relaxed);
            g_snow_last_cb1 = cb1_found;
            g_snow_last_cb2 = cb2_found;
            if (cb_param != UINT32_MAX)
            {
                const auto tit = it->second.tables.find(cb_param);
                if (tit != it->second.tables.end())
                    g_cmd_cb_table[cmd_native] = tit->second;
            }
            reshade::api::device *dev = cmd->get_device();
            if (cb1_found.buf)
                g_snow_cb1_needs_barrier =
                    (dev->get_resource_desc({ cb1_found.buf }).heap == reshade::api::memory_heap::default_);
            if (cb2_found.buf)
                g_snow_cb2_needs_barrier =
                    (dev->get_resource_desc({ cb2_found.buf }).heap == reshade::api::memory_heap::default_);
        }

        ensure_snow_backup_textures(cmd->get_device());
        g_snow_capture_done.store(true, std::memory_order_release);
        if (!pre_capture_pending())
            tl_cmd_states.clear();
        update_tracking_cb();
        log_msg("captured ch_snowIceBlend cleanly: t0/t1=%ux%u fmt=%u dispatch=%ux%ux%u cb_param=%u (cb1=%u cb2=%u)",
                g_targets.snow_w, g_targets.snow_h, static_cast<unsigned>(g_targets.snow_fmt), gx, gy, gz, cb_param,
                cb1_slot, cb2_slot);
    }

    reshade::api::device *dev = cmd->get_device();
    if (g_snow_upload_buf.handle == 0 || g_upload_dev != dev)
        return false;

    if (g_snow_session_reset_backup.exchange(false, std::memory_order_acq_rel))
    {
        g_snow_backup_initialized = false;
        g_snow_injected_active = false;
        g_snow_uploaded_seq = 0;
        g_snow_uploaded_lat = NAN;
        g_snow_uploaded_lon = NAN;
        g_snow_uploaded_cb = {};
        g_snow_gpu_upload_pending = false;
        g_snow_last_cb_read_ms = 0;
        g_snow_logged_target = false;
    }

    thread_local uint64_t tl_snow_settings_ver = 0;
    thread_local cswx::WeatherSettings tl_snow_settings{};
    const uint64_t cur_ver = g_settings_ver.load(std::memory_order_acquire);
    if (cur_ver != tl_snow_settings_ver)
    {
        const std::lock_guard lock(g_state_mutex);
        tl_snow_settings = g_settings;
        tl_snow_settings_ver = cur_ver;
    }
    const cswx::WeatherSettings &s = tl_snow_settings;

    if (!session_on || !s.dynamic_clouds || s.provider != cswx::Provider::DwdIcon || !s.inject_snow)
    {
        g_redirect_snow_backups.store(false, std::memory_order_relaxed);
        if (g_snow_injected_active && g_snow_backup_initialized)
        {
            restore_snow_from_backup(cmd);
            g_snow_injected_active = false;
            g_snow_backup_initialized = false;
            g_snow_uploaded_seq = 0;
            g_snow_uploaded_lat = NAN;
            g_snow_uploaded_lon = NAN;
            g_snow_uploaded_cb = {};
            g_snow_gpu_upload_pending = false;
            log_msg("intent [restore-snow]: restored stock MSFS snow maps from GPU backup");
        }
        return false;
    }

    const ULONGLONG now_ms = GetTickCount64();
    CbBinding cb1{}, cb2{};
    resolve_live_cbs(cmd_native, g_snow_cb1_slot, g_snow_last_cb1, cb1, g_snow_cb2_slot, g_snow_last_cb2, cb2);

    CbTransform live_cb{};
    uint64_t snap_seq = g_snow_cb_snap_seq.load(std::memory_order_acquire);
    const bool same_cb = (cb1.buf != 0 && cb2.buf != 0 && cb1.buf == g_snow_last_read_cb1.buf &&
                          cb1.offset == g_snow_last_read_cb1.offset && cb2.buf == g_snow_last_read_cb2.buf &&
                          cb2.offset == g_snow_last_read_cb2.offset && g_snow_last_read_cb.valid &&
                          (now_ms - g_snow_last_cb_read_ms) < 8ULL);
    if (same_cb)
    {
        live_cb = g_snow_last_read_cb;
    }
    else if (!g_snow_cb1_needs_barrier && !g_snow_cb2_needs_barrier && cb1.buf != 0 && cb2.buf != 0 &&
             read_cb_transform_direct(dev, cb1, cb2, live_cb))
    {
        g_snow_last_cb_read_ms = now_ms;
        g_snow_last_read_cb1 = cb1;
        g_snow_last_read_cb2 = cb2;
        g_snow_last_read_cb = live_cb;
        if (!g_snow_logged_cb)
        {
            g_snow_logged_cb = true;
            double clat = NAN, clon = NAN;
            decode_cb_center(live_cb, clat, clon);
            const double Y = -static_cast<double>(live_cb.g117[1]);
            const double u0 = static_cast<double>(live_cb.p0[1]) * Y + live_cb.p0[3];
            const double v0 = static_cast<double>(live_cb.p2[1]) * Y + live_cb.p2[3];
            log_msg("snow CB transform decoded: cb=(%.3f,%.3f) u0=%.4f v0=%.4f P0=(%.3e,%.3e,%.3e,%.3f) "
                    "P2=(%.3e,%.3e,%.3e,%.3f)",
                    clat, clon, u0, v0, live_cb.p0[0], live_cb.p0[1], live_cb.p0[2], live_cb.p0[3],
                    live_cb.p2[0], live_cb.p2[1], live_cb.p2[2], live_cb.p2[3]);
        }
        {
            const std::lock_guard lock(g_snow_transform_mutex);
            g_snow_cb_snap = live_cb;
        }
        snap_seq = g_snow_cb_snap_seq.fetch_add(1, std::memory_order_release) + 1;
    }
    else
    {
        const std::lock_guard lock(g_snow_transform_mutex);
        live_cb = g_snow_cb_snap;
    }

    double cb_lat = NAN, cb_lon = NAN;
    const bool have_center = decode_cb_center(live_cb, cb_lat, cb_lon);
    const uint64_t ready_seq = g_snow_staging_ready_seq.load(std::memory_order_acquire);
    const char *sync_reason =
        have_center
            ? detect_transform_divergence(live_cb, g_snow_uploaded_cb, cb_lat, cb_lon, g_snow_uploaded_lat,
                                          g_snow_uploaded_lon)
            : nullptr;
    bool need_sync = have_center && (sync_reason != nullptr || ready_seq == 0);

    if (!need_sync)
    {
        if (ready_seq == 0)
            return false;
        if (!g_snow_backup_initialized)
        {
            snapshot_snow_to_backup(cmd);
            log_msg("intent [snapshot-snow]: captured stock MSFS snow maps to GPU backup");
        }
        g_redirect_snow_backups.store(true, std::memory_order_relaxed);

        if (ready_seq != g_snow_uploaded_seq)
        {
            const std::lock_guard lock(g_snow_staging_mutex);
            if (g_snow_staging.empty() || g_snow_staging_fmt != g_targets.snow_fmt)
                return false;
            const char *stage_div =
                have_center
                    ? detect_transform_divergence(live_cb, g_snow_staging_cb, cb_lat, cb_lon, g_snow_staging_lat,
                                                  g_snow_staging_lon)
                    : nullptr;
            if (stage_div != nullptr)
            {
                need_sync = true;
            }
            else
            {
                void *mapped = nullptr;
                if (!dev->map_buffer_region(g_snow_upload_buf, 0, g_snow_upload_buf_bytes,
                                            reshade::api::map_access::write_only, &mapped) ||
                    !mapped)
                    return false;
                std::memcpy(mapped, g_snow_staging.data(),
                            std::min<size_t>(g_snow_staging.size(), g_snow_upload_buf_bytes));
                dev->unmap_buffer_region(g_snow_upload_buf);
                g_snow_sync_row_len = g_snow_staging_row_len;
                g_snow_uploaded_lat = g_snow_staging_lat;
                g_snow_uploaded_lon = g_snow_staging_lon;
                g_snow_uploaded_cb = g_snow_staging_cb;
                g_snow_uploaded_seq = ready_seq;
                g_snow_gpu_upload_pending = true;
            }
        }
    }

    if (need_sync)
    {
        double built_lat = NAN, built_lon = NAN;
        uint32_t row_len = 0, nz = 0;
        float max_val = 0.0f;
        if (!generate_snow_staging(s, live_cb, g_targets.snow_w, g_targets.snow_h, g_targets.snow_fmt, built_lat,
                                   built_lon, g_snow_sync_grid_table, g_snow_sync_buf, row_len, nz, max_val))
            return false;

        if (!g_snow_backup_initialized)
        {
            snapshot_snow_to_backup(cmd);
            log_msg("intent [snapshot-snow]: captured stock MSFS snow maps to GPU backup");
        }
        g_redirect_snow_backups.store(true, std::memory_order_relaxed);

        void *mapped = nullptr;
        if (!dev->map_buffer_region(g_snow_upload_buf, 0, g_snow_upload_buf_bytes,
                                    reshade::api::map_access::write_only, &mapped) ||
            !mapped)
            return false;
        std::memcpy(mapped, g_snow_sync_buf.data(), std::min<size_t>(g_snow_sync_buf.size(), g_snow_upload_buf_bytes));
        dev->unmap_buffer_region(g_snow_upload_buf);

        uint64_t new_seq = 0;
        {
            const std::lock_guard lock(g_snow_staging_mutex);
            g_snow_staging.swap(g_snow_sync_buf);
            g_snow_staging_fmt = g_targets.snow_fmt;
            g_snow_staging_w = g_targets.snow_w;
            g_snow_staging_h = g_targets.snow_h;
            g_snow_staging_row_len = row_len;
            g_snow_staging_lat = built_lat;
            g_snow_staging_lon = built_lon;
            g_snow_staging_cb = live_cb;
            g_snow_staging_cb_seq = snap_seq;
            new_seq = g_snow_staging_ready_seq.fetch_add(1, std::memory_order_release) + 1;
        }
        g_snow_sync_row_len = row_len;
        g_snow_uploaded_lat = built_lat;
        g_snow_uploaded_lon = built_lon;
        g_snow_uploaded_cb = live_cb;
        g_snow_uploaded_seq = new_seq;
        g_snow_gpu_upload_pending = true;
        log_msg("intent [snow-sync]: cb=(%.3f,%.3f) nz=%u/%u max_cover=%.3f (seq=%llu)", built_lat, built_lon, nz,
                g_targets.snow_w * g_targets.snow_h, max_val, static_cast<unsigned long long>(new_seq));
    }

    if (g_snow_gpu_upload_pending || !g_snow_injected_active)
    {
        const uint32_t rlen = g_snow_sync_row_len ? g_snow_sync_row_len : g_targets.snow_w;
        tl_in_own_copy = true;
        for (auto tex : g_targets.snow_maps)
        {
            if (tex.handle == 0)
                continue;
            cmd->barrier(tex, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_dest);
            cmd->copy_buffer_to_texture(g_snow_upload_buf, 0, rlen, g_targets.snow_h, tex, 0);
            cmd->barrier(tex, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::shader_resource);
        }
        tl_in_own_copy = false;
        g_snow_gpu_upload_pending = false;
        g_snow_injected_active = true;
    }

    if (!g_snow_logged_target)
    {
        g_snow_logged_target = true;
        log_msg("uploaded ICON snow maps to GPU (seq=%llu, %ux%u fmt=%u)",
                static_cast<unsigned long long>(g_snow_uploaded_seq), g_targets.snow_w, g_targets.snow_h,
                static_cast<unsigned>(g_targets.snow_fmt));
    }
    return false;
}

void handle_atmo_table(reshade::api::command_list *cmd, const BoundSlot &cb_tbl)
{
    if (cb_tbl.heap == 0)
        return;

    thread_local std::vector<FrameWetCb> tl_cands;
    tl_cands.clear();
    {
        const std::lock_guard cblock(g_cb_mutex);
        const auto hit = g_cb_heap_slots.find(cb_tbl.heap);
        if (hit == g_cb_heap_slots.end())
            return;
        for (uint32_t k = 0; k < 6u; ++k)
        {
            CbBinding b{};
            if (!hit->second.get(cb_tbl.offset + k, b) || b.buf == 0 || b.size != 256ULL)
                continue;
            const auto bit = g_cb_buf_info.find(b.buf);
            if (bit != g_cb_buf_info.end() && bit->second.is_upload && b.offset + 96ULL <= bit->second.bytes)
                tl_cands.push_back({ b.buf, b.offset });
        }
    }
    if (tl_cands.empty())
        return;

    cswx::FogOutput fo{};
    {
        const std::lock_guard flock(g_fog_param_mutex);
        fo = g_fog_target;
    }
    if (!fo.active)
        return;

    // Dual-patch: patch immediately AND queue for execute_command_list right before GPU submission
    const bool need_light = fo.patch_atmo && (fo.twilight_sun_mul < 0.995f || std::abs(fo.moon_mul - 1.0f) > 0.005f);
    patch_fog_cbs_batch(cmd->get_device(), tl_cands, fo);
    if (need_light)
        patch_twilight_light_cbs_batch(cmd->get_device(), tl_cands, fo.twilight_sun_mul, fo.moon_mul);
    {
        const uint64_t cmd_native = cmd->get_native();
        const std::lock_guard wlock(g_wet_exec_mutex);
        auto &fog_vec = g_pending_fog_cbs[cmd_native];
        for (const auto &c : tl_cands)
        {
            bool exists = false;
            for (const auto &e : fog_vec)
            {
                if (e.buf == c.buf && e.offset == c.offset)
                {
                    exists = true;
                    break;
                }
            }
            if (!exists && fog_vec.size() < 64u)
                fog_vec.push_back(c);
        }
        if (!fog_vec.empty())
            g_has_pending_fog_cbs.store(true, std::memory_order_release);
        if (need_light)
        {
            auto &light_vec = g_pending_light_cbs[cmd_native];
            for (const auto &c : tl_cands)
            {
                bool exists = false;
                for (const auto &e : light_vec)
                {
                    if (e.buf == c.buf && e.offset == c.offset)
                    {
                        exists = true;
                        break;
                    }
                }
                if (!exists && light_vec.size() < 64u)
                    light_vec.push_back(c);
            }
            if (!light_vec.empty())
                g_has_pending_light_cbs.store(true, std::memory_order_release);
        }
    }
}

void handle_atmo_dispatch(reshade::api::command_list *cmd, uint64_t cmd_native)
{
    for (const auto &e : tl_cmd_cb)
    {
        if (e.cmd == cmd_native)
        {
            handle_atmo_table(cmd, e.table);
            return;
        }
    }
}

bool on_draw(reshade::api::command_list *cmd, uint32_t, uint32_t, uint32_t, uint32_t)
{
    if (tl_atmo_ps_cmd == 0)
        return false;
    const uint64_t cmd_native = cmd->get_native();
    if (cmd_native != tl_atmo_ps_cmd || !g_fog_override_active.load(std::memory_order_acquire))
        return false;
    for (const auto &e : tl_cmd_ps_cb)
    {
        if (e.cmd == cmd_native)
        {
            handle_atmo_table(cmd, e.table);
            break;
        }
    }
    return false;
}

bool on_dispatch(reshade::api::command_list *cmd, uint32_t gx, uint32_t gy, uint32_t gz)
{
    const uint64_t cmd_native = cmd->get_native();
    const bool is_cloud =
        (cmd_native == tl_cloud_cmd || cmd_native == g_active_cloud_cmd.load(std::memory_order_relaxed));
    if (!is_cloud)
    {
        if (cmd_native == tl_snow_cmd || cmd_native == g_active_snow_cmd.load(std::memory_order_relaxed))
            return handle_snow_dispatch(cmd, cmd_native, gx, gy, gz);
        if (cmd_native == tl_atmo_cmd && g_fog_override_active.load(std::memory_order_acquire))
            handle_atmo_dispatch(cmd, cmd_native);
        return false;
    }

    const bool session_on = g_session_active.load(std::memory_order_acquire);
    if (!g_capture_done.load(std::memory_order_acquire))
    {
        if (!session_on)
            return false;
        const std::lock_guard lock(g_gpu_mutex);
        if (g_upload_buf.handle == 0 || g_upload_dev != cmd->get_device())
            return false;
        auto it = tl_cmd_states.find(cmd_native);
        if (it == tl_cmd_states.end())
        {
            log_msg("ch_cloudDensity dispatch (%ux%ux%u): no cmd descriptor state yet", gx, gy, gz);
            return false;
        }

        std::array<reshade::api::resource, 8> srv_slot_res{};
        std::vector<reshade::api::resource> tex2d_rain, tex3d_256;
        uint32_t cb_param = UINT32_MAX, cb0_slot = UINT32_MAX, cb1_slot = UINT32_MAX, cb2_slot = UINT32_MAX;
        CbBinding cb0_found{}, cb1_found{}, cb2_found{};

        auto inspect_srv = [&](const DescriptorEntry &e, uint32_t param, uint32_t k) {
            if (e.view_or_buf == 0)
                return;
            const auto vit = g_view_to_res.find(e.view_or_buf);
            if (vit == g_view_to_res.end())
                return;
            const auto rit = g_res_descs.find(vit->second);
            if (rit == g_res_descs.end())
                return;
            const auto &d = rit->second;
            const reshade::api::resource r = { vit->second };
            if (param == 1 && k < 8)
                srv_slot_res[k] = r;
            if (d.type == reshade::api::resource_type::texture_3d && d.texture.width == 256 &&
                d.texture.height == 256 && d.texture.depth_or_layers == 32 &&
                e.type != reshade::api::descriptor_type::unordered_access_view)
            {
                if (std::find(tex3d_256.begin(), tex3d_256.end(), r) == tex3d_256.end())
                    tex3d_256.push_back(r);
            }
            else if (d.type == reshade::api::resource_type::texture_2d && d.texture.width == 256 &&
                     d.texture.height == 256 &&
                     (d.texture.format == reshade::api::format::r16_float ||
                      d.texture.format == reshade::api::format::r32_float))
            {
                if (std::find(tex2d_rain.begin(), tex2d_rain.end(), r) == tex2d_rain.end())
                    tex2d_rain.push_back(r);
            }
        };

        for (const auto &[param, slot] : it->second.tables)
        {
            const auto hit = g_heap_slots.find(slot.heap);
            if (hit != g_heap_slots.end())
            {
                for (uint32_t k = 0; k < 64; ++k)
                {
                    const auto eit = hit->second.find(slot.offset + k);
                    if (eit != hit->second.end())
                        inspect_srv(eit->second, param, k);
                }
            }
            if (param == 2)
            {
                const std::lock_guard cblock(g_cb_mutex);
                const auto cbhit = g_cb_heap_slots.find(slot.heap);
                if (cbhit != g_cb_heap_slots.end())
                {
                    for (uint32_t k = 0; k < 16; ++k)
                    {
                        CbBinding b{};
                        if (!cbhit->second.get(slot.offset + k, b))
                            continue;
                        log_msg("ch_cloudDensity CB slot param=%u idx=%u buf=0x%llx off=%llu size=%llu", param, k,
                                static_cast<unsigned long long>(b.buf), static_cast<unsigned long long>(b.offset),
                                static_cast<unsigned long long>(b.size));
                        if (k == 0 && ((b.size >= 256 && b.size <= 16384) || b.size == UINT64_MAX))
                        {
                            cb_param = param;
                            cb0_slot = k;
                            cb0_found = b;
                        }
                        else if (k == 1 && (b.size >= 4608 || b.size == UINT64_MAX))
                        {
                            cb_param = param;
                            cb1_slot = k;
                            cb1_found = b;
                        }
                        else if (k == 2 && (b.size >= 128 || b.size == UINT64_MAX))
                        {
                            cb_param = param;
                            cb2_slot = k;
                            cb2_found = b;
                        }
                    }
                }
            }
        }

        log_msg("ch_cloudDensity dispatch (%ux%ux%u): tex3d_256=%zu tex2d_rain=%zu cb1=0x%llx cb2=0x%llx",
                gx, gy, gz, tex3d_256.size(), tex2d_rain.size(), static_cast<unsigned long long>(cb1_found.buf),
                static_cast<unsigned long long>(cb2_found.buf));

        if (tex3d_256.size() < 2)
            return false;

        // Prefer exact SRV t5/t6 and t2/t3 slots when present
        if (srv_slot_res[5].handle && srv_slot_res[6].handle &&
            g_res_descs[srv_slot_res[5].handle].texture.depth_or_layers == 32 &&
            g_res_descs[srv_slot_res[6].handle].texture.depth_or_layers == 32)
        {
            g_targets.cloud_maps[0] = srv_slot_res[5];
            g_targets.cloud_maps[1] = srv_slot_res[6];
        }
        else
        {
            g_targets.cloud_maps[0] = tex3d_256[0];
            g_targets.cloud_maps[1] = tex3d_256[1];
        }
        g_targets.cloud_fmt = g_res_descs[g_targets.cloud_maps[0].handle].texture.format;

        if (srv_slot_res[2].handle && srv_slot_res[3].handle &&
            g_res_descs[srv_slot_res[2].handle].texture.format == reshade::api::format::r16_float)
        {
            g_targets.rain_maps[0] = srv_slot_res[2];
            g_targets.rain_maps[1] = srv_slot_res[3];
        }
        else if (tex2d_rain.size() >= 2)
        {
            g_targets.rain_maps[0] = tex2d_rain[0];
            g_targets.rain_maps[1] = tex2d_rain[1];
        }
        if (g_targets.rain_maps[0].handle != 0)
            g_targets.rain_fmt = g_res_descs[g_targets.rain_maps[0].handle].texture.format;

        {
            const std::lock_guard cblock(g_cb_mutex);
            g_cb_table_param = cb_param;
            g_cb0_slot = cb0_slot;
            g_cb1_slot = cb1_slot;
            g_cb2_slot = cb2_slot;
            g_cb0_expected_size.store((cb0_found.size != 0 && cb0_found.size != UINT64_MAX) ? cb0_found.size : 0,
                                      std::memory_order_relaxed);
            g_cb1_expected_size.store((cb1_found.size != 0 && cb1_found.size != UINT64_MAX) ? cb1_found.size : 0,
                                      std::memory_order_relaxed);
            g_cb2_expected_size.store((cb2_found.size != 0 && cb2_found.size != UINT64_MAX) ? cb2_found.size : 0,
                                      std::memory_order_relaxed);
            g_last_cb0 = cb0_found;
            g_last_cb1 = cb1_found;
            g_last_cb2 = cb2_found;
            if (cb_param != UINT32_MAX)
            {
                const auto tit = it->second.tables.find(cb_param);
                if (tit != it->second.tables.end())
                    g_cmd_cb_table[cmd_native] = tit->second;
            }
            reshade::api::device *dev = cmd->get_device();
            if (cb1_found.buf)
                g_cb1_needs_barrier = (dev->get_resource_desc({ cb1_found.buf }).heap == reshade::api::memory_heap::default_);
            if (cb2_found.buf)
                g_cb2_needs_barrier = (dev->get_resource_desc({ cb2_found.buf }).heap == reshade::api::memory_heap::default_);
        }

        ensure_backup_textures(cmd->get_device());
        g_capture_done.store(true, std::memory_order_release);
        if (!pre_capture_pending())
            tl_cmd_states.clear();
        g_hook_active.store(session_on, std::memory_order_relaxed);
        update_tracking_cb();
        log_msg("captured weather maps cleanly: t5/t6 fmt=%u rain fmt=%u cb_param=%u (cb1=%u cb2=%u)",
                static_cast<unsigned>(g_targets.cloud_fmt), static_cast<unsigned>(g_targets.rain_fmt),
                cb_param, cb1_slot, cb2_slot);
    }

    reshade::api::device *dev = cmd->get_device();
    if (g_upload_buf.handle == 0 || g_upload_dev != dev)
        return false;

    if (g_session_reset_backup.exchange(false, std::memory_order_acq_rel))
    {
        g_backup_initialized = false;
        g_injected_active = false;
        g_uploaded_seq = 0;
        g_uploaded_lat = NAN;
        g_uploaded_lon = NAN;
        g_uploaded_cb = {};
        g_gpu_upload_pending = false;
        g_last_cb_read_ms = 0;
        g_logged_wait_provider = false;
    }

    thread_local uint64_t tl_cached_settings_ver = 0;
    thread_local cswx::WeatherSettings tl_cached_settings{};
    const uint64_t cur_settings_ver = g_settings_ver.load(std::memory_order_acquire);
    if (cur_settings_ver != tl_cached_settings_ver)
    {
        const std::lock_guard lock(g_state_mutex);
        tl_cached_settings = g_settings;
        tl_cached_settings_ver = cur_settings_ver;
    }
    const cswx::WeatherSettings &s = tl_cached_settings;
    g_hook_active.store(session_on, std::memory_order_relaxed);

    if (!session_on || !s.dynamic_clouds)
    {
        g_redirect_backups.store(false, std::memory_order_relaxed);
        if (g_injected_active && g_backup_initialized)
        {
            restore_backup_to_targets(cmd);
            g_injected_active = false;
            g_backup_initialized = false;
            g_uploaded_seq = 0;
            g_uploaded_lat = NAN;
            g_uploaded_lon = NAN;
            g_uploaded_cb = {};
            g_gpu_upload_pending = false;
            g_logged_wait_provider = false;
            log_msg("intent [restore]: restored default MSFS weather maps from GPU backup (%s)",
                    !session_on ? "Left Session" : "Dynamic Clouds OFF");
        }
        return false;
    }

    const ULONGLONG now_ms = GetTickCount64();
    CbBinding cb0{}, cb1{}, cb2{};
    resolve_live_cbs(cmd_native, g_cb1_slot, g_last_cb1, cb1, g_cb2_slot, g_last_cb2, cb2, g_cb0_slot, &g_last_cb0,
                     &cb0);
    // Neutralize MSFS airport METAR precipitation bubbles in ch_cloudDensity cb0 so all rain comes
    // cleanly from ClearStreamWX's live DWD ICON / NOAA GFS rain map.
    neutralize_metar_rain_bubbles(dev, cb0);

    // 1. Read live CB transform directly on CPU (0ms lag); cache only same-frame dual dispatches (< 2 ms).
    CbTransform live_cb{};
    uint64_t snap_seq = g_cb_snap_seq.load(std::memory_order_acquire);
    bool got_direct = false;
    const bool same_cb_bindings =
        (cb1.buf != 0 && cb2.buf != 0 && cb1.buf == g_last_read_cb1.buf && cb1.offset == g_last_read_cb1.offset &&
         cb2.buf == g_last_read_cb2.buf && cb2.offset == g_last_read_cb2.offset && g_last_read_cb.valid &&
         (now_ms - g_last_cb_read_ms) < 2ULL);
    if (same_cb_bindings)
    {
        live_cb = g_last_read_cb;
        got_direct = true;
    }
    else if (cb1.buf != 0 && cb2.buf != 0 && read_cb_transform_direct(dev, cb1, cb2, live_cb))
    {
        got_direct = true;
        g_last_cb_read_ms = now_ms;
        g_last_read_cb1 = cb1;
        g_last_read_cb2 = cb2;
        g_last_read_cb = live_cb;
        if (!g_logged_cb_mode)
        {
            g_logged_cb_mode = true;
            log_msg("CB read mode: direct CPU upload-heap map (0ms lag)");
        }
        double clat = NAN, clon = NAN;
        if (decode_cb_center(live_cb, clat, clon))
        {
            g_cb_lat.store(clat, std::memory_order_relaxed);
            g_cb_lon.store(clon, std::memory_order_relaxed);
        }
        {
            const std::lock_guard lock(g_transform_mutex);
            g_cb_snap = live_cb;
        }
        snap_seq = g_cb_snap_seq.fetch_add(1, std::memory_order_release) + 1;
    }
    else if (g_cb_readback.handle != 0)
    {
        if (g_cb_copy_pending && (now_ms - g_cb_copy_ms >= 100ULL))
        {
            void *rb = nullptr;
            if (dev->map_buffer_region(g_cb_readback, 0, kCbReadbackBytes, reshade::api::map_access::read_only, &rb) && rb)
            {
                const auto *src = static_cast<const uint8_t *>(rb);
                std::memcpy(live_cb.p0, src + 0, 16);
                std::memcpy(live_cb.p2, src + 32, 16);
                std::memcpy(live_cb.g110, src + 128 + 0, 16);
                std::memcpy(live_cb.g111, src + 128 + 16, 16);
                std::memcpy(live_cb.g112, src + 128 + 32, 16);
                std::memcpy(live_cb.g117, src + 128 + 112, 16);
                dev->unmap_buffer_region(g_cb_readback);
                live_cb.valid = true;
                if (!g_logged_cb_mode)
                {
                    g_logged_cb_mode = true;
                    log_msg("CB read mode: GPU readback fallback");
                }
                double clat = NAN, clon = NAN;
                if (decode_cb_center(live_cb, clat, clon))
                {
                    g_cb_lat.store(clat, std::memory_order_relaxed);
                    g_cb_lon.store(clon, std::memory_order_relaxed);
                }
                {
                    const std::lock_guard lock(g_transform_mutex);
                    g_cb_snap = live_cb;
                }
                snap_seq = g_cb_snap_seq.fetch_add(1, std::memory_order_release) + 1;
                wake_builder();
            }
            g_cb_copy_pending = false;
        }
        if (!g_cb_copy_pending && (g_cb_snap_seq.load(std::memory_order_relaxed) == 0 || (now_ms - g_cb_copy_ms >= 200ULL)))
        {
            if (cb1.buf != 0 && cb2.buf != 0)
            {
                if (g_cb2_needs_barrier)
                    cmd->barrier({ cb2.buf }, reshade::api::resource_usage::constant_buffer,
                                 reshade::api::resource_usage::copy_source);
                if (g_cb1_needs_barrier)
                    cmd->barrier({ cb1.buf }, reshade::api::resource_usage::constant_buffer,
                                 reshade::api::resource_usage::copy_source);
                cmd->copy_buffer_region({ cb2.buf }, cb2.offset, g_cb_readback, 0, 128);
                cmd->copy_buffer_region({ cb1.buf }, cb1.offset + 110u * 16u, g_cb_readback, 128, 128);
                if (g_cb2_needs_barrier)
                    cmd->barrier({ cb2.buf }, reshade::api::resource_usage::copy_source,
                                 reshade::api::resource_usage::constant_buffer);
                if (g_cb1_needs_barrier)
                    cmd->barrier({ cb1.buf }, reshade::api::resource_usage::copy_source,
                                 reshade::api::resource_usage::constant_buffer);
                g_cb_copy_pending = true;
                g_cb_copy_ms = now_ms;
            }
        }
        if (!live_cb.valid)
        {
            const std::lock_guard lock(g_transform_mutex);
            live_cb = g_cb_snap;
            snap_seq = g_cb_snap_seq.load(std::memory_order_acquire);
        }
    }

    const auto cloud_maps = g_targets.cloud_maps;
    const auto rain_maps = g_targets.rain_maps;
    const auto cloud_fmt = g_targets.cloud_fmt;
    const auto rain_fmt = g_targets.rain_fmt;

    double cb_lat = NAN, cb_lon = NAN;
    const bool have_center = decode_cb_center(live_cb, cb_lat, cb_lon);
    const uint64_t ready_seq = g_staging_ready_seq.load(std::memory_order_acquire);
    const char *sync_reason =
        have_center ? detect_transform_divergence(live_cb, g_uploaded_cb, cb_lat, cb_lon, g_uploaded_lat, g_uploaded_lon)
                    : nullptr;
    bool need_sync = have_center && (sync_reason != nullptr || ready_seq == 0);
    if (need_sync && !sync_reason)
        sync_reason = "first-staging";

    // 2. If no jump/rebase detected, try applying an already-staged background build after validating its transform.
    if (!need_sync)
    {
        if (ready_seq == 0)
            return false;
        if (!g_backup_initialized)
        {
            snapshot_targets_to_backup(cmd);
            log_msg("intent [snapshot]: captured stock MSFS weather maps to GPU backup (Dynamic Clouds ON)");
        }
        g_redirect_backups.store(true, std::memory_order_relaxed);

        if (ready_seq != g_uploaded_seq)
        {
            const std::lock_guard lock(g_staging_mutex);
            if (g_staging_cloud_fmt != cloud_fmt || g_staging_clouds.empty())
                return false;

            const char *stage_div =
                have_center
                    ? detect_transform_divergence(live_cb, g_staging_cb, cb_lat, cb_lon, g_staging_lat, g_staging_lon)
                    : nullptr;
            if (stage_div != nullptr)
            {
                log_msg("intent [reject-staging]: staged (%s) diverged from live CB (%.3f,%.3f vs staged %.3f,%.3f); "
                        "rebuilding synchronously",
                        stage_div, cb_lat, cb_lon, g_staging_lat, g_staging_lon);
                need_sync = true;
                sync_reason = "stale-staging";
            }
            else
            {
                void *mapped = nullptr;
                if (!dev->map_buffer_region(g_upload_buf, 0, kUploadTotalBytes, reshade::api::map_access::write_only,
                                            &mapped) ||
                    !mapped)
                    return false;

                uint8_t *dst = static_cast<uint8_t *>(mapped);
                std::memcpy(dst, g_staging_clouds.data(), g_staging_clouds.size());
                bool have_rain = false;
                if (!g_staging_rain.empty() && g_staging_rain_fmt == rain_fmt)
                {
                    std::memcpy(dst + kUploadCloudBytes, g_staging_rain.data(), g_staging_rain.size());
                    have_rain = true;
                }
                dev->unmap_buffer_region(g_upload_buf);
                g_uploaded_has_rain = have_rain;
                g_uploaded_lat = g_staging_lat;
                g_uploaded_lon = g_staging_lon;
                g_uploaded_cb = g_staging_cb;
                g_uploaded_seq = ready_seq;
                g_gpu_upload_pending = true;
                log_msg("intent [upload]: applied async staged seq=%llu for (%.3f,%.3f) (rain=%d)",
                        static_cast<unsigned long long>(ready_seq), g_uploaded_lat, g_uploaded_lon, have_rain ? 1 : 0);
            }
        }
    }

    // 3. On init, fast-slew/teleport, MSFS floating-origin rebase, or stale staging, rebuild synchronously for exact coords.
    if (need_sync)
    {
        const auto sync_t0 = std::chrono::steady_clock::now();
        double built_lat = NAN, built_lon = NAN;
        if (!generate_weather_staging(s, live_cb, cloud_fmt, rain_fmt, built_lat, built_lon, g_sync_grid_table,
                                      g_sync_clouds, g_sync_rain))
        {
            if (!g_logged_wait_provider)
            {
                g_logged_wait_provider = true;
                const char *prov = (s.provider == cswx::Provider::DwdIcon) ? "DWD ICON" : "NOAA GFS";
                log_msg("intent [wait]: %s grid not ready at (%.3f,%.3f); leaving stock weather untouched", prov, cb_lat,
                        cb_lon);
            }
            return false;
        }
        g_logged_wait_provider = false;
        const double sync_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sync_t0).count();

        if (!g_backup_initialized)
        {
            snapshot_targets_to_backup(cmd);
            log_msg("intent [snapshot]: captured stock MSFS weather maps to GPU backup (Dynamic Clouds ON)");
        }
        g_redirect_backups.store(true, std::memory_order_relaxed);

        void *mapped = nullptr;
        if (!dev->map_buffer_region(g_upload_buf, 0, kUploadTotalBytes, reshade::api::map_access::write_only, &mapped) ||
            !mapped)
            return false;

        uint8_t *dst = static_cast<uint8_t *>(mapped);
        std::memcpy(dst, g_sync_clouds.data(), g_sync_clouds.size());
        bool have_rain = false;
        if (!g_sync_rain.empty())
        {
            std::memcpy(dst + kUploadCloudBytes, g_sync_rain.data(), g_sync_rain.size());
            have_rain = true;
        }
        dev->unmap_buffer_region(g_upload_buf);

        uint64_t new_seq = 0;
        {
            const std::lock_guard lock(g_staging_mutex);
            g_staging_clouds.swap(g_sync_clouds);
            g_staging_rain.swap(g_sync_rain);
            g_staging_cloud_fmt = cloud_fmt;
            g_staging_rain_fmt = rain_fmt;
            g_staging_lat = built_lat;
            g_staging_lon = built_lon;
            g_staging_cb = live_cb;
            g_staging_cb_seq = snap_seq;
            new_seq = g_staging_ready_seq.fetch_add(1, std::memory_order_release) + 1;
        }
        double cur_u = 0.0, cur_v = 0.0, prev_u = 0.0, prev_v = 0.0;
        compute_uv_cam(live_cb, cur_u, cur_v);
        if (g_uploaded_cb.valid)
            compute_uv_cam(g_uploaded_cb, prev_u, prev_v);
        log_msg("intent [sync-rebuild]: reason=%s cb=(%.3f,%.3f) u=(%.4f,%.4f) prev=(%.3f,%.3f u=%.4f,%.4f) "
                "built=%.1f ms (seq=%llu, rain=%d)",
                sync_reason ? sync_reason : "sync", built_lat, built_lon, cur_u, cur_v, g_uploaded_lat, g_uploaded_lon,
                prev_u, prev_v, sync_ms, static_cast<unsigned long long>(new_seq), have_rain ? 1 : 0);

        g_uploaded_has_rain = have_rain;
        g_uploaded_lat = built_lat;
        g_uploaded_lon = built_lon;
        g_uploaded_cb = live_cb;
        g_uploaded_seq = new_seq;
        g_gpu_upload_pending = true;
    }

    if (g_gpu_upload_pending || !g_injected_active)
    {
        tl_in_own_copy = true;
        for (auto tex : cloud_maps)
        {
            if (tex.handle == 0)
                continue;
            cmd->barrier(tex, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_dest);
            cmd->copy_buffer_to_texture(g_upload_buf, 0, 256, 256, tex, 0);
            cmd->barrier(tex, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::shader_resource);
        }
        if (g_uploaded_has_rain)
        {
            for (auto tex : rain_maps)
            {
                if (tex.handle == 0)
                    continue;
                cmd->barrier(tex, reshade::api::resource_usage::shader_resource, reshade::api::resource_usage::copy_dest);
                cmd->copy_buffer_to_texture(g_upload_buf, kUploadCloudBytes, 256, 256, tex, 0);
                cmd->barrier(tex, reshade::api::resource_usage::copy_dest, reshade::api::resource_usage::shader_resource);
            }
        }
        tl_in_own_copy = false;
        g_gpu_upload_pending = false;
        g_injected_active = true;
    }

    if (!g_logged_target)
    {
        g_logged_target = true;
        log_msg("uploaded weather maps to GPU (seq=%llu, rain=%d, direct_cb=%d)",
                static_cast<unsigned long long>(g_uploaded_seq), g_uploaded_has_rain ? 1 : 0, got_direct ? 1 : 0);
    }
    return false;
}
} // namespace

extern "C" __declspec(dllexport) const char *NAME = "ClearStream WX v0.5.1";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
    "Standalone NOAA GFS and DWD ICON Live Weather injector for MSFS 2024 (v0.5.1 beta)";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        if (!reshade::register_addon(hModule))
            return FALSE;

        g_addon_mutex = CreateMutexW(nullptr, FALSE, L"Local\\ClearStreamWX_AddonLoaded");
        reset_log();
        g_ipc.open();
        g_grid_ipc.open(cswx::kGridIpcMappingName, cswx::kMaxGridTableBytes);
        g_route_ipc.open(cswx::kRouteIpcMappingName);
        {
            const std::lock_guard lock(g_state_mutex);
            g_settings = cswx::load_settings_ini();
            g_ipc.write_settings(g_settings, 1);
            g_last_seq = 1;
            g_dyn_enabled.store(g_settings.dynamic_clouds, std::memory_order_relaxed);
        }
        log_msg("ClearStream WX v0.5.1 loaded");

        auto provider_log = [](const std::string &m) {
            log_msg("%s", m.c_str());
            {
                const std::lock_guard lock(g_state_mutex);
                g_provider_status = m;
            }
            wake_builder();
        };
        noaa_gfs::start(provider_log);
        dwd_icon::start(provider_log);
        g_stop_threads.store(false, std::memory_order_relaxed);
        g_sim_thread = std::thread(sim_worker);
        g_build_thread = std::thread(build_worker);

        reshade::register_event<reshade::addon_event::init_device>(on_init_device);
        reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
        reshade::register_event<reshade::addon_event::init_pipeline>(on_init_pipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(on_destroy_pipeline);
        reshade::register_event<reshade::addon_event::destroy_resource>(on_destroy_resource);
        reshade::register_event<reshade::addon_event::init_resource_view>(on_init_resource_view);
        reshade::register_event<reshade::addon_event::destroy_resource_view>(on_destroy_resource_view);
        reshade::register_event<reshade::addon_event::update_descriptor_tables>(on_update_descriptor_tables);
        reshade::register_event<reshade::addon_event::copy_descriptor_tables>(on_copy_descriptor_tables);
        reshade::register_event<reshade::addon_event::bind_pipeline>(on_bind_pipeline);
        reshade::register_event<reshade::addon_event::bind_descriptor_tables>(on_bind_descriptor_tables);
        reshade::register_event<reshade::addon_event::reset_command_list>(on_reset_command_list);
        reshade::register_event<reshade::addon_event::execute_command_list>(on_execute_command_list);
        reshade::register_event<reshade::addon_event::copy_buffer_to_texture>(on_copy_buffer_to_texture);
        reshade::register_event<reshade::addon_event::copy_texture_region>(on_copy_texture_region);
        reshade::register_event<reshade::addon_event::copy_resource>(on_copy_resource);
        reshade::register_event<reshade::addon_event::dispatch>(on_dispatch);
        reshade::register_event<reshade::addon_event::draw>(on_draw);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        g_stop_threads.store(true, std::memory_order_relaxed);
        wake_builder();
        noaa_gfs::stop();
        dwd_icon::stop();
        if (g_sim_thread.joinable())
            g_sim_thread.detach();
        if (g_build_thread.joinable())
            g_build_thread.detach();
        reshade::unregister_addon(hModule);
        g_ipc.close();
        g_grid_ipc.close();
        g_route_ipc.close();
        if (g_addon_mutex)
        {
            CloseHandle(g_addon_mutex);
            g_addon_mutex = nullptr;
        }
        if (g_log_file)
        {
            fclose(g_log_file);
            g_log_file = nullptr;
        }
    }
    return TRUE;
}
