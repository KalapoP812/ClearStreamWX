#include "map_wx.h"
#include "settings_store.h"
#include "weather_grid.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <winhttp.h>

#include "WebView2.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
constexpr UINT kTimerId = 1;
constexpr UINT kMsgSimBriefDone = WM_APP + 101;
constexpr UINT kMsgMapWxUpdated = WM_APP + 102;
constexpr UINT kMsgUpdateDone = WM_APP + 103;
constexpr char kAppVersion[] = "0.5.1";
constexpr WORD kAppIconId = 101;
constexpr wchar_t kWndClass[] = L"ClearStreamWXWebViewClass";

cswx::IpcChannel g_ipc;
cswx::WeatherSettings g_settings;
uint32_t g_last_seq = 0;

HWND g_hwnd = nullptr;
ICoreWebView2Environment *g_wv_env = nullptr;
ICoreWebView2Controller *g_controller = nullptr;
ICoreWebView2 *g_webview = nullptr;
bool g_ui_ready = false;
bool g_wv_initializing = false;
ULONGLONG g_wv_nav_start_ms = 0;
int g_wv_retry_count = 0;
constexpr int kMaxWvRetries = 6;
constexpr UINT kRetryTimerId = 2;

std::mutex g_sb_mutex;
std::string g_sb_result_json;
bool g_sb_ok = false;
std::string g_sb_err;
std::atomic<bool> g_sb_fetching{false};

std::mutex g_upd_mutex;
std::string g_upd_json;
std::string g_upd_err;
bool g_upd_ok = false;
bool g_upd_manual = false;
bool g_upd_has_update = false;
std::atomic<bool> g_upd_fetching{false};

std::mutex g_vp_mutex;
map_wx::ViewportRequest g_last_vp_req{};
bool g_has_vp_req = false;
uint64_t g_last_sent_map_ver = 0;
std::vector<float> g_route_lats;
std::vector<float> g_route_lons;
uint64_t g_last_sent_route_ver = 0;

std::wstring utf8_to_wide(const std::string &s)
{
    if (s.empty())
        return L"";
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(const std::wstring &w)
{
    if (w.empty())
        return "";
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string json_escape(const std::string &in)
{
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in)
    {
        switch (c)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

std::string base64_encode(const uint8_t *data, size_t len)
{
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len)
    {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8) |
                           static_cast<uint32_t>(data[i + 2]);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back(kB64[v & 63]);
        i += 3;
    }
    const size_t rem = len - i;
    if (rem == 1)
    {
        const uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back('=');
        out.push_back('=');
    }
    else if (rem == 2)
    {
        const uint32_t v = (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back('=');
    }
    return out;
}

void post_json_to_ui(const std::string &json)
{
    if (!g_webview || !g_ui_ready)
        return;
    const std::wstring w = utf8_to_wide(json);
    g_webview->PostWebMessageAsJson(w.c_str());
}

bool json_find_key_pos(const std::string &js, const char *key, size_t &val_pos)
{
    const std::string pat = std::string("\"") + key + "\"";
    size_t pos = 0;
    while ((pos = js.find(pat, pos)) != std::string::npos)
    {
        size_t colon = pos + pat.size();
        while (colon < js.size() && std::isspace(static_cast<unsigned char>(js[colon])))
            ++colon;
        if (colon < js.size() && js[colon] == ':')
        {
            val_pos = colon + 1;
            while (val_pos < js.size() && std::isspace(static_cast<unsigned char>(js[val_pos])))
                ++val_pos;
            return val_pos < js.size();
        }
        pos += pat.size();
    }
    return false;
}

bool json_get_string(const std::string &js, const char *key, std::string &out)
{
    size_t p = 0;
    if (!json_find_key_pos(js, key, p) || js[p] != '"')
        return false;
    ++p;
    out.clear();
    while (p < js.size())
    {
        char c = js[p++];
        if (c == '"')
            return true;
        if (c == '\\' && p < js.size())
        {
            char esc = js[p++];
            switch (esc)
            {
            case '"':
            case '\\':
            case '/':
                out.push_back(esc);
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            default:
                out.push_back(esc);
                break;
            }
        }
        else
        {
            out.push_back(c);
        }
    }
    return false;
}

bool json_get_bool(const std::string &js, const char *key, bool &out)
{
    size_t p = 0;
    if (!json_find_key_pos(js, key, p))
        return false;
    if (js.compare(p, 4, "true") == 0 || js[p] == '1')
    {
        out = true;
        return true;
    }
    if (js.compare(p, 5, "false") == 0 || js[p] == '0')
    {
        out = false;
        return true;
    }
    return false;
}

bool json_get_double(const std::string &js, const char *key, double &out)
{
    size_t p = 0;
    if (!json_find_key_pos(js, key, p))
        return false;
    char *endp = nullptr;
    const double v = std::strtod(js.c_str() + p, &endp);
    if (endp == js.c_str() + p)
        return false;
    out = v;
    return true;
}

bool json_get_float_array(const std::string &js, const char *key, std::vector<float> &out)
{
    out.clear();
    size_t p = 0;
    if (!json_find_key_pos(js, key, p) || js[p] != '[')
        return false;
    ++p;
    const char *cur = js.c_str() + p;
    while (*cur)
    {
        while (*cur && (std::isspace(static_cast<unsigned char>(*cur)) || *cur == ','))
            ++cur;
        if (*cur == ']')
            return true;
        char *endp = nullptr;
        const float v = std::strtof(cur, &endp);
        if (endp == cur)
            return false;
        out.push_back(v);
        cur = endp;
    }
    return false;
}

std::filesystem::path simbrief_cache_path()
{
    return cswx::data_dir() / "simbrief_cache.json";
}

std::filesystem::path presets_path()
{
    return cswx::data_dir() / "presets.json";
}

void push_saved_presets_to_ui()
{
    std::ifstream in(presets_path(), std::ios::binary);
    if (!in.is_open())
        return;
    const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!raw.empty())
        post_json_to_ui("{\"type\":\"presets_loaded\",\"json\":\"" + json_escape(raw) + "\"}");
}

bool winhttp_get_utf8(const std::wstring &host, const std::wstring &path, std::string &out_body, std::string &out_err,
                      const wchar_t *extra_headers = nullptr)
{
    out_body.clear();
    out_err.clear();
    HINTERNET hSess = WinHttpOpen(L"ClearStreamWX/0.5.1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess)
    {
        out_err = "WinHttpOpen failed";
        return false;
    }
    WinHttpSetTimeouts(hSess, 5000, 10000, 10000, 15000);
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn)
    {
        WinHttpCloseHandle(hSess);
        out_err = "WinHttpConnect failed";
        return false;
    }
    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq)
    {
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSess);
        out_err = "WinHttpOpenRequest failed";
        return false;
    }
    bool ok = false;
    const wchar_t *hdrs = extra_headers ? extra_headers : WINHTTP_NO_ADDITIONAL_HEADERS;
    const DWORD hdr_len = extra_headers ? static_cast<DWORD>(-1L) : 0;
    if (WinHttpSendRequest(hReq, hdrs, hdr_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr))
    {
        DWORD status = 0, ssz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &ssz, WINHTTP_NO_HEADER_INDEX);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0)
        {
            const size_t cur = out_body.size();
            out_body.resize(cur + avail);
            DWORD read_bytes = 0;
            if (!WinHttpReadData(hReq, out_body.data() + cur, avail, &read_bytes))
                break;
            out_body.resize(cur + read_bytes);
            if (out_body.size() > 8u * 1024u * 1024u)
                break;
        }
        if (status == 200 && !out_body.empty())
            ok = true;
        else
            out_err = "HTTP " + std::to_string(status);
    }
    else
    {
        out_err = "Network request failed (" + std::to_string(GetLastError()) + ")";
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return ok;
}

