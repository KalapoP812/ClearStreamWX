#include "dwd_icon.h"

#include "weather_grid.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <bzlib.h>
#include <libaec.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace dwd_icon
{
namespace
{
constexpr double kDegToRad = 3.14159265358979323846 / 180.0;

// ICON-EU icosahedral domain (~6.5 km): 768,608 cells (Europe bounding box)
constexpr size_t kEuPts = 768608;
constexpr double kEuLonMin = -23.5;
constexpr double kEuLonMax = 62.5;
constexpr double kEuLatMin = 29.5;
constexpr double kEuLatMax = 70.5;
constexpr double kEuStepDeg = 0.0625;
constexpr int kEuOutGridN = 65;
constexpr int kEuMinClcLevel = 1;  // published CLC levels are 1..74
constexpr int kEuMaxLevel = 74;    // 75 = surface HHL

// ICON Global R3B07 icosahedral domain: 2,949,120 cells (~13 km)
constexpr size_t kGlPts = 2949120;
constexpr int kGlOutGridN = 45;
constexpr double kGlOutStepDeg = 0.125;
constexpr int kGlMinClcLevel = 39;  // published CLC levels are 39..120
constexpr int kGlMaxLevel = 120;    // 121 = surface HHL

// 0.2 deg spatial hash buckets for O(1) nearest-neighbor icosahedral lookup
constexpr double kBucketStepDeg = 0.2;
constexpr int kBucketLonN = 1800;
constexpr int kBucketLatN = 900;

constexpr double kMaxSliceAltM = 15.625 * 31.0 * 31.0;  // 15,015.625 m (slice 30 top)
constexpr int kDownloadWorkers = 6;

enum class Domain
{
    Global,
    Eu,
};

struct LevelMap
{
    int level = 0;
    // Packed slice span per point: bits 0..4 = lo_slice (0..30), bits 5..7 = count (0 = outside)
    std::vector<uint8_t> packed;
};

struct StaticGrid
{
    bool ready = false;
    std::string run_tag;
    size_t npts = 0;
    std::vector<LevelMap> levels;  // ordered bottom-up or top-down (only levels below kMaxSliceAltM)

    // Global icosahedral unit vectors + spatial hash buckets
    std::vector<float> ux, uy, uz;
    std::vector<uint32_t> bucket_offsets;
    std::vector<uint32_t> bucket_cells;
};

struct Snapshot
{
    bool ready = false;
    Domain domain = Domain::Global;
    int64_t cycle_utc_s = 0;
    int fcst_hr = -1;
    std::string run_tag;
    size_t npts = 0;
    // [slice * npts + pt], 0..100 cloud cover %
    std::vector<uint8_t> clc_slice;
    bool has_prate = false;
    std::vector<float> prate_mmh;
    bool has_snow = false;
    std::vector<float> snow_m;
    bool has_surface_met = false;
    std::vector<float> temp_c;
    std::vector<float> rh_pct;
    std::vector<float> wind_ms;
    std::vector<float> clct_pct;
    int past_hours = 0;
    std::array<std::vector<float>, 6> past_rain_mm;
};

struct TotPrecCache
{
    Domain domain = Domain::Global;
    int64_t cycle_utc_s = 0;
    int fcst_hr = -1;
    std::vector<float> values;
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_thread;
bool g_running = false;
bool g_active = false;
bool g_use_eu = true;
bool g_historical = false;
int64_t g_sim_utc_s = -1;
double g_pos_lat = NAN;
double g_pos_lon = NAN;
int64_t g_failed_cycle_utc_s = -1;
int g_failed_fcst_hr = -1;
Domain g_failed_domain = Domain::Global;
ULONGLONG g_failed_tick = 0;
float g_scatter = 0.5f;
float g_cell_blend = 0.75f;
float g_grid_smooth = 0.0f;
std::atomic<uint64_t> g_data_seq{0};
std::atomic<bool> g_fetching_primary{false};
std::atomic<bool> g_snap_ready{false};
LogFn g_log;

StaticGrid g_eu_static;
StaticGrid g_gl_static;
Snapshot g_prev;
Snapshot g_next;
Snapshot g_prefetch;
std::vector<TotPrecCache> g_tot_lru;

const std::vector<float> *find_tot_cache(Domain dom, int64_t cyc, int hr)
{
    for (const auto &c : g_tot_lru)
    {
        if (c.domain == dom && c.cycle_utc_s == cyc && c.fcst_hr == hr)
            return &c.values;
    }
    return nullptr;
}

void put_tot_cache(Domain dom, int64_t cyc, int hr, std::vector<float> vals)
{
    if (vals.empty())
        return;
    for (auto &c : g_tot_lru)
    {
        if (c.domain == dom && c.cycle_utc_s == cyc && c.fcst_hr == hr)
        {
            c.values = std::move(vals);
            return;
        }
    }
    if (g_tot_lru.size() >= 18)
        g_tot_lru.erase(g_tot_lru.begin());
    TotPrecCache entry;
    entry.domain = dom;
    entry.cycle_utc_s = cyc;
    entry.fcst_hr = hr;
    entry.values = std::move(vals);
    g_tot_lru.push_back(std::move(entry));
}

void emit_log(const std::string &msg)
{
    if (g_log)
        g_log(msg);
}

uint16_t u16(const uint8_t *p)
{
    return (static_cast<uint16_t>(p[0]) << 8) | p[1];
}

uint32_t u32(const uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

int16_t s16_signmag(const uint8_t *p)
{
    const uint16_t v = u16(p);
    const int16_t mag = static_cast<int16_t>(v & 0x7FFFu);
    return (v & 0x8000u) ? -mag : mag;
}

int32_t s32_be(const uint8_t *p)
{
    return static_cast<int32_t>(u32(p));
}

float f32_be(const uint8_t *p)
{
    const uint32_t v = u32(p);
    float f = 0.0f;
    std::memcpy(&f, &v, 4);
    return f;
}

double wrap_lon_180(double lon)
{
    double x = std::fmod(lon + 180.0, 360.0);
    if (x < 0.0)
        x += 360.0;
    return x - 180.0;
}

bool inside_eu(double lat_deg, double lon_deg)
{
    if (!std::isfinite(lat_deg) || !std::isfinite(lon_deg))
        return false;
    const double lw = wrap_lon_180(lon_deg);
    return lat_deg >= kEuLatMin && lat_deg <= kEuLatMax && lw >= kEuLonMin && lw <= kEuLonMax;
}

Domain desired_domain(bool use_eu, double lat_deg, double lon_deg)
{
    return (use_eu && inside_eu(lat_deg, lon_deg)) ? Domain::Eu : Domain::Global;
}

double cover_pct_to_c(double pct)
{
    if (!(pct > 10.0))
        return 0.0;
    const double t = std::clamp(pct, 0.0, 100.0);
    if (t <= 20.0)
        return 0.21 * ((t - 10.0) / 10.0);
    if (t <= 45.0)
        return 0.21 + (0.38 - 0.21) * ((t - 20.0) / 25.0);
    if (t <= 75.0)
        return 0.38 + (0.58 - 0.38) * ((t - 45.0) / 30.0);
    return 0.58 + (1.0 - 0.58) * ((t - 75.0) / 25.0);
}

// ---- bzip2 + GRIB2 Template 5.42 (CCSDS/AEC) / 5.0 decoder

bool decompress_bz2(const uint8_t *in, size_t in_size, std::vector<uint8_t> &out)
{
    out.clear();
    if (in_size < 4)
        return false;
    bz_stream strm = {};
    if (BZ2_bzDecompressInit(&strm, 0, 0) != BZ_OK)
        return false;

    strm.next_in = reinterpret_cast<char *>(const_cast<uint8_t *>(in));
    strm.avail_in = static_cast<unsigned int>(in_size);

    size_t cap = std::max<size_t>(in_size * 3, 256u * 1024u);
    out.resize(cap);
    size_t total = 0;
    int rc = BZ_OK;
    while (rc == BZ_OK)
    {
        if (total == out.size())
        {
            if (out.size() >= 64u * 1024u * 1024u)
            {
                BZ2_bzDecompressEnd(&strm);
                return false;
            }
            out.resize(out.size() * 2);
        }
        strm.next_out = reinterpret_cast<char *>(out.data() + total);
        strm.avail_out = static_cast<unsigned int>(out.size() - total);
        rc = BZ2_bzDecompress(&strm);
        total = out.size() - strm.avail_out;
        if (rc != BZ_OK && rc != BZ_STREAM_END)
        {
            BZ2_bzDecompressEnd(&strm);
            return false;
        }
    }
    BZ2_bzDecompressEnd(&strm);
    out.resize(total);
    return true;
}

bool decode_grib2_ccsds_raw(const uint8_t *grib, size_t size, std::vector<float> &out, size_t expected_npts,
                            bool is_regular_latlon, int expect_ni, int expect_nj)
{
    if (size < 16 || std::memcmp(grib, "GRIB", 4) != 0)
        return false;
    const uint64_t total_len = (static_cast<uint64_t>(u32(grib + 8)) << 32) | u32(grib + 12);
    const size_t msg_end = std::min<size_t>(size, static_cast<size_t>(total_len));

    uint32_t s3_npts = 0;
    uint16_t s3_tmpl = 0xFFFFu;
    int32_t s3_ni = 0, s3_nj = 0, s3_la1 = 0;
    uint8_t s3_scan = 0;

    uint32_t n_data = 0;
    uint16_t s5_tmpl = 0xFFFFu;
    float ref_val = 0.0f;
    int16_t bin_scale = 0, dec_scale = 0;
    uint8_t nbits = 0, ccsds_flags = 0, block_size = 0;
    uint16_t rsi = 0;
    bool have_s5 = false;

    const uint8_t *bitmap = nullptr;
    size_t bitmap_len = 0;
    bool have_s6 = false;
    uint8_t bitmap_ind = 255;

    const uint8_t *sec7 = nullptr;
    size_t sec7_len = 0;

    size_t pos = 16;
    while (pos + 4 <= msg_end)
    {
        if (std::memcmp(grib + pos, "7777", 4) == 0)
            break;
        if (pos + 5 > msg_end)
            return false;
        const uint32_t slen = u32(grib + pos);
        if (slen < 5 || pos + slen > msg_end)
            return false;
        const uint8_t sec = grib[pos + 4];
        if (sec == 3 && slen >= 14)
        {
            s3_npts = u32(grib + pos + 6);
            s3_tmpl = u16(grib + pos + 12);
            if (s3_tmpl == 0 && slen >= 72)
            {
                s3_ni = static_cast<int32_t>(u32(grib + pos + 30));
                s3_nj = static_cast<int32_t>(u32(grib + pos + 34));
                s3_la1 = s32_be(grib + pos + 46);
                s3_scan = grib[pos + 71];
            }
        }
        else if (sec == 5 && slen >= 21)
        {
            n_data = u32(grib + pos + 5);
            s5_tmpl = u16(grib + pos + 9);
            ref_val = f32_be(grib + pos + 11);
            bin_scale = s16_signmag(grib + pos + 15);
            dec_scale = s16_signmag(grib + pos + 17);
            nbits = grib[pos + 19];
            if (s5_tmpl == 42 && slen >= 25)
            {
                ccsds_flags = grib[pos + 21];
                block_size = grib[pos + 22];
                rsi = u16(grib + pos + 23);
            }
            have_s5 = true;
        }
        else if (sec == 6 && slen >= 6)
        {
            bitmap_ind = grib[pos + 5];
            have_s6 = true;
            if (bitmap_ind == 0 && slen > 6)
            {
                bitmap = grib + pos + 6;
                bitmap_len = slen - 6;
            }
        }
        else if (sec == 7 && slen >= 5)
        {
            sec7 = grib + pos + 5;
            sec7_len = slen - 5;
        }
        pos += slen;
    }

    if (!have_s5 || !sec7 || s3_npts != expected_npts)
        return false;
    if (have_s6 && bitmap_ind != 0 && bitmap_ind != 255)
        return false;
    if (is_regular_latlon)
    {
        if (s3_tmpl != 0 || s3_ni != expect_ni || s3_nj != expect_nj)
            return false;
    }

    const double b_fac = std::ldexp(1.0, bin_scale);
    const double d_inv = std::pow(10.0, -static_cast<double>(dec_scale));
    std::vector<float> raw;

    if (nbits == 0)
    {
        raw.assign(n_data, static_cast<float>(ref_val * d_inv));
    }
    else if (n_data == 0)
    {
        raw.clear();
    }
    else if (s5_tmpl == 42)
    {
        if (nbits > 32)
            return false;
        aec_stream strm = {};
        strm.bits_per_sample = nbits;
        strm.block_size = block_size;
        strm.rsi = rsi;
        strm.flags = ccsds_flags;

        size_t bps = 1;
        if (nbits > 16)
            bps = (nbits <= 24 && (ccsds_flags & AEC_DATA_3BYTE) != 0) ? 3 : 4;
        else if (nbits > 8)
            bps = 2;

        std::vector<uint8_t> decoded(static_cast<size_t>(n_data) * bps);
        strm.next_in = sec7;
        strm.avail_in = sec7_len;
        strm.next_out = decoded.data();
        strm.avail_out = decoded.size();

        if (aec_decode_init(&strm) != AEC_OK)
            return false;
        const int dec_rc = aec_decode(&strm, AEC_FLUSH);
        aec_decode_end(&strm);
        if (dec_rc != AEC_OK || strm.total_out < decoded.size())
            return false;

        raw.resize(n_data);
        const bool msb = (ccsds_flags & AEC_DATA_MSB) != 0;
        const bool is_signed = (ccsds_flags & AEC_DATA_SIGNED) != 0;
        for (uint32_t i = 0; i < n_data; ++i)
        {
            const uint8_t *p = decoded.data() + static_cast<size_t>(i) * bps;
            uint32_t v = 0;
            if (msb)
            {
                for (size_t b = 0; b < bps; ++b)
                    v = (v << 8) | p[b];
            }
            else
            {
                for (size_t b = 0; b < bps; ++b)
                    v |= (static_cast<uint32_t>(p[b]) << (b * 8));
            }
            double iv = static_cast<double>(v);
            if (is_signed && nbits < 32)
            {
                const uint32_t sign_bit = 1u << (nbits - 1);
                if (v & sign_bit)
                {
                    const int32_t sv = static_cast<int32_t>(v | (~0u << nbits));
                    iv = static_cast<double>(sv);
                }
            }
            raw[i] = static_cast<float>((ref_val + iv * b_fac) * d_inv);
        }
    }
    else if (s5_tmpl == 0)
    {
        raw.resize(n_data);
        size_t bit_pos = 0;
        for (uint32_t i = 0; i < n_data; ++i)
        {
            uint32_t v = 0;
            for (uint8_t b = 0; b < nbits; ++b)
            {
                const size_t byte_i = bit_pos >> 3;
                const uint8_t bit_i = 7 - (bit_pos & 7);
                if (byte_i < sec7_len)
                    v = (v << 1) | ((sec7[byte_i] >> bit_i) & 1u);
                ++bit_pos;
            }
            raw[i] = static_cast<float>((ref_val + static_cast<double>(v) * b_fac) * d_inv);
        }
    }
    else
    {
        return false;
    }

    if (!is_regular_latlon)
    {
        if (!bitmap)
        {
            if (raw.size() != expected_npts)
                return false;
            out = std::move(raw);
            return true;
        }
        out.assign(expected_npts, 0.0f);
        size_t di = 0;
        for (size_t i = 0; i < expected_npts; ++i)
        {
            const size_t bi = i >> 3;
            const bool present = bi < bitmap_len && ((bitmap[bi] >> (7 - (i & 7))) & 1u) != 0;
            if (present && di < raw.size())
                out[i] = raw[di++];
        }
        return true;
    }

    out.assign(expected_npts, 0.0f);
    const bool j_pos = (s3_scan & 0x40u) != 0 || s3_la1 < 0;
    const bool boust = (s3_scan & 0x10u) != 0;
    size_t di = 0;
    for (int j = 0; j < expect_nj; ++j)
    {
        const int iy = j_pos ? j : (expect_nj - 1 - j);
        const bool rev_x = boust && ((j & 1) != 0);
        for (int i = 0; i < expect_ni; ++i)
        {
            const int ix = rev_x ? (expect_ni - 1 - i) : i;
            const size_t grid_idx = static_cast<size_t>(j) * expect_ni + static_cast<size_t>(i);
            bool present = true;
            if (bitmap)
            {
                const size_t bi = grid_idx >> 3;
                present = bi < bitmap_len && ((bitmap[bi] >> (7 - (grid_idx & 7))) & 1u) != 0;
            }
            if (present && di < raw.size())
                out[static_cast<size_t>(iy) * expect_ni + static_cast<size_t>(ix)] = raw[di++];
        }
    }
    return true;
}

bool decode_grib2_packet(const uint8_t *bytes, size_t len, Domain dom, std::vector<float> &out)
{
    const size_t expected_npts = (dom == Domain::Eu) ? kEuPts : kGlPts;
    if (len >= 4 && std::memcmp(bytes, "GRIB", 4) == 0)
        return decode_grib2_ccsds_raw(bytes, len, out, expected_npts, false, 0, 0);

    std::vector<uint8_t> grib;
    if (!decompress_bz2(bytes, len, grib))
        return false;
    return decode_grib2_ccsds_raw(grib.data(), grib.size(), out, expected_npts, false, 0, 0);
}

// ---- WinHTTP opendata.dwd.de helpers

bool http_request_dwd(HINTERNET hConnect, const wchar_t *verb, const std::wstring &path, std::vector<uint8_t> *out)
{
    if (out)
        out->clear();
    HINTERNET hReq = WinHttpOpenRequest(hConnect, verb, path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq)
        return false;

    bool ok = false;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr))
    {
        DWORD status = 0, slen = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &slen, WINHTTP_NO_HEADER_INDEX);
        if (status == 200)
        {
            if (!out)
            {
                ok = true;
            }
            else
            {
                for (;;)
                {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hReq, &avail))
                        break;
                    if (avail == 0)
                    {
                        ok = !out->empty();
                        break;
                    }
                    const size_t old = out->size();
                    out->resize(old + avail);
                    DWORD rd = 0;
                    if (!WinHttpReadData(hReq, out->data() + old, avail, &rd))
                    {
                        ok = false;
                        break;
                    }
                    out->resize(old + rd);
                }
            }
        }
    }
    WinHttpCloseHandle(hReq);
    return ok;
}

std::wstring widen(const std::string &s)
{
    return std::wstring(s.begin(), s.end());
}

std::string format_utc_tag(int64_t utc_s)
{
    const time_t t = static_cast<time_t>(utc_s);
    struct tm g = {};
    gmtime_s(&g, &t);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d%%3A00", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour);
    return std::string(buf);
}

std::string format_step_file(int fcst_hr)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "PT%03dH00M.grib2", fcst_hr);
    return std::string(buf);
}

std::string build_dwd_path(Domain dom, const std::string &run_tag, const std::string &var_name, int level,
                           const std::string &step_file)
{
    // New DWD OpenData v1 layout (plain uncompressed .grib2)
    const std::string model = (dom == Domain::Eu) ? "icon-eu" : "icon";
    if (level > 0)
    {
        return "/weather/nwp/v1/m/" + model + "/p/" + var_name + "/lvt1/150/lv1/" + std::to_string(level) + "/r/" +
               run_tag + "/s/" + step_file;
    }
    return "/weather/nwp/v1/m/" + model + "/p/" + var_name + "/r/" + run_tag + "/s/" + step_file;
}

bool download_and_decode(HINTERNET hConnect, Domain dom, const std::string &run_tag, const std::string &var_name,
                         int level, const std::string &step_file, std::vector<float> &out)
{
    std::vector<uint8_t> raw;
    const std::wstring wp = widen(build_dwd_path(dom, run_tag, var_name, level, step_file));
    if (!http_request_dwd(hConnect, L"GET", wp, &raw))
        return false;
    return decode_grib2_packet(raw.data(), raw.size(), dom, out);
}