std::string url_encode(const std::string &s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s)
    {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else
        {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

void start_simbrief_fetch(std::string user_or_id)
{
    if (g_sb_fetching.exchange(true))
        return;
    std::thread([user_or_id = std::move(user_or_id)]() {
        std::string trimmed = user_or_id;
        const size_t a = trimmed.find_first_not_of(" \t\r\n");
        const size_t b = trimmed.find_last_not_of(" \t\r\n");
        trimmed = (a == std::string::npos) ? std::string() : trimmed.substr(a, b - a + 1);

        bool all_digits = !trimmed.empty();
        for (unsigned char c : trimmed)
        {
            if (!std::isdigit(c))
            {
                all_digits = false;
                break;
            }
        }
        std::string body, err;
        bool ok = false;
        if (trimmed.empty())
        {
            err = "Enter a SimBrief username or Pilot ID first";
        }
        else
        {
            const std::string param = all_digits ? ("userid=" + trimmed) : ("username=" + url_encode(trimmed));
            const std::wstring path = utf8_to_wide("/api/xml.fetcher.php?" + param + "&json=v2");
            ok = winhttp_get_utf8(L"www.simbrief.com", path, body, err);
            if (ok && body.find("\"fetch\"") == std::string::npos && body.find("\"origin\"") == std::string::npos)
            {
                ok = false;
                err = "Invalid SimBrief response";
            }
            if (ok)
            {
                std::ofstream out(simbrief_cache_path(), std::ios::binary | std::ios::trunc);
                if (out.is_open())
                    out.write(body.data(), static_cast<std::streamsize>(body.size()));
            }
        }
        {
            const std::lock_guard lock(g_sb_mutex);
            g_sb_ok = ok;
            g_sb_result_json = ok ? std::move(body) : std::string();
            g_sb_err = std::move(err);
        }
        g_sb_fetching.store(false);
        if (g_hwnd)
            PostMessageW(g_hwnd, kMsgSimBriefDone, 0, 0);
    }).detach();
}

void push_cached_simbrief_to_ui()
{
    std::ifstream in(simbrief_cache_path(), std::ios::binary);
    if (!in.is_open())
        return;
    std::string cached((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!cached.empty() && cached.front() == '{')
        post_json_to_ui("{\"type\":\"simbrief\",\"ok\":true,\"cached\":true,\"payload\":" + cached + "}");
}

std::array<int, 3> parse_semver(const std::string &tag)
{
    size_t i = 0;
    while (i < tag.size() && (tag[i] == 'v' || tag[i] == 'V' || std::isspace(static_cast<unsigned char>(tag[i]))))
        ++i;
    std::array<int, 3> parts = { 0, 0, 0 };
    int idx = 0;
    while (i < tag.size() && idx < 3)
    {
        if (!std::isdigit(static_cast<unsigned char>(tag[i])))
            break;
        int val = 0;
        while (i < tag.size() && std::isdigit(static_cast<unsigned char>(tag[i])))
        {
            val = std::min(99999, val * 10 + (tag[i] - '0'));
            ++i;
        }
        parts[idx++] = val;
        if (i < tag.size() && tag[i] == '.')
            ++i;
        else
            break;
    }
    return parts;
}

bool is_newer_version(const std::string &remote_tag, const std::string &local_ver)
{
    const auto r = parse_semver(remote_tag);
    const auto l = parse_semver(local_ver);
    for (size_t i = 0; i < 3; ++i)
    {
        if (r[i] != l[i])
            return r[i] > l[i];
    }
    return false;
}

void start_update_check(bool manual)
{
    if (g_upd_fetching.exchange(true))
        return;
    std::thread([manual]() {
        std::string body, err;
        bool ok = winhttp_get_utf8(L"api.github.com", L"/repos/KalapoP812/ClearStreamWX/releases/latest", body, err,
                                   L"Accept: application/vnd.github+json\r\n");
        bool has_upd = false;
        if (ok)
        {
            std::string tag;
            if (body.empty() || body.front() != '{' || !json_get_string(body, "tag_name", tag) || tag.empty())
            {
                ok = false;
                err = "Invalid GitHub release response";
            }
            else
            {
                has_upd = is_newer_version(tag, kAppVersion);
            }
        }
        {
            const std::lock_guard lock(g_upd_mutex);
            g_upd_ok = ok;
            g_upd_manual = manual;
            g_upd_has_update = has_upd;
            g_upd_json = ok ? std::move(body) : std::string();
            g_upd_err = std::move(err);
        }
        g_upd_fetching.store(false);
        if (g_hwnd)
            PostMessageW(g_hwnd, kMsgUpdateDone, 0, 0);
    }).detach();
}

std::string build_telemetry_json(const cswx::SharedState *st, bool include_settings)
{
    const bool sim_conn = st && st->sim_connected != 0;
    const bool sess_act = st && st->session_active != 0;
    const bool hook_act = st && st->hook_active != 0;
    const bool fetching = st && st->data_fetching != 0;
    const bool ready = st && st->data_ready != 0;
    const double lat = (st && std::isfinite(st->plane_lat)) ? st->plane_lat : NAN;
    const double lon = (st && std::isfinite(st->plane_lon)) ? st->plane_lon : NAN;
    const double alt = (st && std::isfinite(st->plane_alt_ft)) ? st->plane_alt_ft : NAN;
    const double gs = (st && std::isfinite(st->plane_gs_kt)) ? st->plane_gs_kt : NAN;
    const double hdg = (st && std::isfinite(st->plane_hdg_deg)) ? st->plane_hdg_deg : NAN;
    const int64_t utc_s = st ? st->sim_utc_s : -1;
    const uint32_t gn = st ? st->active_grid_n : 0;
    const float water = st ? st->water_mm : 0.0f;
    const float wet_cb = st ? st->shader_wetness : 0.0f;
    const std::string status_str = st ? std::string(st->status_text) : std::string("Waiting for MSFS 2024...");
    const auto mstat = map_wx::status();

    auto num_or_null = [](double v, const char *fmt) -> std::string {
        if (!std::isfinite(v))
            return "null";
        char buf[64];
        std::snprintf(buf, sizeof(buf), fmt, v);
        return buf;
    };

    char hdr[1200];
    std::snprintf(
        hdr, sizeof(hdr),
        "{\"type\":\"telemetry\",\"sim_connected\":%s,\"session_active\":%s,\"hook_active\":%s,"
        "\"data_fetching\":%s,\"data_ready\":%s,\"active_grid_n\":%u,"
        "\"map_fetching\":%s,\"map_ready\":%s,\"map_label\":\"%s\","
        "\"plane_lat\":%s,\"plane_lon\":%s,\"plane_alt_ft\":%s,\"plane_gs_kt\":%s,\"plane_hdg_deg\":%s,"
        "\"sim_utc_s\":%lld,\"water_mm\":%.3f,\"shader_wetness\":%.3f,\"status_text\":\"%s\"",
        sim_conn ? "true" : "false", sess_act ? "true" : "false", hook_act ? "true" : "false",
        fetching ? "true" : "false", ready ? "true" : "false", gn,
        mstat.fetching ? "true" : "false", mstat.ready ? "true" : "false", json_escape(mstat.label).c_str(),
        num_or_null(lat, "%.6f").c_str(), num_or_null(lon, "%.6f").c_str(),
        num_or_null(alt, "%.1f").c_str(), num_or_null(gs, "%.1f").c_str(),
        num_or_null(hdg, "%.1f").c_str(), static_cast<long long>(utc_s), water, wet_cb,
        json_escape(status_str).c_str());

    std::string out = hdr;
    if (include_settings)
    {
        char sbuf[1536];
        std::snprintf(
            sbuf, sizeof(sbuf),
            ",\"settings\":{\"dynamic_clouds\":%s,\"provider\":%u,\"icon_eu\":%s,\"inject_snow\":%s,"
            "\"persistent_wetness\":%s,\"inject_fog\":%s,\"inject_atmosphere\":%s,"
            "\"night_fog_mode\":%u,\"aerosol_mode\":%u,\"twilight_darken\":%.3f,\"sky_clarity\":%.3f,"
            "\"ozone_strength\":%.3f,\"haze_density\":%.3f,\"sun_glare\":%.3f,\"moon_brightness\":%.3f,"
            "\"historical\":%s,\"scatter\":%.3f,\"cell_blend\":%.3f,"
            "\"grid_smooth\":%.3f,\"cloud_structure\":%.3f,\"vert_bleed\":%.3f,\"map_smooth\":%.3f,"
            "\"map_layer_precip\":%s,\"map_layer_clouds\":%s,\"map_layer_snow\":%s,\"map_cloud_band\":%u,"
            "\"simbrief_user\":\"%s\"}",
            g_settings.dynamic_clouds ? "true" : "false", static_cast<unsigned>(g_settings.provider),
            g_settings.icon_eu ? "true" : "false", g_settings.inject_snow ? "true" : "false",
            g_settings.persistent_wetness ? "true" : "false", g_settings.inject_fog ? "true" : "false",
            g_settings.inject_atmosphere ? "true" : "false",
            static_cast<unsigned>(g_settings.night_fog_mode), static_cast<unsigned>(std::min(g_settings.aerosol_mode, 3u)),
            g_settings.twilight_darken, g_settings.sky_clarity, g_settings.ozone_strength, g_settings.haze_density,
            g_settings.sun_glare, g_settings.moon_brightness,
            g_settings.historical ? "true" : "false",
            g_settings.scatter, g_settings.cell_blend, g_settings.grid_smooth, g_settings.cloud_structure,
            g_settings.vert_bleed, g_settings.map_smooth,
            g_settings.map_layer_precip ? "true" : "false", g_settings.map_layer_clouds ? "true" : "false",
            g_settings.map_layer_snow ? "true" : "false", static_cast<unsigned>(std::min(g_settings.map_cloud_band, 3u)),
            json_escape(g_settings.simbrief_user).c_str());
        out += sbuf;
    }
    out += "}";
    return out;
}

void push_viewport_wx(bool force)
{
    map_wx::ViewportRequest req{};
    {
        const std::lock_guard lk(g_vp_mutex);
        if (!g_has_vp_req)
            return;
        req = g_last_vp_req;
    }
    const uint64_t ver = map_wx::data_version();
    if (!force && ver == g_last_sent_map_ver)
        return;
    std::vector<uint8_t> bin;
    if (!map_wx::sample_viewport(req, bin))
        return;
    g_last_sent_map_ver = ver;
    post_json_to_ui("{\"type\":\"map_wx\",\"b64\":\"" + base64_encode(bin.data(), bin.size()) + "\"}");
}

void push_route_wx(bool force)
{
    std::vector<float> lats, lons;
    {
        const std::lock_guard lk(g_vp_mutex);
        if (g_route_lats.empty() || g_route_lats.size() != g_route_lons.size())
            return;
        lats = g_route_lats;
        lons = g_route_lons;
    }
    const uint64_t ver = map_wx::data_version();
    if (!force && ver == g_last_sent_route_ver)
        return;
    std::vector<float> cols;
    const bool ok = map_wx::sample_route(lats.data(), lons.data(), lats.size(),
                                         static_cast<int>(g_settings.provider), g_settings.icon_eu, cols);
    if (!ok)
        return;
    g_last_sent_route_ver = ver;
    const std::string b64 = base64_encode(reinterpret_cast<const uint8_t *>(cols.data()), cols.size() * sizeof(float));
    char hdr[160];
    std::snprintf(hdr, sizeof(hdr), "{\"type\":\"route_wx\",\"valid\":true,\"count\":%zu,\"cols_b64\":\"", lats.size());
    post_json_to_ui(std::string(hdr) + b64 + "\"}");
}

void sync_map_wx_config()
{
    const auto *st = g_ipc.ptr();
    const int64_t utc_s = (g_settings.historical && st && st->sim_utc_s > 0) ? st->sim_utc_s : -1;
    double flat = 47.0, flon = 10.0, fzoom = 5.0;
    {
        const std::lock_guard lk(g_vp_mutex);
        if (g_has_vp_req)
        {
            flat = 0.5 * (g_last_vp_req.south + g_last_vp_req.north);
            flon = 0.5 * (g_last_vp_req.west + g_last_vp_req.east);
            fzoom = g_last_vp_req.zoom;
        }
    }
    map_wx::set_config(static_cast<int>(g_settings.provider), g_settings.icon_eu, utc_s, flat, flon, fzoom);
}

void handle_ui_message(const std::string &msg)
{
    std::string cmd;
    if (!json_get_string(msg, "cmd", cmd))
        return;

    if (cmd == "ready")
    {
        g_ui_ready = true;
        g_wv_retry_count = 0;
        if (g_hwnd)
            KillTimer(g_hwnd, kRetryTimerId);
        if (auto *st = g_ipc.ptr())
        {
            st->ui_heartbeat_ms = GetTickCount64();
            g_last_seq = st->settings_seq;
            const std::string saved_sb = g_settings.simbrief_user;
            g_settings = g_ipc.read_settings();
            if (g_settings.simbrief_user.empty() && !saved_sb.empty())
            {
                g_settings.simbrief_user = saved_sb;
                g_ipc.write_settings(g_settings);
                g_last_seq = st->settings_seq;
            }
            post_json_to_ui(build_telemetry_json(st, true));
        }
        else
        {
            post_json_to_ui(build_telemetry_json(nullptr, true));
        }
        push_cached_simbrief_to_ui();
        push_saved_presets_to_ui();
        if (!g_settings.simbrief_user.empty())
            start_simbrief_fetch(g_settings.simbrief_user);
        push_viewport_wx(true);
        push_route_wx(true);
        start_update_check(false);
    }
    else if (cmd == "set_settings")
    {
        bool bval = false;
        double dval = 0.0;
        std::string sval;
        if (json_get_bool(msg, "dynamic_clouds", bval))
            g_settings.dynamic_clouds = bval;
        if (json_get_double(msg, "provider", dval))
            g_settings.provider = (dval >= 0.5) ? cswx::Provider::DwdIcon : cswx::Provider::NoaaGfs;
        if (json_get_bool(msg, "icon_eu", bval))
            g_settings.icon_eu = bval;
        if (json_get_bool(msg, "inject_snow", bval))
            g_settings.inject_snow = bval;
        if (json_get_bool(msg, "persistent_wetness", bval))
            g_settings.persistent_wetness = bval;
        if (json_get_bool(msg, "inject_fog", bval))
            g_settings.inject_fog = bval;
        if (json_get_bool(msg, "inject_atmosphere", bval))
            g_settings.inject_atmosphere = bval;
        if (json_get_double(msg, "night_fog_mode", dval))
            g_settings.night_fog_mode = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(dval)), 0, 2));
        if (json_get_double(msg, "aerosol_mode", dval))
            g_settings.aerosol_mode = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(dval)), 0, 3));
        if (json_get_double(msg, "twilight_darken", dval))
            g_settings.twilight_darken = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "sky_clarity", dval))
            g_settings.sky_clarity = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "ozone_strength", dval))
            g_settings.ozone_strength = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "haze_density", dval))
            g_settings.haze_density = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "sun_glare", dval))
            g_settings.sun_glare = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "moon_brightness", dval))
            g_settings.moon_brightness = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_bool(msg, "historical", bval))
            g_settings.historical = bval;
        if (json_get_double(msg, "scatter", dval))
            g_settings.scatter = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "cell_blend", dval))
            g_settings.cell_blend = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "grid_smooth", dval))
            g_settings.grid_smooth = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "cloud_structure", dval))
            g_settings.cloud_structure = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "vert_bleed", dval))
            g_settings.vert_bleed = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_double(msg, "map_smooth", dval))
            g_settings.map_smooth = std::clamp(static_cast<float>(dval), 0.0f, 1.0f);
        if (json_get_bool(msg, "map_layer_precip", bval))
            g_settings.map_layer_precip = bval;
        if (json_get_bool(msg, "map_layer_clouds", bval))
            g_settings.map_layer_clouds = bval;
        if (json_get_bool(msg, "map_layer_snow", bval))
            g_settings.map_layer_snow = bval;
        if (json_get_double(msg, "map_cloud_band", dval))
            g_settings.map_cloud_band = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(dval)), 0, 3));
        if (json_get_string(msg, "simbrief_user", sval))
            g_settings.simbrief_user = sval.substr(0, 63);

        cswx::save_settings_ini(g_settings);
        g_ipc.write_settings(g_settings);
        if (auto *st = g_ipc.ptr())
        {
            g_last_seq = st->settings_seq;
            post_json_to_ui(build_telemetry_json(st, true));
        }
        sync_map_wx_config();
        {
            const std::lock_guard lk(g_vp_mutex);
            g_last_vp_req.provider = static_cast<int>(g_settings.provider);
            g_last_vp_req.icon_eu = g_settings.icon_eu;
        }
        push_viewport_wx(true);
        push_route_wx(true);
    }
    else if (cmd == "request_map_wx")
    {
        double w = -180, s = -85, e = 180, n = 85, z = 2.0;
        json_get_double(msg, "west", w);
        json_get_double(msg, "south", s);
        json_get_double(msg, "east", e);
        json_get_double(msg, "north", n);
        json_get_double(msg, "zoom", z);
        {
            const std::lock_guard lk(g_vp_mutex);
            g_last_vp_req.west = w;
            g_last_vp_req.south = s;
            g_last_vp_req.east = e;
            g_last_vp_req.north = n;
            g_last_vp_req.zoom = z;
            g_last_vp_req.provider = static_cast<int>(g_settings.provider);
            g_last_vp_req.icon_eu = g_settings.icon_eu;
            g_has_vp_req = true;
        }
        sync_map_wx_config();
        push_viewport_wx(true);
    }
    else if (cmd == "request_route")
    {
        std::vector<float> lats, lons;
        if (json_get_float_array(msg, "lats", lats) && json_get_float_array(msg, "lons", lons) && !lats.empty() &&
            lats.size() == lons.size())
        {
            {
                const std::lock_guard lk(g_vp_mutex);
                g_route_lats = std::move(lats);
                g_route_lons = std::move(lons);
            }
            push_route_wx(true);
        }
    }
    else if (cmd == "fetch_simbrief")
    {
        std::string user;
        if (json_get_string(msg, "user", user))
        {
            g_settings.simbrief_user = user.substr(0, 63);
            cswx::save_settings_ini(g_settings);
            g_ipc.write_settings(g_settings);
            if (auto *st = g_ipc.ptr())
            {
                g_last_seq = st->settings_seq;
                post_json_to_ui(build_telemetry_json(st, true));
            }
            else
            {
                post_json_to_ui(build_telemetry_json(nullptr, true));
            }
        }
        start_simbrief_fetch(g_settings.simbrief_user);
    }
    else if (cmd == "clear_simbrief")
    {
        std::error_code ec;
        std::filesystem::remove(simbrief_cache_path(), ec);
    }
    else if (cmd == "save_presets")
    {
        std::string payload;
        if (json_get_string(msg, "json", payload))
        {
            std::ofstream out(presets_path(), std::ios::binary | std::ios::trunc);
            if (out.is_open())
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }
    }
    else if (cmd == "export_preset")
    {
        std::string name = "ClearStreamWX_Preset";
        std::string payload;
        json_get_string(msg, "name", name);
        if (json_get_string(msg, "json", payload))
        {
            std::string safe;
            for (char c : name)
            {
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == ' ')
                    safe.push_back(c);
            }
            if (safe.empty())
                safe = "ClearStreamWX_Preset";
            wchar_t file_buf[MAX_PATH] = {};
            const std::wstring def_name = utf8_to_wide(safe + ".json");
            wcsncpy_s(file_buf, def_name.c_str(), _TRUNCATE);

            OPENFILENAMEW ofn = {};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner = g_hwnd;
            ofn.lpstrFilter = L"ClearStream WX Preset (*.json)\0*.json\0All Files (*.*)\0*.*\0";
            ofn.lpstrFile = file_buf;
            ofn.nMaxFile = MAX_PATH;
            ofn.lpstrDefExt = L"json";
            ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetSaveFileNameW(&ofn))
            {
                std::ofstream out(std::filesystem::path(file_buf), std::ios::binary | std::ios::trunc);
                if (out.is_open())
                {
                    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
                    const std::string fname = std::filesystem::path(file_buf).filename().string();
                    post_json_to_ui("{\"type\":\"preset_io\",\"ok\":true,\"action\":\"export\",\"file\":\"" +
                                    json_escape(fname) + "\"}");
                }
                else
                {
                    post_json_to_ui("{\"type\":\"preset_io\",\"ok\":false,\"action\":\"export\",\"error\":\"Could not write file\"}");
                }
            }
        }
    }
    else if (cmd == "import_preset")
    {
        wchar_t file_buf[MAX_PATH] = {};
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_hwnd;
        ofn.lpstrFilter = L"ClearStream WX Preset (*.json)\0*.json\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn))
        {
            std::ifstream in(std::filesystem::path(file_buf), std::ios::binary);
            if (in.is_open())
            {
                const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                const std::string fname = std::filesystem::path(file_buf).filename().string();
                post_json_to_ui("{\"type\":\"preset_io\",\"ok\":true,\"action\":\"import\",\"file\":\"" +
                                json_escape(fname) + "\",\"json\":\"" + json_escape(raw) + "\"}");
            }
            else
            {
                post_json_to_ui("{\"type\":\"preset_io\",\"ok\":false,\"action\":\"import\",\"error\":\"Could not read file\"}");
            }
        }
    }
    else if (cmd == "open_logs")
    {
        const auto dir = cswx::data_dir();
        ShellExecuteW(g_hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    else if (cmd == "check_updates")
    {
        start_update_check(true);
    }
    else if (cmd == "open_url")
    {
        std::string url;
        if (json_get_string(msg, "url", url) &&
            url.rfind("https://github.com/KalapoP812/ClearStreamWX", 0) == 0)
        {
            const std::wstring wurl = utf8_to_wide(url);
            ShellExecuteW(g_hwnd, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
}

std::filesystem::path find_ui_dir()
{
    wchar_t exe_buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();
    if (std::filesystem::exists(exe_dir / "ui" / "index.html"))
        return exe_dir / "ui";
    if (std::filesystem::exists(exe_dir.parent_path() / "ui" / "index.html"))
        return exe_dir.parent_path() / "ui";
    return exe_dir / "ui";
}

template <typename Interface>
class ComCallback : public Interface
{
public:
    virtual ~ComCallback() = default;
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG c = static_cast<ULONG>(InterlockedDecrement(&refs_));
        if (c == 0)
            delete this;
        return c;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv)
            return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(Interface))
        {
            *ppv = static_cast<Interface *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

private:
    LONG refs_ = 1;
};

class WebMsgHandler : public ComCallback<ICoreWebView2WebMessageReceivedEventHandler>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *args) override
    {
        LPWSTR raw = nullptr;
        if (SUCCEEDED(args->get_WebMessageAsJson(&raw)) && raw)
        {
            handle_ui_message(wide_to_utf8(raw));
            CoTaskMemFree(raw);
        }
        return S_OK;
    }
};

void start_webview_init();
void create_webview_controller();

void sync_webview_bounds_and_visibility(HWND hwnd)
{
    if (!g_controller || !hwnd)
        return;
    if (IsIconic(hwnd))
    {
        g_controller->put_IsVisible(FALSE);
        return;
    }
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    if (rc.right > rc.left && rc.bottom > rc.top)
        g_controller->put_Bounds(rc);
    g_controller->put_IsVisible(TRUE);
    g_controller->NotifyParentWindowPositionChanged();
}

void release_webview_objects(bool release_env)
{
    g_ui_ready = false;
    if (g_webview)
    {
        g_webview->Release();
        g_webview = nullptr;
    }
    if (g_controller)
    {
        g_controller->Close();
        g_controller->Release();
        g_controller = nullptr;
    }
    if (release_env && g_wv_env)
    {
        g_wv_env->Release();
        g_wv_env = nullptr;
    }
}

void schedule_webview_retry()
{
    if (!g_hwnd || g_ui_ready || g_wv_retry_count >= kMaxWvRetries)
        return;
    ++g_wv_retry_count;
    SetTimer(g_hwnd, kRetryTimerId, 750, nullptr);
}

class NavCompletedHandler : public ComCallback<ICoreWebView2NavigationCompletedEventHandler>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *args) override
    {
        BOOL ok = TRUE;
        if (args)
            args->get_IsSuccess(&ok);
        if (!ok && !g_ui_ready)
            schedule_webview_retry();
        return S_OK;
    }
};