uint8_t pack_slice_span(double base_m, double top_m)
{
    if (!(top_m > base_m) || base_m >= kMaxSliceAltM || top_m <= 0.0)
        return 0;
    const double span = std::max(top_m - base_m, 1.0);
    int lo = -1, hi = -1;
    for (int k = 0; k < cswx::kWeatherSlices; ++k)
    {
        const double s_lo = 15.625 * k * k;
        const double s_hi = 15.625 * (k + 1) * (k + 1);
        const double ov = std::max(0.0, std::min(top_m, s_hi) - std::max(base_m, s_lo));
        if (ov / std::min(span, s_hi - s_lo) >= 0.5)
        {
            if (lo < 0)
                lo = k;
            hi = k;
        }
    }
    if (lo < 0)
        return 0;
    const int cnt = std::clamp(hi - lo + 1, 1, 7);
    return static_cast<uint8_t>((lo & 0x1F) | ((cnt & 0x07) << 5));
}

bool ensure_static_grid(Domain dom, const std::string &run_tag, HINTERNET hSession, StaticGrid &sg,
                        const std::function<bool()> &should_abort)
{
    if (sg.ready)
        return true;

    const size_t npts = (dom == Domain::Eu) ? kEuPts : kGlPts;
    const int max_lvl = (dom == Domain::Eu) ? kEuMaxLevel : kGlMaxLevel;
    const int min_clc_lvl = (dom == Domain::Eu) ? kEuMinClcLevel : kGlMinClcLevel;

    HINTERNET hConnect = WinHttpConnect(hSession, L"opendata.dwd.de", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect)
        return false;

    StaticGrid next;
    next.npts = npts;
    next.run_tag = run_tag;

    {
        emit_log(std::string("dwd-icon: downloading icosahedral coordinates (") +
                 (dom == Domain::Eu ? "ICON-EU" : "ICON-Global") + " CLAT/CLON)...");
        std::vector<float> clat, clon;
        if (!download_and_decode(hConnect, dom, run_tag, "CLAT", 0, "PT000H00M.grib2", clat) ||
            !download_and_decode(hConnect, dom, run_tag, "CLON", 0, "PT000H00M.grib2", clon) ||
            clat.size() != npts || clon.size() != npts)
        {
            emit_log(std::string("dwd-icon: failed to download/decode CLAT/CLON for ") +
                     (dom == Domain::Eu ? "ICON-EU" : "ICON-Global"));
            WinHttpCloseHandle(hConnect);
            return false;
        }
        // Detect radians vs degrees from value magnitude
        float max_abs_lat = 0.0f;
        for (size_t i = 0; i < std::min<size_t>(npts, 10000); ++i)
            max_abs_lat = std::max(max_abs_lat, std::abs(clat[i]));
        const double scale = (max_abs_lat < 2.0f) ? 1.0 : kDegToRad;

        next.ux.resize(npts);
        next.uy.resize(npts);
        next.uz.resize(npts);
        std::vector<uint32_t> counts(static_cast<size_t>(kBucketLonN) * kBucketLatN, 0);
        auto cell_bucket = [&](size_t i) -> size_t {
            const double lat_deg = clat[i] * ((max_abs_lat < 2.0f) ? (180.0 / 3.14159265358979323846) : 1.0);
            const double lon_deg = clon[i] * ((max_abs_lat < 2.0f) ? (180.0 / 3.14159265358979323846) : 1.0);
            double lw = std::fmod(lon_deg + 180.0, 360.0);
            if (lw < 0.0)
                lw += 360.0;
            const int bx = std::clamp(static_cast<int>(lw / kBucketStepDeg), 0, kBucketLonN - 1);
            const int by = std::clamp(static_cast<int>((lat_deg + 90.0) / kBucketStepDeg), 0, kBucketLatN - 1);
            return static_cast<size_t>(by) * kBucketLonN + static_cast<size_t>(bx);
        };
        for (size_t i = 0; i < npts; ++i)
        {
            const double la = clat[i] * scale;
            const double lo = clon[i] * scale;
            const double c_la = std::cos(la);
            next.ux[i] = static_cast<float>(c_la * std::cos(lo));
            next.uy[i] = static_cast<float>(c_la * std::sin(lo));
            next.uz[i] = static_cast<float>(std::sin(la));
            counts[cell_bucket(i)]++;
        }
        next.bucket_offsets.assign(counts.size() + 1, 0);
        for (size_t b = 0; b < counts.size(); ++b)
            next.bucket_offsets[b + 1] = next.bucket_offsets[b] + counts[b];
        next.bucket_cells.resize(npts);
        std::vector<uint32_t> write_pos = next.bucket_offsets;
        for (size_t i = 0; i < npts; ++i)
        {
            const size_t b = cell_bucket(i);
            next.bucket_cells[write_pos[b]++] = static_cast<uint32_t>(i);
        }
    }

    emit_log(std::string("dwd-icon: building static vertical HHL cache (") +
             (dom == Domain::Eu ? "ICON-EU" : "ICON-Global") + ")...");

    // Download HHL half-levels in parallel batches from surface (max_lvl + 1) upward until min(HHL) >= kMaxSliceAltM
    std::vector<float> hhl_below;
    if (!download_and_decode(hConnect, dom, run_tag, "HHL", max_lvl + 1, "PT000H00M.grib2", hhl_below))
    {
        emit_log("dwd-icon: failed to fetch/decode surface HHL " + std::to_string(max_lvl + 1));
        WinHttpCloseHandle(hConnect);
        return false;
    }
    WinHttpCloseHandle(hConnect);

    for (int batch_top = max_lvl; batch_top >= min_clc_lvl; batch_top -= kDownloadWorkers)
    {
        if (should_abort())
            return false;
        float min_below = 1e9f;
        for (float h : hhl_below)
            min_below = std::min(min_below, h);
        if (min_below >= static_cast<float>(kMaxSliceAltM))
            break;

        const int batch_end = std::max(min_clc_lvl, batch_top - kDownloadWorkers + 1);
        const int batch_cnt = batch_top - batch_end + 1;
        std::vector<std::vector<float>> batch_hhl(static_cast<size_t>(batch_cnt));
        std::atomic<int> batch_ok{0};
        std::vector<std::thread> pool;
        pool.reserve(static_cast<size_t>(batch_cnt));
        for (int b = 0; b < batch_cnt; ++b)
        {
            const int lvl = batch_top - b;
            pool.emplace_back([&, b, lvl]() {
                HINTERNET hConn = WinHttpConnect(hSession, L"opendata.dwd.de", INTERNET_DEFAULT_HTTPS_PORT, 0);
                if (!hConn)
                    return;
                if (download_and_decode(hConn, dom, run_tag, "HHL", lvl, "PT000H00M.grib2",
                                        batch_hhl[static_cast<size_t>(b)]) &&
                    batch_hhl[static_cast<size_t>(b)].size() == npts)
                {
                    batch_ok.fetch_add(1, std::memory_order_relaxed);
                }
                WinHttpCloseHandle(hConn);
            });
        }
        for (auto &th : pool)
            th.join();

        if (batch_ok.load() != batch_cnt)
        {
            emit_log("dwd-icon: failed to fetch/decode HHL batch " + std::to_string(batch_end) + ".." +
                     std::to_string(batch_top));
            return false;
        }

        for (int b = 0; b < batch_cnt; ++b)
        {
            const int lvl = batch_top - b;
            float mb = 1e9f;
            for (float h : hhl_below)
                mb = std::min(mb, h);
            if (mb >= static_cast<float>(kMaxSliceAltM))
                break;

            const std::vector<float> &hhl_above = batch_hhl[static_cast<size_t>(b)];
            LevelMap lm;
            lm.level = lvl;
            lm.packed.resize(npts);
            for (size_t i = 0; i < npts; ++i)
                lm.packed[i] = pack_slice_span(hhl_below[i], hhl_above[i]);
            next.levels.push_back(std::move(lm));
            hhl_below = std::move(batch_hhl[static_cast<size_t>(b)]);
        }
    }

    if (next.levels.empty())
        return false;

    next.ready = true;
    sg = std::move(next);
    emit_log(std::string("dwd-icon: static cache ready (") + std::to_string(sg.levels.size()) + " active cloud levels, " +
             (dom == Domain::Eu ? "ICON-EU" : "ICON-Global") + ")");
    return true;
}

bool find_best_cycle(HINTERNET hSession, Domain dom, int64_t target_utc_s, std::string &run_tag_out,
                     int64_t &cycle_utc_out, int &fcst_hr_out)
{
    const int64_t step_s = (dom == Domain::Eu) ? 3 * 3600LL : 6 * 3600LL;
    const int64_t base_cycle = (target_utc_s / step_s) * step_s;
    const int max_back = (dom == Domain::Eu) ? 8 : 4;

    HINTERNET hConnect = WinHttpConnect(hSession, L"opendata.dwd.de", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect)
        return false;

    for (int back = 0; back <= max_back; ++back)
    {
        const int64_t cyc = base_cycle - static_cast<int64_t>(back) * step_s;
        int hr = static_cast<int>((target_utc_s - cyc) / 3600LL);
        if (hr < 0)
            continue;
        if (hr > 78)
            hr = ((hr / 3) * 3);
        if (hr > 120)
            continue;
        const std::string tag = format_utc_tag(cyc);
        const std::string step_file = format_step_file(hr);
        const std::wstring wp = widen(build_dwd_path(dom, tag, "TOT_PREC", 0, step_file));
        if (http_request_dwd(hConnect, L"HEAD", wp, nullptr))
        {
            WinHttpCloseHandle(hConnect);
            run_tag_out = tag;
            cycle_utc_out = cyc;
            fcst_hr_out = hr;
            return true;
        }
    }
    WinHttpCloseHandle(hConnect);

    static ULONGLONG last_fail_log_ms = 0;
    const ULONGLONG now_ms = GetTickCount64();
    if (now_ms - last_fail_log_ms >= 30000ULL)
    {
        last_fail_log_ms = now_ms;
        emit_log(std::string("dwd-icon: no live cycle found for ") +
                 (dom == Domain::Eu ? "ICON-EU" : "ICON-Global") + " on opendata.dwd.de");
    }
    return false;
}

bool cycle_step_available(HINTERNET hSession, Domain dom, const std::string &run_tag, int fcst_hr)
{
    HINTERNET hConnect = WinHttpConnect(hSession, L"opendata.dwd.de", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect)
        return false;
    const std::wstring wp = widen(build_dwd_path(dom, run_tag, "TOT_PREC", 0, format_step_file(fcst_hr)));
    const bool ok = http_request_dwd(hConnect, L"HEAD", wp, nullptr);
    WinHttpCloseHandle(hConnect);
    return ok;
}