class ProcessFailedHandler : public ComCallback<ICoreWebView2ProcessFailedEventHandler>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *args) override
    {
        COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
        if (args)
            args->get_ProcessFailedKind(&kind);
        if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
        {
            release_webview_objects(true);
            g_wv_initializing = false;
            g_wv_retry_count = 0;
            schedule_webview_retry();
        }
        else if (g_webview)
        {
            g_ui_ready = false;
            g_wv_nav_start_ms = GetTickCount64();
            g_webview->Navigate(L"https://clearstream.local/index.html");
        }
        return S_OK;
    }
};

class ControllerCompletedHandler : public ComCallback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Controller *controller) override
    {
        g_wv_initializing = false;
        if (FAILED(result) || !controller)
        {
            schedule_webview_retry();
            return S_OK;
        }
        if (!g_hwnd || !IsWindow(g_hwnd))
            return S_OK;

        release_webview_objects(false);
        g_controller = controller;
        g_controller->AddRef();
        g_controller->get_CoreWebView2(&g_webview);

        sync_webview_bounds_and_visibility(g_hwnd);

        if (g_webview)
        {
            ICoreWebView2Settings *wv_settings = nullptr;
            if (SUCCEEDED(g_webview->get_Settings(&wv_settings)) && wv_settings)
            {
                wv_settings->put_AreDefaultContextMenusEnabled(FALSE);
                wv_settings->put_IsStatusBarEnabled(FALSE);
                wv_settings->put_IsZoomControlEnabled(FALSE);
                wv_settings->Release();
            }

            ICoreWebView2_3 *wv3 = nullptr;
            if (SUCCEEDED(g_webview->QueryInterface(__uuidof(ICoreWebView2_3), reinterpret_cast<void **>(&wv3))) &&
                wv3)
            {
                const auto ui_dir = find_ui_dir();
                wv3->SetVirtualHostNameToFolderMapping(L"clearstream.local", ui_dir.c_str(),
                                                       COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                wv3->Release();
            }

            EventRegistrationToken tok = {};
            auto *mh = new WebMsgHandler();
            g_webview->add_WebMessageReceived(mh, &tok);
            mh->Release();

            auto *nh = new NavCompletedHandler();
            g_webview->add_NavigationCompleted(nh, &tok);
            nh->Release();

            auto *pf = new ProcessFailedHandler();
            g_webview->add_ProcessFailed(pf, &tok);
            pf->Release();

            g_wv_nav_start_ms = GetTickCount64();
            g_webview->Navigate(L"https://clearstream.local/index.html");
        }
        return S_OK;
    }
};

class EnvCompletedHandler : public ComCallback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>
{
public:
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT result, ICoreWebView2Environment *env) override
    {
        if (FAILED(result) || !env)
        {
            g_wv_initializing = false;
            if (g_wv_retry_count < kMaxWvRetries)
            {
                schedule_webview_retry();
            }
            else
            {
                MessageBoxW(g_hwnd,
                            L"Microsoft Edge WebView2 Runtime could not be initialized.",
                            L"ClearStream WX", MB_OK | MB_ICONERROR);
            }
            return S_OK;
        }
        if (g_wv_env)
            g_wv_env->Release();
        g_wv_env = env;
        g_wv_env->AddRef();
        create_webview_controller();
        return S_OK;
    }
};

void create_webview_controller()
{
    if (!g_wv_env || !g_hwnd || !IsWindow(g_hwnd))
    {
        g_wv_initializing = false;
        return;
    }
    g_wv_initializing = true;
    auto *ch = new ControllerCompletedHandler();
    const HRESULT hr = g_wv_env->CreateCoreWebView2Controller(g_hwnd, ch);
    ch->Release();
    if (FAILED(hr))
    {
        g_wv_initializing = false;
        schedule_webview_retry();
    }
}

void start_webview_init()
{
    if (g_wv_initializing || !g_hwnd || !IsWindow(g_hwnd))
        return;
    if (g_wv_env)
    {
        create_webview_controller();
        return;
    }
    g_wv_initializing = true;
    const auto user_data = cswx::data_dir() / "WebView2";
    auto *eh = new EnvCompletedHandler();
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr, eh);
    eh->Release();
    if (FAILED(hr))
    {
        g_wv_initializing = false;
        schedule_webview_retry();
    }
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_SIZE:
        if (g_controller)
        {
            if (wp == SIZE_MINIMIZED)
                g_controller->put_IsVisible(FALSE);
            else
                sync_webview_bounds_and_visibility(hwnd);
        }
        return 0;

    case WM_MOVE:
    case WM_EXITSIZEMOVE:
        if (g_controller)
            g_controller->NotifyParentWindowPositionChanged();
        return 0;

    case WM_SHOWWINDOW:
        if (wp && g_controller)
            sync_webview_bounds_and_visibility(hwnd);
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE)
        {
            if (g_controller)
            {
                sync_webview_bounds_and_visibility(hwnd);
                if (!g_ui_ready && g_webview && g_wv_nav_start_ms != 0 &&
                    (GetTickCount64() - g_wv_nav_start_ms) > 1500ULL)
                {
                    g_wv_nav_start_ms = GetTickCount64();
                    g_webview->Navigate(L"https://clearstream.local/index.html");
                }
            }
            else if (!g_wv_initializing)
            {
                start_webview_init();
            }
        }
        return 0;

    case WM_GETMINMAXINFO: {
        auto *mmi = reinterpret_cast<MINMAXINFO *>(lp);
        mmi->ptMinTrackSize.x = 960;
        mmi->ptMinTrackSize.y = 620;
        return 0;
    }

    case WM_TIMER:
        if (wp == kRetryTimerId)
        {
            KillTimer(hwnd, kRetryTimerId);
            if (!g_ui_ready)
            {
                if (g_webview)
                {
                    sync_webview_bounds_and_visibility(hwnd);
                    g_wv_nav_start_ms = GetTickCount64();
                    g_webview->Navigate(L"https://clearstream.local/index.html");
                }
                else
                {
                    start_webview_init();
                }
            }
            return 0;
        }
        if (wp == kTimerId)
        {
            // Watchdog: if WebView2 stalled during rapid Alt-Tab to fullscreen MSFS, recover automatically.
            if (!g_ui_ready && !IsIconic(hwnd))
            {
                const ULONGLONG now = GetTickCount64();
                if (g_webview && g_wv_nav_start_ms != 0 && (now - g_wv_nav_start_ms) > 4000ULL &&
                    g_wv_retry_count < kMaxWvRetries)
                {
                    ++g_wv_retry_count;
                    sync_webview_bounds_and_visibility(hwnd);
                    g_wv_nav_start_ms = now;
                    g_webview->Navigate(L"https://clearstream.local/index.html");
                }
                else if (!g_controller && !g_wv_initializing && g_wv_retry_count < kMaxWvRetries)
                {
                    start_webview_init();
                }
            }
            if (auto *st = g_ipc.ptr())
            {
                st->ui_heartbeat_ms = GetTickCount64();
                bool seq_changed = false;
                if (st->settings_seq != g_last_seq && st->settings_seq != 0)
                {
                    g_settings = g_ipc.read_settings();
                    g_last_seq = st->settings_seq;
                    seq_changed = true;
                }
                post_json_to_ui(build_telemetry_json(st, seq_changed));
            }
            sync_map_wx_config();
        }
        return 0;

    case kMsgMapWxUpdated:
        push_viewport_wx(false);
        push_route_wx(false);
        return 0;

    case kMsgSimBriefDone: {
        std::string payload, err;
        bool ok = false;
        {
            const std::lock_guard lock(g_sb_mutex);
            ok = g_sb_ok;
            payload = g_sb_result_json;
            err = g_sb_err;
        }
        if (ok && !payload.empty())
            post_json_to_ui("{\"type\":\"simbrief\",\"ok\":true,\"cached\":false,\"payload\":" + payload + "}");
        else
            post_json_to_ui("{\"type\":\"simbrief\",\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
        return 0;
    }

    case kMsgUpdateDone: {
        std::string payload, err;
        bool ok = false, manual = false, has_upd = false;
        {
            const std::lock_guard lock(g_upd_mutex);
            ok = g_upd_ok;
            manual = g_upd_manual;
            has_upd = g_upd_has_update;
            payload = g_upd_json;
            err = g_upd_err;
        }
        if (ok && !payload.empty())
        {
            post_json_to_ui(std::string("{\"type\":\"update_info\",\"ok\":true,\"manual\":") +
                            (manual ? "true" : "false") + ",\"has_update\":" + (has_upd ? "true" : "false") +
                            ",\"current\":\"" + kAppVersion + "\",\"release\":" + payload + "}");
        }
        else
        {
            post_json_to_ui(std::string("{\"type\":\"update_info\",\"ok\":false,\"manual\":") +
                            (manual ? "true" : "false") + ",\"has_update\":false,\"current\":\"" + kAppVersion +
                            "\",\"error\":\"" + json_escape(err) + "\"}");
        }
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, kTimerId);
        KillTimer(hwnd, kRetryTimerId);
        // Disable dynamic injection & restore stock MSFS weather whenever app closes
        g_settings.dynamic_clouds = false;
        cswx::save_settings_ini(g_settings);
        g_ipc.write_settings(g_settings);
        if (auto *st = g_ipc.ptr())
            st->ui_heartbeat_ms = 0;
        release_webview_objects(true);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_ipc.open();
    g_settings = cswx::load_settings_ini();
    if (auto *st = g_ipc.ptr())
    {
        st->ui_heartbeat_ms = GetTickCount64();
        g_ipc.write_settings(g_settings);
        g_last_seq = st->settings_seq;
    }

    map_wx::start([]() {
        if (g_hwnd)
            PostMessageW(g_hwnd, kMsgMapWxUpdated, 0, 0);
    });
    sync_map_wx_config();

    HICON hIconBig = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(kAppIconId), IMAGE_ICON,
                                                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
    HICON hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(kAppIconId), IMAGE_ICON,
                                                  GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hIcon = hIconBig;
    wc.hIconSm = hIconSm;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(11, 18, 28));
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, kWndClass, L"ClearStream WX v0.5.1",
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1320, 820, nullptr, nullptr, hInst, nullptr);
    if (hIconBig)
        SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hIconBig));
    if (hIconSm)
        SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIconSm));

    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMUTABLE_DARK_MODE*/, &dark, sizeof(dark));
    const COLORREF cap = RGB(11, 18, 28);
    DwmSetWindowAttribute(g_hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof(cap));

    ShowWindow(g_hwnd, nShow);
    UpdateWindow(g_hwnd);
    SetTimer(g_hwnd, kTimerId, 150, nullptr);

    start_webview_init();

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    map_wx::stop();
    g_ipc.close();
    CoUninitialize();
    return 0;
}