bool fetch_snapshot(HINTERNET hSession, Domain dom, int64_t cycle_utc_s, int fcst_hr, const std::string &run_tag,
                    StaticGrid &sg, Snapshot &out, const std::function<bool()> &should_abort)
{
    if (!ensure_static_grid(dom, run_tag, hSession, sg, should_abort))
        return false;
    if (should_abort())
        return false;

    const std::string step_cur = format_step_file(fcst_hr);
    char fbuf[8];
    snprintf(fbuf, sizeof(fbuf), "%03d", fcst_hr);
    const std::string fstr(fbuf);

    emit_log(std::string("dwd-icon: fetching ") + (dom == Domain::Eu ? "ICON-EU" : "ICON-Global") + " " + run_tag +
             " f" + fstr + " (" + std::to_string(sg.levels.size()) + " levels + TOT_PREC)...");

    const size_t npts = sg.npts;
    Snapshot next;
    next.domain = dom;
    next.cycle_utc_s = cycle_utc_s;
    next.fcst_hr = fcst_hr;
    next.run_tag = run_tag;
    next.npts = npts;
    next.clc_slice.assign(static_cast<size_t>(cswx::kWeatherSlices) * npts, 0);
    next.prate_mmh.assign(npts, 0.0f);

    const int step_h = (fcst_hr > 78) ? 3 : 1;
    const int cyc_step_h = (dom == Domain::Eu) ? 3 : 6;
    const int64_t prev_cyc_utc_s = cycle_utc_s - static_cast<int64_t>(cyc_step_h) * 3600LL;
    const std::string prev_run_tag = format_utc_tag(prev_cyc_utc_s);

    struct PrecipSlotReq
    {
        int64_t cyc = 0;
        std::string tag;
        int hr = -1;
        bool valid = false;
        bool from_cache = false;
        std::vector<float> data;
    };
    struct BinPair
    {
        int right_slot = -1;
        int left_slot = -1;
    };

    std::vector<PrecipSlotReq> prec_slots;
    auto ensure_slot = [&](int64_t cyc, const std::string &tag, int hr) -> int {
        for (size_t i = 0; i < prec_slots.size(); ++i)
        {
            if (prec_slots[i].cyc == cyc && prec_slots[i].hr == hr)
                return static_cast<int>(i);
        }
        PrecipSlotReq req;
        req.cyc = cyc;
        req.tag = tag;
        req.hr = hr;
        if (hr == 0)
        {
            req.data.assign(npts, 0.0f);
            req.from_cache = true;
            req.valid = true;
        }
        else if (const auto *cached = find_tot_cache(dom, cyc, hr); cached && cached->size() == npts)
        {
            req.data = *cached;
            req.from_cache = true;
            req.valid = true;
        }
        prec_slots.push_back(std::move(req));
        return static_cast<int>(prec_slots.size() - 1);
    };

    std::array<BinPair, 6> bins{};
    int num_bins = 0;
    if (fcst_hr > 78)
    {
        bins[0].right_slot = ensure_slot(cycle_utc_s, run_tag, fcst_hr);
        bins[0].left_slot = ensure_slot(cycle_utc_s, run_tag, fcst_hr - step_h);
        num_bins = 1;
    }
    else
    {
        bool prev_cyc_checked = false;
        bool prev_cyc_ok = false;
        for (int b = 0; b < 6; ++b)
        {
            const int r_cur = fcst_hr - b;
            const int l_cur = r_cur - 1;
            if (l_cur >= 0)
            {
                bins[static_cast<size_t>(b)].right_slot = ensure_slot(cycle_utc_s, run_tag, r_cur);
                bins[static_cast<size_t>(b)].left_slot = ensure_slot(cycle_utc_s, run_tag, l_cur);
                num_bins = b + 1;
            }
            else
            {
                const int r_prev = cyc_step_h + r_cur;
                const int l_prev = cyc_step_h + l_cur;
                if (l_prev < 0)
                    break;
                if (!prev_cyc_checked)
                {
                    prev_cyc_checked = true;
                    prev_cyc_ok = cycle_step_available(hSession, dom, prev_run_tag, r_prev);
                }
                if (!prev_cyc_ok)
                    break;
                bins[static_cast<size_t>(b)].right_slot = ensure_slot(prev_cyc_utc_s, prev_run_tag, r_prev);
                bins[static_cast<size_t>(b)].left_slot = ensure_slot(prev_cyc_utc_s, prev_run_tag, l_prev);
                num_bins = b + 1;
            }
        }
    }

    std::vector<int> prec_download_slots;
    for (int sidx = 0; sidx < static_cast<int>(prec_slots.size()); ++sidx)
    {
        if (!prec_slots[static_cast<size_t>(sidx)].from_cache)
            prec_download_slots.push_back(sidx);
    }

    std::atomic<size_t> next_job{0};
    const size_t n_lvls = sg.levels.size();
    const size_t job_h_snow = n_lvls;
    const size_t job_t2m = n_lvls + 1;
    const size_t job_rh2m = n_lvls + 2;
    const size_t job_u10m = n_lvls + 3;
    const size_t job_v10m = n_lvls + 4;
    const size_t job_clct = n_lvls + 5;
    const size_t job_prec_base = n_lvls + 6;
    const size_t total_jobs = job_prec_base + prec_download_slots.size();

    std::mutex merge_mtx;
    std::atomic<int> clc_ok{0};
    std::vector<float> snow_cur, t2m_cur, rh_cur, u10_cur, v10_cur, clct_cur;
    bool got_snow = false, got_t2m = false, got_rh = false, got_u10 = false, got_v10 = false, got_clct = false;

    auto worker_fn = [&]() {
        HINTERNET hConn = WinHttpConnect(hSession, L"opendata.dwd.de", INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hConn)
            return;
        std::vector<float> grid;
        for (;;)
        {
            if (should_abort())
                break;
            const size_t j = next_job.fetch_add(1, std::memory_order_relaxed);
            if (j >= total_jobs)
                break;

            if (j < n_lvls)
            {
                const int lvl = sg.levels[j].level;
                if (!download_and_decode(hConn, dom, run_tag, "CLC", lvl, step_cur, grid) || grid.size() != npts)
                    continue;
                const uint8_t *packed = sg.levels[j].packed.data();
                const std::lock_guard lk(merge_mtx);
                for (size_t i = 0; i < npts; ++i)
                {
                    const uint8_t pk = packed[i];
                    const int cnt = (pk >> 5) & 0x07;
                    if (cnt == 0)
                        continue;
                    const uint8_t pct = static_cast<uint8_t>(std::clamp(std::lround(grid[i]), 0L, 100L));
                    if (pct <= 10)
                        continue;
                    const int lo = pk & 0x1F;
                    const int hi = std::min(lo + cnt, cswx::kWeatherSlices);
                    for (int k = lo; k < hi; ++k)
                    {
                        uint8_t &dst = next.clc_slice[static_cast<size_t>(k) * npts + i];
                        if (pct > dst)
                            dst = pct;
                    }
                }
                clc_ok.fetch_add(1, std::memory_order_relaxed);
            }
            else if (j == job_h_snow)
            {
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, run_tag, "H_SNOW", 0, step_cur, tmp) && tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    snow_cur = std::move(tmp);
                    got_snow = true;
                }
            }
            else if (j == job_t2m)
            {
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, run_tag, "T_2M", 0, step_cur, tmp) && tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    t2m_cur = std::move(tmp);
                    got_t2m = true;
                }
            }
            else if (j == job_rh2m)
            {
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, run_tag, "RELHUM_2M", 0, step_cur, tmp) && tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    rh_cur = std::move(tmp);
                    got_rh = true;
                }
            }
            else if (j == job_u10m)
            {
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, run_tag, "U_10M", 0, step_cur, tmp) && tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    u10_cur = std::move(tmp);
                    got_u10 = true;
                }
            }
            else if (j == job_v10m)
            {
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, run_tag, "V_10M", 0, step_cur, tmp) && tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    v10_cur = std::move(tmp);
                    got_v10 = true;
                }
            }
            else if (j == job_clct)
            {
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, run_tag, "CLCT", 0, step_cur, tmp) && tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    clct_cur = std::move(tmp);
                    got_clct = true;
                }
            }
            else
            {
                const int sidx = prec_download_slots[j - job_prec_base];
                const auto &req = prec_slots[static_cast<size_t>(sidx)];
                std::vector<float> tmp;
                if (download_and_decode(hConn, dom, req.tag, "TOT_PREC", 0, format_step_file(req.hr), tmp) &&
                    tmp.size() == npts)
                {
                    const std::lock_guard lk(merge_mtx);
                    prec_slots[static_cast<size_t>(sidx)].data = std::move(tmp);
                    prec_slots[static_cast<size_t>(sidx)].valid = true;
                }
            }
        }
        WinHttpCloseHandle(hConn);
    };

    std::vector<std::thread> pool;
    pool.reserve(kDownloadWorkers);
    for (int t = 0; t < kDownloadWorkers; ++t)
        pool.emplace_back(worker_fn);
    for (auto &th : pool)
        th.join();

    if (should_abort() || clc_ok.load() == 0)
        return false;

    for (const auto &ps : prec_slots)
    {
        if (ps.valid && !ps.from_cache && ps.hr > 0)
            put_tot_cache(dom, ps.cyc, ps.hr, ps.data);
    }

    int contig_bins = 0;
    for (int b = 0; b < num_bins; ++b)
    {
        const int rs = bins[static_cast<size_t>(b)].right_slot;
        const int ls = bins[static_cast<size_t>(b)].left_slot;
        if (rs < 0 || ls < 0 || !prec_slots[static_cast<size_t>(rs)].valid || !prec_slots[static_cast<size_t>(ls)].valid)
            break;
        const auto &rdat = prec_slots[static_cast<size_t>(rs)].data;
        const auto &ldat = prec_slots[static_cast<size_t>(ls)].data;
        auto &dst = next.past_rain_mm[static_cast<size_t>(b)];
        dst.resize(npts);
        for (size_t i = 0; i < npts; ++i)
            dst[i] = std::max(0.0f, rdat[i] - ldat[i]);
        contig_bins = b + 1;
    }
    next.past_hours = contig_bins;
    if (contig_bins > 0)
    {
        const float inv_dt = (fcst_hr > 78) ? (1.0f / static_cast<float>(step_h)) : 1.0f;
        for (size_t i = 0; i < npts; ++i)
            next.prate_mmh[i] = next.past_rain_mm[0][i] * inv_dt;
        next.has_prate = true;
    }

    if (got_snow)
    {
        next.snow_m = std::move(snow_cur);
        next.has_snow = true;
    }

    if (got_t2m && got_rh && got_u10 && got_v10)
    {
        next.temp_c.resize(npts);
        next.rh_pct.resize(npts);
        next.wind_ms.resize(npts);
        next.clct_pct.resize(npts);
        for (size_t i = 0; i < npts; ++i)
        {
            next.temp_c[i] = t2m_cur[i] - 273.15f;
            next.rh_pct[i] = std::clamp(rh_cur[i], 0.0f, 100.0f);
            next.wind_ms[i] = std::hypot(u10_cur[i], v10_cur[i]);
            next.clct_pct[i] = got_clct ? std::clamp(clct_cur[i], 0.0f, 100.0f) : 50.0f;
        }
        next.has_surface_met = true;
    }

    next.ready = true;
    const bool has_prate = next.has_prate;
    const bool has_snow = next.has_snow;
    const bool has_met = next.has_surface_met;
    const int ph = next.past_hours;
    out = std::move(next);
    emit_log(std::string("dwd-icon: ") + (dom == Domain::Eu ? "ICON-EU (~6.5 km)" : "ICON-Global (~13 km)") +
             " ready (" + std::to_string(clc_ok.load()) + "/" + std::to_string(n_lvls) + " levels" +
             (has_prate ? ", +TOT_PREC" : "") + (ph > 0 ? ("(" + std::to_string(ph) + "h)") : "") +
             (has_snow ? ", +H_SNOW" : "") + (has_met ? ", +MET" : "") + ", " + run_tag + " f" + fstr + ")");
    return true;
}

int64_t current_target_utc_s()
{
    if (g_historical && g_sim_utc_s >= 0)
        return g_sim_utc_s;
    return static_cast<int64_t>(std::time(nullptr));
}

void worker()
{
    HINTERNET hSession =
        WinHttpOpen(L"ClearStreamWX/0.4.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession)
    {
        emit_log("dwd-icon: WinHttpOpen failed");
        return;
    }

    for (;;)
    {
        bool active = false;
        Domain dom = Domain::Global;
        int64_t target_s = 0;
        bool need_prev = false;
        bool need_next = false;
        int64_t want_cycle = 0;
        int want_next_hr = -1;
        std::string want_tag;
        bool have_prev = false;
        bool recently_failed = false;

        {
            std::unique_lock lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::seconds(2), [] {
                if (!g_running)
                    return true;
                if (!g_active)
                    return false;
                const Domain d = desired_domain(g_use_eu, g_pos_lat, g_pos_lon);
                const int64_t t = current_target_utc_s();
                const int step_h = (g_prev.ready && g_prev.fcst_hr >= 78) ? 3 : 1;
                const int64_t grace_s = g_historical ? 0LL : 60LL;
                const bool domain_mismatch = g_prev.ready && g_prev.domain != d;
                const bool stale =
                    !g_prev.ready || domain_mismatch || t < (g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr) * 3600LL) ||
                    t >= (g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr + step_h) * 3600LL + grace_s);
                return stale;
            });
            if (!g_running)
                break;
            active = g_active;
            if (!active)
            {
                g_fetching_primary.store(false, std::memory_order_relaxed);
                continue;
            }

            dom = desired_domain(g_use_eu, g_pos_lat, g_pos_lon);
            target_s = current_target_utc_s();

            // Promote prefetched g_next if target advanced into its hour on the same domain
            if (g_prev.ready && g_next.ready && g_next.domain == dom && g_next.cycle_utc_s == g_prev.cycle_utc_s)
            {
                const int64_t next_t = g_next.cycle_utc_s + static_cast<int64_t>(g_next.fcst_hr) * 3600LL;
                if (target_s >= next_t && target_s < next_t + (g_next.fcst_hr >= 78 ? 3 : 1) * 3600LL)
                {
                    g_prev = std::move(g_next);
                    g_next = g_prefetch.ready ? std::move(g_prefetch) : Snapshot{};
                    g_prefetch = Snapshot{};
                    g_snap_ready.store(true, std::memory_order_release);
                    g_data_seq.fetch_add(1, std::memory_order_release);
                }
            }

            if (g_prev.ready)
            {
                const int64_t prev_t = g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr) * 3600LL;
                const int step_h = (g_prev.fcst_hr >= 78) ? 3 : 1;
                const int64_t grace_s = g_historical ? 0LL : 300LL;
                if (g_prev.domain != dom || target_s < prev_t ||
                    target_s >= prev_t + static_cast<int64_t>(step_h) * 3600LL + grace_s)
                {
                    need_prev = true;
                }
                else
                {
                    have_prev = true;
                    g_snap_ready.store(true, std::memory_order_release);
                    g_fetching_primary.store(false, std::memory_order_relaxed);
                    const int nh = g_prev.fcst_hr + step_h;
                    if (nh <= 120 && (!g_next.ready || g_next.domain != dom || g_next.cycle_utc_s != g_prev.cycle_utc_s ||
                                      g_next.fcst_hr != nh))
                    {
                        need_next = true;
                        want_cycle = g_prev.cycle_utc_s;
                        want_next_hr = nh;
                        want_tag = g_prev.run_tag;
                    }
                }
            }
            else
            {
                need_prev = true;
            }

            if (need_next && dom == g_failed_domain && want_cycle == g_failed_cycle_utc_s &&
                want_next_hr == g_failed_fcst_hr && GetTickCount64() - g_failed_tick < 60000ULL)
            {
                need_next = false;
                recently_failed = true;
            }
        }

        if (!need_prev && !need_next)
        {
            if (recently_failed)
                std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }

        auto should_abort = [&]() {
            const std::lock_guard lk(g_mutex);
            if (!g_running || !g_active)
                return true;
            if (desired_domain(g_use_eu, g_pos_lat, g_pos_lon) != dom)
                return true;
            if (g_historical && std::abs(current_target_utc_s() - target_s) >= 3600LL)
                return true;
            return false;
        };

        StaticGrid &sg = (dom == Domain::Eu) ? g_eu_static : g_gl_static;

        if (need_prev)
        {
            g_fetching_primary.store(true, std::memory_order_relaxed);
            std::string tag;
            int64_t cyc = 0;
            int hr = -1;
            if (!find_best_cycle(hSession, dom, target_s, tag, cyc, hr))
            {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                continue;
            }
            Snapshot dl;
            if (fetch_snapshot(hSession, dom, cyc, hr, tag, sg, dl, should_abort))
            {
                const std::lock_guard lock(g_mutex);
                if (desired_domain(g_use_eu, g_pos_lat, g_pos_lon) == dom)
                {
                    g_prev = std::move(dl);
                    g_next = Snapshot{};
                    g_prefetch = Snapshot{};
                    g_snap_ready.store(true, std::memory_order_release);
                    g_fetching_primary.store(false, std::memory_order_relaxed);
                    g_data_seq.fetch_add(1, std::memory_order_release);
                }
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::seconds(3));
            }
        }
        else if (need_next && have_prev)
        {
            if (!cycle_step_available(hSession, dom, want_tag, want_next_hr))
            {
                const std::lock_guard lock(g_mutex);
                g_failed_domain = dom;
                g_failed_cycle_utc_s = want_cycle;
                g_failed_fcst_hr = want_next_hr;
                g_failed_tick = GetTickCount64();
                continue;
            }
            Snapshot dl;
            if (fetch_snapshot(hSession, dom, want_cycle, want_next_hr, want_tag, sg, dl, should_abort))
            {
                const std::lock_guard lock(g_mutex);
                if (desired_domain(g_use_eu, g_pos_lat, g_pos_lon) == dom)
                {
                    g_next = std::move(dl);
                    g_data_seq.fetch_add(1, std::memory_order_release);
                }
            }
            else
            {
                const std::lock_guard lock(g_mutex);
                g_failed_domain = dom;
                g_failed_cycle_utc_s = want_cycle;
                g_failed_fcst_hr = want_next_hr;
                g_failed_tick = GetTickCount64();
            }
        }
    }

    WinHttpCloseHandle(hSession);
}

size_t find_nearest_icosahedral(const StaticGrid &sg, double lat_deg, double lon_deg)
{
    const double la = std::clamp(lat_deg, -90.0, 90.0) * kDegToRad;
    const double lo = lon_deg * kDegToRad;
    const double c_la = std::cos(la);
    const float vx = static_cast<float>(c_la * std::cos(lo));
    const float vy = static_cast<float>(c_la * std::sin(lo));
    const float vz = static_cast<float>(std::sin(la));

    const double lw = wrap_lon_180(lon_deg) + 180.0;
    const int bx0 = std::clamp(static_cast<int>(lw / kBucketStepDeg), 0, kBucketLonN - 1);
    const int by0 = std::clamp(static_cast<int>((lat_deg + 90.0) / kBucketStepDeg), 0, kBucketLatN - 1);

    const int dx_lim = std::min(60, static_cast<int>(std::ceil(2.0 / std::max(0.05, std::cos(lat_deg * kDegToRad)))));
    size_t best_idx = 0;
    float best_dot = -2.0f;
    for (int dy = -2; dy <= 2; ++dy)
    {
        const int by = std::clamp(by0 + dy, 0, kBucketLatN - 1);
        for (int dx = -dx_lim; dx <= dx_lim; ++dx)
        {
            int bx = (bx0 + dx) % kBucketLonN;
            if (bx < 0)
                bx += kBucketLonN;
            const size_t b = static_cast<size_t>(by) * kBucketLonN + static_cast<size_t>(bx);
            const uint32_t beg = sg.bucket_offsets[b];
            const uint32_t end = sg.bucket_offsets[b + 1];
            for (uint32_t k = beg; k < end; ++k)
            {
                const uint32_t idx = sg.bucket_cells[k];
                const float d = vx * sg.ux[idx] + vy * sg.uy[idx] + vz * sg.uz[idx];
                if (d > best_dot)
                {
                    best_dot = d;
                    best_idx = idx;
                }
            }
        }
    }
    return best_idx;
}
} // namespace

void start(LogFn log_fn)
{
    const std::lock_guard lock(g_mutex);
    if (g_running)
        return;
    g_log = std::move(log_fn);
    g_running = true;
    g_thread = std::thread(worker);
}

void stop()
{
    {
        const std::lock_guard lock(g_mutex);
        if (!g_running)
            return;
        g_running = false;
        g_active = false;
    }
    g_cv.notify_all();
    if (g_thread.joinable())
        g_thread.join();
}

void set_active(bool active, bool use_eu, double lat_deg, double lon_deg)
{
    bool wake = false;
    {
        const std::lock_guard lock(g_mutex);
        const bool ch = (g_active != active) || (g_use_eu != use_eu);
        g_active = active;
        g_use_eu = use_eu;
        if (std::isfinite(lat_deg) && std::isfinite(lon_deg))
        {
            const Domain old_d = desired_domain(g_use_eu, g_pos_lat, g_pos_lon);
            g_pos_lat = lat_deg;
            g_pos_lon = lon_deg;
            if (active && desired_domain(g_use_eu, g_pos_lat, g_pos_lon) != old_d)
                wake = true;
        }
        if (ch && active)
            wake = true;
    }
    if (wake)
        g_cv.notify_one();
}

void set_params(float scatter, float cell_blend, float grid_smooth)
{
    const std::lock_guard lock(g_mutex);
    g_scatter = std::clamp(scatter, 0.0f, 1.0f);
    g_cell_blend = std::clamp(cell_blend, 0.0f, 1.0f);
    g_grid_smooth = std::clamp(grid_smooth, 0.0f, 1.0f);
}

void set_time(int64_t sim_utc_s, bool historical)
{
    bool wake = false;
    {
        const std::lock_guard lock(g_mutex);
        const bool ch = (g_historical != historical) || (historical && std::abs(sim_utc_s - g_sim_utc_s) >= 60);
        g_sim_utc_s = sim_utc_s;
        g_historical = historical;
        if (ch && g_active)
            wake = true;
    }
    if (wake)
        g_cv.notify_one();
}

uint64_t data_version()
{
    return g_data_seq.load(std::memory_order_acquire);
}

bool is_ready()
{
    return g_snap_ready.load(std::memory_order_acquire);
}

bool is_fetching()
{
    return g_fetching_primary.load(std::memory_order_relaxed);
}

bool fill_grid_table(double lat_deg, double lon_deg, uint8_t *out, bool apply_smooth)
{
    std::memset(out, 0, kMaxGridTableBytes);
    if (!std::isfinite(lat_deg) || !std::isfinite(lon_deg))
        return false;

    const std::lock_guard lock(g_mutex);
    if (!g_prev.ready)
        return false;

    const Domain dom = g_prev.domain;
    const int grid_n = (dom == Domain::Eu) ? kEuOutGridN : kGlOutGridN;
    const int half_grid = grid_n / 2;
    const double step_deg = (dom == Domain::Eu) ? kEuStepDeg : kGlOutStepDeg;
    const int n_lon_cells = static_cast<int>(std::lround(360.0 / step_deg));

    const int64_t target_s = current_target_utc_s();
    const int step_h = (g_prev.fcst_hr >= 78) ? 3 : 1;
    const bool have_pair = g_next.ready && g_next.domain == dom && g_next.cycle_utc_s == g_prev.cycle_utc_s &&
                           g_next.fcst_hr == g_prev.fcst_hr + step_h;
    const double span_s = static_cast<double>(step_h) * 3600.0;
    const double alpha =
        have_pair
            ? std::clamp(static_cast<double>(target_s - (g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr) * 3600LL)) /
                             span_s,
                         0.0, 1.0)
            : 0.0;

    const int max_lat_i = static_cast<int>(std::lround(90.0 / step_deg));
    const int clat = std::clamp(static_cast<int>(std::lround(lat_deg / step_deg)), -max_lat_i, max_lat_i);
    const int clon = static_cast<int>(std::lround(lon_deg / step_deg));

    const bool have_snow = g_prev.has_snow || (have_pair && g_next.has_snow);
    const uint32_t header[4] = { kGridMagic, static_cast<uint32_t>(grid_n), static_cast<uint32_t>(kGridSlices),
                               have_snow ? 1u : 0u };
    const float params0[4] = { static_cast<float>(clon), static_cast<float>(clat), static_cast<float>(half_grid),
                               static_cast<float>(1.0 / step_deg) };
    const float params1[4] = { g_scatter, g_cell_blend, static_cast<float>(n_lon_cells),
                               static_cast<float>(4.0 * step_deg) };
    const float params2[4] = { g_grid_smooth, 0.0f, 0.0f, 0.0f };

    std::memcpy(out + 0, header, sizeof(header));
    std::memcpy(out + 16, params0, sizeof(params0));
    std::memcpy(out + 32, params1, sizeof(params1));
    std::memcpy(out + 48, params2, sizeof(params2));

    const StaticGrid &sg = (dom == Domain::Eu) ? g_eu_static : g_gl_static;
    if (!sg.ready)
        return false;

    const size_t npts = g_prev.npts;
    for (int gy = 0; gy < grid_n; ++gy)
    {
        const double cell_lat = (clat + (gy - half_grid)) * step_deg;
        for (int gx = 0; gx < grid_n; ++gx)
        {
            const double cell_lon = (clon + (gx - half_grid)) * step_deg;
            const size_t pt = find_nearest_icosahedral(sg, cell_lat, cell_lon);

            const size_t cell_idx = static_cast<size_t>(gy) * grid_n + static_cast<size_t>(gx);
            float *dst = reinterpret_cast<float *>(out + 64 + cell_idx * kGridCellFloats * sizeof(float));
            for (int k = 0; k < kGridSlices; ++k)
            {
                const size_t idx = static_cast<size_t>(k) * npts + pt;
                const double a = static_cast<double>(g_prev.clc_slice[idx]);
                const double pct = have_pair ? (a + alpha * (static_cast<double>(g_next.clc_slice[idx]) - a)) : a;
                dst[k] = static_cast<float>(cover_pct_to_c(pct));
            }
            float prate = 0.0f;
            if (g_prev.has_prate && have_pair && g_next.has_prate)
                prate = static_cast<float>(g_prev.prate_mmh[pt] + alpha * (g_next.prate_mmh[pt] - g_prev.prate_mmh[pt]));
            else if (have_pair && g_next.has_prate)
                prate = g_next.prate_mmh[pt];
            else if (g_prev.has_prate)
                prate = g_prev.prate_mmh[pt];
            dst[kGridSlices] = prate;
            float snow_m = 0.0f;
            if (g_prev.has_snow && have_pair && g_next.has_snow)
                snow_m = static_cast<float>(g_prev.snow_m[pt] + alpha * (g_next.snow_m[pt] - g_prev.snow_m[pt]));
            else if (have_pair && g_next.has_snow)
                snow_m = g_next.snow_m[pt];
            else if (g_prev.has_snow)
                snow_m = g_prev.snow_m[pt];
            dst[kGridSlices + 1] = std::max(0.0f, snow_m);
        }
    }
    if (apply_smooth)
        cswx::smooth_grid_slices(out, grid_n, kGridSlices, kGridCellFloats, g_grid_smooth);
    return true;
}

bool sample_columns(const float *lats, const float *lons, size_t count, float *out_cols)
{
    if (!lats || !lons || !out_cols || count == 0)
        return false;
    const std::lock_guard lock(g_mutex);
    if (!g_prev.ready)
        return false;
    const Domain dom = g_prev.domain;
    const StaticGrid &sg = (dom == Domain::Eu) ? g_eu_static : g_gl_static;
    if (!sg.ready)
        return false;

    const int64_t target_s = current_target_utc_s();
    const int step_h = (g_prev.fcst_hr >= 78) ? 3 : 1;
    const bool have_pair = g_next.ready && g_next.domain == dom && g_next.cycle_utc_s == g_prev.cycle_utc_s &&
                           g_next.fcst_hr == g_prev.fcst_hr + step_h;
    const double span_s = static_cast<double>(step_h) * 3600.0;
    const double alpha =
        have_pair
            ? std::clamp(static_cast<double>(target_s - (g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr) * 3600LL)) /
                             span_s,
                         0.0, 1.0)
            : 0.0;
    const size_t npts = g_prev.npts;
    for (size_t i = 0; i < count; ++i)
    {
        float *dst = out_cols + i * kGridCellFloats;
        if (!std::isfinite(lats[i]) || !std::isfinite(lons[i]))
        {
            std::memset(dst, 0, sizeof(float) * kGridCellFloats);
            continue;
        }
        const size_t pt = find_nearest_icosahedral(sg, lats[i], lons[i]);
        for (int k = 0; k < kGridSlices; ++k)
        {
            const size_t idx = static_cast<size_t>(k) * npts + pt;
            const double a = static_cast<double>(g_prev.clc_slice[idx]);
            const double pct = have_pair ? (a + alpha * (static_cast<double>(g_next.clc_slice[idx]) - a)) : a;
            dst[k] = static_cast<float>(cover_pct_to_c(pct));
        }
        float prate = 0.0f;
        if (g_prev.has_prate && have_pair && g_next.has_prate)
            prate = static_cast<float>(g_prev.prate_mmh[pt] + alpha * (g_next.prate_mmh[pt] - g_prev.prate_mmh[pt]));
        else if (have_pair && g_next.has_prate)
            prate = g_next.prate_mmh[pt];
        else if (g_prev.has_prate)
            prate = g_prev.prate_mmh[pt];
        dst[kGridSlices] = prate;
        float snow_m = 0.0f;
        if (g_prev.has_snow && have_pair && g_next.has_snow)
            snow_m = static_cast<float>(g_prev.snow_m[pt] + alpha * (g_next.snow_m[pt] - g_prev.snow_m[pt]));
        else if (have_pair && g_next.has_snow)
            snow_m = g_next.snow_m[pt];
        else if (g_prev.has_snow)
            snow_m = g_prev.snow_m[pt];
        dst[kGridSlices + 1] = std::max(0.0f, snow_m);
    }
    return true;
}

bool query_surface_weather(double lat_deg, double lon_deg, int64_t sim_utc_s, SurfaceWeather &out)
{
    out = {};
    if (!std::isfinite(lat_deg) || !std::isfinite(lon_deg))
        return false;

    const std::lock_guard lock(g_mutex);
    if (!g_prev.ready)
        return false;

    const Domain dom = g_prev.domain;
    const StaticGrid &sg = (dom == Domain::Eu) ? g_eu_static : g_gl_static;
    if (!sg.ready)
        return false;

    const int64_t target_s = (sim_utc_s > 0 && g_historical) ? sim_utc_s : current_target_utc_s();
    const int step_h = (g_prev.fcst_hr >= 78) ? 3 : 1;
    const bool have_pair = g_next.ready && g_next.domain == dom && g_next.cycle_utc_s == g_prev.cycle_utc_s &&
                           g_next.fcst_hr == g_prev.fcst_hr + step_h;
    const double span_s = static_cast<double>(step_h) * 3600.0;
    const double alpha =
        have_pair
            ? std::clamp(static_cast<double>(target_s - (g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr) * 3600LL)) /
                             span_s,
                         0.0, 1.0)
            : 0.0;

    const size_t pt = find_nearest_icosahedral(sg, lat_deg, lon_deg);
    auto interp_val = [&](const std::vector<float> &a, bool ha, const std::vector<float> &b, bool hb, float def) {
        if (ha && have_pair && hb)
            return static_cast<float>(a[pt] + alpha * (b[pt] - a[pt]));
        if (have_pair && hb)
            return b[pt];
        if (ha)
            return a[pt];
        return def;
    };

    out.rain_now_mmh = interp_val(g_prev.prate_mmh, g_prev.has_prate, g_next.prate_mmh, g_next.has_prate, 0.0f);
    out.temp_c = interp_val(g_prev.temp_c, g_prev.has_surface_met, g_next.temp_c, g_next.has_surface_met, 15.0f);
    out.rh_pct = interp_val(g_prev.rh_pct, g_prev.has_surface_met, g_next.rh_pct, g_next.has_surface_met, 65.0f);
    out.wind_ms = interp_val(g_prev.wind_ms, g_prev.has_surface_met, g_next.wind_ms, g_next.has_surface_met, 3.0f);
    out.clct_pct = interp_val(g_prev.clct_pct, g_prev.has_surface_met, g_next.clct_pct, g_next.has_surface_met, 50.0f);
    auto sample_sfc_cloud = [&](const Snapshot &sn) -> float {
        if (!sn.ready || sn.clc_slice.size() < sn.npts * 3)
            return 0.0f;
        uint8_t best = 0;
        for (size_t s = 0; s < 3; ++s)
            best = std::max(best, sn.clc_slice[s * sn.npts + pt]);
        return std::clamp(static_cast<float>(best) * 0.01f, 0.0f, 1.0f);
    };
    const float sc0 = sample_sfc_cloud(g_prev);
    out.sfc_cloud = have_pair ? static_cast<float>(sc0 + alpha * (sample_sfc_cloud(g_next) - sc0)) : sc0;
    out.has_surface_met = g_prev.has_surface_met || (have_pair && g_next.has_surface_met);
    out.data_seq = g_data_seq.load(std::memory_order_acquire);
    const int64_t prev_t = g_prev.cycle_utc_s + static_cast<int64_t>(g_prev.fcst_hr) * 3600LL;
    const int64_t cover_grace_s = g_historical ? 60LL : 300LL;
    out.covers_target = (target_s >= prev_t - 60LL &&
                         target_s < prev_t + static_cast<int64_t>(step_h) * 3600LL + cover_grace_s);

    const Snapshot &hist_snap = (have_pair && g_next.past_hours > 0 && alpha > 0.5) ? g_next : g_prev;
    out.past_hours = hist_snap.past_hours;
    for (int b = 0; b < hist_snap.past_hours && b < 6; ++b)
    {
        if (hist_snap.past_rain_mm[static_cast<size_t>(b)].size() == hist_snap.npts)
            out.past_rain_mm[b] = hist_snap.past_rain_mm[static_cast<size_t>(b)][pt];
    }
    out.valid = true;
    return true;
}
} // namespace dwd_icon
