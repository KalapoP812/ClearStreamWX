#include "map_wx.h"

#include "settings_store.h"
#include "weather_grid.h"

#include <bzlib.h>
#include <openjpeg.h>
#include <libaec.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace map_wx
{
namespace
{
constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
constexpr double kGfsStep = 0.25;
constexpr int kGfsLonN = 1440;
constexpr int kGfsLatN = 721;
constexpr size_t kGfsPts = static_cast<size_t>(kGfsLonN) * kGfsLatN;

constexpr int kVertLevelsN = 20;
constexpr std::array<int, kVertLevelsN> kVertMb = {
    1000, 975, 950, 925, 900, 850, 800, 750, 700, 650, 600, 550, 500, 450, 400, 350, 300, 250, 200, 150
};
constexpr double kMercMaxLat = 85.05112877980659;

double lat_to_merc_y(double lat_deg)
{
    const double r = std::clamp(lat_deg, -kMercMaxLat, kMercMaxLat) * kDegToRad;
    return std::log(std::tan(0.7853981633974483096 + 0.5 * r));
}

double merc_y_to_lat(double my)
{
    return (2.0 * std::atan(std::exp(my)) - 1.5707963267948966192) / kDegToRad;
}

constexpr double kEuLatMin = 29.5;
constexpr double kEuLatMax = 70.5;
constexpr double kEuLonMin = -23.5;
constexpr double kEuLonMax = 45.0;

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

int32_t s32_signmag(const uint8_t *p)
{
    const uint32_t v = u32(p);
    const int32_t mag = static_cast<int32_t>(v & 0x7FFFFFFFu);
    return (v & 0x80000000u) ? -mag : mag;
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

struct MemStream
{
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

OPJ_SIZE_T mem_read(void *buf, OPJ_SIZE_T nb, void *user)
{
    auto *m = static_cast<MemStream *>(user);
    if (m->pos >= m->size)
        return static_cast<OPJ_SIZE_T>(-1);
    const size_t n = std::min(static_cast<size_t>(nb), m->size - m->pos);
    std::memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return static_cast<OPJ_SIZE_T>(n);
}

OPJ_OFF_T mem_skip(OPJ_OFF_T nb, void *user)
{
    auto *m = static_cast<MemStream *>(user);
    if (nb < 0)
    {
        const size_t b = static_cast<size_t>(-nb);
        m->pos = (b > m->pos) ? 0 : (m->pos - b);
    }
    else
    {
        m->pos = std::min(m->size, m->pos + static_cast<size_t>(nb));
    }
    return static_cast<OPJ_OFF_T>(m->pos);
}

OPJ_BOOL mem_seek(OPJ_OFF_T nb, void *user)
{
    auto *m = static_cast<MemStream *>(user);
    if (nb < 0 || static_cast<size_t>(nb) > m->size)
        return OPJ_FALSE;
    m->pos = static_cast<size_t>(nb);
    return OPJ_TRUE;
}

bool decode_j2k(const uint8_t *src, size_t len, std::vector<int32_t> &out)
{
    MemStream ms{ src, len, 0 };
    opj_stream_t *stream = opj_stream_default_create(OPJ_TRUE);
    if (!stream)
        return false;
    opj_stream_set_user_data(stream, &ms, nullptr);
    opj_stream_set_user_data_length(stream, static_cast<OPJ_UINT64>(len));
    opj_stream_set_read_function(stream, mem_read);
    opj_stream_set_skip_function(stream, mem_skip);
    opj_stream_set_seek_function(stream, mem_seek);

    opj_codec_t *codec = opj_create_decompress(OPJ_CODEC_J2K);
    if (!codec)
    {
        opj_stream_destroy(stream);
        return false;
    }
    opj_dparameters_t params;
    opj_set_default_decoder_parameters(&params);
    opj_setup_decoder(codec, &params);

    opj_image_t *img = nullptr;
    bool ok = opj_read_header(stream, codec, &img) && opj_decode(codec, stream, img) &&
              opj_end_decompress(codec, stream);
    if (ok && img && img->numcomps >= 1 && img->comps[0].data)
    {
        const size_t n = static_cast<size_t>(img->comps[0].w) * img->comps[0].h;
        out.assign(img->comps[0].data, img->comps[0].data + n);
    }
    else
    {
        ok = false;
    }
    if (img)
        opj_image_destroy(img);
    opj_destroy_codec(codec);
    opj_stream_destroy(stream);
    return ok;
}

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
    out.resize(std::max<size_t>(in_size * 3, 256u * 1024u));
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
    }
    BZ2_bzDecompressEnd(&strm);
    if (rc != BZ_STREAM_END)
        return false;
    out.resize(total);
    return true;
}

bool decode_grib2(const uint8_t *msg, size_t len, std::vector<float> &out, bool regular_latlon)
{
    if (len < 16 || std::memcmp(msg, "GRIB", 4) != 0)
        return false;

    uint32_t ni = 0, nj = 0, s3_npts = 0, n_data = 0;
    int32_t la1_udeg = 0;
    uint8_t scan_mode = 0, nbits = 0, ccsds_flags = 0, block_size = 16;
    uint16_t tmpl = 0, rsi = 128;
    float ref_val = 0.0f;
    int16_t bin_scale = 0, dec_scale = 0;
    const uint8_t *bitmap = nullptr;
    size_t bitmap_len = 0;
    const uint8_t *sec7 = nullptr;
    size_t sec7_len = 0;

    size_t p = 16;
    while (p + 4 <= len)
    {
        if (std::memcmp(msg + p, "7777", 4) == 0)
            break;
        if (p + 5 > len)
            return false;
        const uint32_t sec_len = u32(msg + p);
        const uint8_t sec_num = msg[p + 4];
        if (sec_len < 5 || p + sec_len > len)
            return false;
        if (sec_num == 3)
        {
            if (sec_len >= 10)
                s3_npts = u32(msg + p + 6);
            if (sec_len >= 72)
            {
                ni = u32(msg + p + 30);
                nj = u32(msg + p + 34);
                la1_udeg = s32_signmag(msg + p + 46);
                scan_mode = msg[p + 71];
            }
        }
        else if (sec_num == 5 && sec_len >= 20)
        {
            n_data = u32(msg + p + 5);
            tmpl = u16(msg + p + 9);
            ref_val = f32_be(msg + p + 11);
            bin_scale = s16_signmag(msg + p + 15);
            dec_scale = s16_signmag(msg + p + 17);
            nbits = msg[p + 19];
            if (tmpl == 42 && sec_len >= 25)
            {
                ccsds_flags = msg[p + 21];
                block_size = msg[p + 22];
                rsi = u16(msg + p + 23);
            }
        }
        else if (sec_num == 6 && sec_len >= 6 && msg[p + 5] == 0)
        {
            bitmap = msg + p + 6;
            bitmap_len = sec_len - 6;
        }
        else if (sec_num == 7)
        {
            sec7 = msg + p + 5;
            sec7_len = sec_len - 5;
        }
        p += sec_len;
    }

    const double bpow = std::ldexp(1.0, bin_scale);
    const double dpow = std::pow(10.0, -dec_scale);
    const size_t total_pts = regular_latlon ? (static_cast<size_t>(ni) * nj) : (s3_npts ? s3_npts : n_data);
    if (total_pts == 0)
        return false;

    std::vector<float> vals(total_pts, 0.0f);
    if (tmpl == 40 && nbits > 0 && sec7 && sec7_len > 0)
    {
        std::vector<int32_t> smp;
        if (!decode_j2k(sec7, sec7_len, smp))
            return false;
        size_t si = 0;
        for (size_t idx = 0; idx < total_pts; ++idx)
        {
            if (bitmap)
            {
                const size_t byte_i = idx >> 3;
                if (byte_i >= bitmap_len || ((bitmap[byte_i] >> (7 - (idx & 7))) & 1) == 0)
                    continue;
            }
            if (si < smp.size())
                vals[idx] = static_cast<float>((ref_val + smp[si++] * bpow) * dpow);
        }
    }
    else if (tmpl == 42 && nbits > 0 && sec7 && sec7_len > 0)
    {
        if (nbits > 32)
            return false;
        size_t bps = 1;
        if (nbits > 16)
            bps = (nbits <= 24 && (ccsds_flags & AEC_DATA_3BYTE) != 0) ? 3 : 4;
        else if (nbits > 8)
            bps = 2;

        std::vector<uint8_t> raw(static_cast<size_t>(n_data) * bps, 0);
        aec_stream strm = {};
        strm.bits_per_sample = nbits;
        strm.block_size = block_size ? block_size : 16;
        strm.rsi = rsi ? rsi : 128;
        strm.flags = ccsds_flags;
        strm.next_in = sec7;
        strm.avail_in = sec7_len;
        strm.next_out = raw.data();
        strm.avail_out = raw.size();
        if (aec_decode_init(&strm) != AEC_OK)
            return false;
        const int rc = aec_decode(&strm, AEC_FLUSH);
        aec_decode_end(&strm);
        if (rc != AEC_OK || strm.total_out < raw.size())
            return false;

        const bool msb = (ccsds_flags & AEC_DATA_MSB) != 0;
        const bool is_signed = (ccsds_flags & AEC_DATA_SIGNED) != 0;
        size_t si = 0;
        for (size_t idx = 0; idx < total_pts; ++idx)
        {
            if (bitmap)
            {
                const size_t byte_i = idx >> 3;
                if (byte_i >= bitmap_len || ((bitmap[byte_i] >> (7 - (idx & 7))) & 1) == 0)
                    continue;
            }
            if (si >= n_data)
                break;
            const uint8_t *src_p = raw.data() + si * bps;
            ++si;
            uint32_t uv = 0;
            if (msb)
            {
                for (size_t b = 0; b < bps; ++b)
                    uv = (uv << 8) | src_p[b];
            }
            else
            {
                for (size_t b = 0; b < bps; ++b)
                    uv |= (static_cast<uint32_t>(src_p[b]) << (b * 8));
            }
            double iv = static_cast<double>(uv);
            if (is_signed && nbits < 32 && (uv & (1u << (nbits - 1))))
                iv -= static_cast<double>(1ull << nbits);
            vals[idx] = static_cast<float>((ref_val + iv * bpow) * dpow);
        }
    }
    else if (tmpl == 2 || tmpl == 3)
    {
        uint32_t ng = 0, ref_glen = 0, last_glen = 0;
        uint8_t miss_mgmt = 0, ref_gw = 0, nbits_gw = 0, len_inc = 0, nbits_glen = 0, order_sd = 0, octets_sd = 0;
        size_t sp = 16;
        while (sp + 5 <= len && std::memcmp(msg + sp, "7777", 4) != 0)
        {
            const uint32_t sl = u32(msg + sp);
            if (sl < 5 || sp + sl > len)
                break;
            if (msg[sp + 4] == 5 && sl >= 47)
            {
                miss_mgmt = msg[sp + 22];
                ng = u32(msg + sp + 31);
                ref_gw = msg[sp + 35];
                nbits_gw = msg[sp + 36];
                ref_glen = u32(msg + sp + 37);
                len_inc = msg[sp + 41];
                last_glen = u32(msg + sp + 42);
                nbits_glen = msg[sp + 46];
                if (tmpl == 3 && sl >= 49)
                {
                    order_sd = msg[sp + 47];
                    octets_sd = msg[sp + 48];
                }
                break;
            }
            sp += sl;
        }
        if (ng == 0 || !sec7)
            return false;

        size_t bit_pos = 0;
        auto read_u = [&](uint8_t bits) -> uint32_t {
            uint32_t v = 0;
            for (uint8_t b = 0; b < bits; ++b)
            {
                const size_t byte_i = bit_pos >> 3;
                const uint8_t bit_i = 7 - (bit_pos & 7);
                if (byte_i < sec7_len)
                    v = (v << 1) | ((sec7[byte_i] >> bit_i) & 1u);
                ++bit_pos;
            }
            return v;
        };
        auto read_sd_signed = [&](uint8_t octets) -> int64_t {
            const uint8_t bits = static_cast<uint8_t>(octets * 8);
            if (bits == 0)
                return 0;
            uint64_t v = 0;
            for (uint8_t b = 0; b < bits; ++b)
            {
                const size_t byte_i = bit_pos >> 3;
                const uint8_t bit_i = 7 - (bit_pos & 7);
                if (byte_i < sec7_len)
                    v = (v << 1) | ((sec7[byte_i] >> bit_i) & 1ULL);
                ++bit_pos;
            }
            const uint64_t sign_bit = 1ULL << (bits - 1);
            const int64_t mag = static_cast<int64_t>(v & (sign_bit - 1ULL));
            return (v & sign_bit) ? -mag : mag;
        };
        auto align_byte = [&]() { bit_pos = (bit_pos + 7) & ~size_t(7); };

        int64_t g1 = 0, g2 = 0, h_min = 0;
        if (tmpl == 3 && order_sd > 0 && octets_sd > 0)
        {
            g1 = read_sd_signed(octets_sd);
            if (order_sd == 2)
                g2 = read_sd_signed(octets_sd);
            h_min = read_sd_signed(octets_sd);
            align_byte();
        }
        std::vector<uint32_t> g_ref(ng), g_wid(ng), g_len(ng);
        for (uint32_t g = 0; g < ng; ++g)
            g_ref[g] = read_u(nbits);
        align_byte();
        for (uint32_t g = 0; g < ng; ++g)
            g_wid[g] = read_u(nbits_gw) + ref_gw;
        align_byte();
        for (uint32_t g = 0; g < ng; ++g)
            g_len[g] = read_u(nbits_glen) * len_inc + ref_glen;
        g_len[ng - 1] = last_glen;
        align_byte();

        std::vector<int64_t> ivals;
        ivals.reserve(n_data);
        for (uint32_t g = 0; g < ng; ++g)
        {
            const uint8_t w = static_cast<uint8_t>(g_wid[g]);
            const uint32_t miss_val = (w > 0 && w < 32) ? ((1u << w) - 1u) : 0xFFFFFFFFu;
            for (uint32_t k = 0; k < g_len[g]; ++k)
            {
                const uint32_t d = (w > 0) ? read_u(w) : 0;
                if (miss_mgmt > 0 && w > 0 && d == miss_val)
                    ivals.push_back(0);
                else
                    ivals.push_back(static_cast<int64_t>(g_ref[g]) + static_cast<int64_t>(d));
            }
        }
        if (ivals.size() < n_data)
            return false;
        if (tmpl == 3 && order_sd == 1 && n_data >= 1)
        {
            ivals[0] = g1;
            for (size_t i = 1; i < n_data; ++i)
                ivals[i] = ivals[i - 1] + (ivals[i] + h_min);
        }
        else if (tmpl == 3 && order_sd == 2 && n_data >= 2)
        {
            ivals[0] = g1;
            ivals[1] = g2;
            for (size_t i = 2; i < n_data; ++i)
                ivals[i] = (ivals[i] + h_min) + 2 * ivals[i - 1] - ivals[i - 2];
        }
        size_t si = 0;
        for (size_t idx = 0; idx < total_pts; ++idx)
        {
            if (bitmap)
            {
                const size_t byte_i = idx >> 3;
                if (byte_i >= bitmap_len || ((bitmap[byte_i] >> (7 - (idx & 7))) & 1) == 0)
                    continue;
            }
            if (si < n_data)
                vals[idx] = static_cast<float>((ref_val + static_cast<double>(ivals[si++]) * bpow) * dpow);
        }
    }
    else if (tmpl == 0 && nbits > 0 && sec7)
    {
        size_t bit_pos = 0;
        for (size_t i = 0; i < n_data; ++i)
        {
            uint32_t uv = 0;
            for (uint8_t b = 0; b < nbits; ++b)
            {
                const size_t bp = bit_pos + b;
                const uint8_t bit = ((bp >> 3) < sec7_len) ? ((sec7[bp >> 3] >> (7 - (bp & 7))) & 1u) : 0u;
                uv = (uv << 1) | bit;
            }
            bit_pos += nbits;
            vals[i] = static_cast<float>((ref_val + static_cast<double>(uv) * bpow) * dpow);
        }
    }
    else if (nbits == 0)
    {
        std::fill(vals.begin(), vals.end(), static_cast<float>(ref_val * dpow));
    }
    else
    {
        return false;
    }

    if (!regular_latlon)
    {
        out = std::move(vals);
        return true;
    }
    out.assign(total_pts, 0.0f);
    const bool north_to_south = ((scan_mode & 0x40u) == 0) && (la1_udeg > 0);
    const bool boustrophedon = (scan_mode & 0x10u) != 0;
    for (uint32_t j = 0; j < nj; ++j)
    {
        const uint32_t iy = north_to_south ? (nj - 1 - j) : j;
        const bool rev = boustrophedon && ((j & 1u) != 0);
        for (uint32_t i = 0; i < ni; ++i)
        {
            const uint32_t ix = rev ? (ni - 1 - i) : i;
            out[static_cast<size_t>(iy) * ni + ix] = vals[static_cast<size_t>(j) * ni + i];
        }
    }
    return true;
}

bool http_get(HINTERNET hSess, const std::wstring &host, const std::wstring &path, std::vector<uint8_t> &out,
              const std::wstring &extra_headers = L"", bool head_only = false)
{
    out.clear();
    HINTERNET hConn = WinHttpConnect(hSess, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConn)
        return false;
    HINTERNET hReq = WinHttpOpenRequest(hConn, head_only ? L"HEAD" : L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq)
    {
        WinHttpCloseHandle(hConn);
        return false;
    }
    const LPCWSTR hdr = extra_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extra_headers.c_str();
    const DWORD hdr_len = extra_headers.empty() ? 0u : static_cast<DWORD>(extra_headers.size());
    bool ok = false;
    if (WinHttpSendRequest(hReq, hdr, hdr_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr))
    {
        DWORD status = 0, ssz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &ssz, WINHTTP_NO_HEADER_INDEX);
        if (status == 200 || status == 206)
        {
            ok = true;
            if (!head_only)
            {
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0)
                {
                    const size_t cur = out.size();
                    out.resize(cur + avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(hReq, out.data() + cur, avail, &got))
                        break;
                    out.resize(cur + got);
                }
            }
        }
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    return ok;
}

std::wstring utf8_w(const std::string &s)
{
    return std::wstring(s.begin(), s.end());
}

float pct_to_cover(float pct)
{
    if (!(pct > 10.0f))
        return 0.0f;
    return std::clamp((pct - 10.0f) / 90.0f, 0.0f, 1.0f);
}

// ---- Cached GFS Global Data ----
struct GfsGlobalSnap
{
    bool ready = false;
    int64_t cycle_utc_s = 0;
    int fcst_hr = 0;
    std::vector<float> low;
    std::vector<float> med;
    std::vector<float> high;
    std::vector<float> total;
    std::vector<float> prate;
    std::vector<float> snow;
    bool has_vert = false;
    std::array<std::vector<float>, kVertLevelsN> tcdc_lvl;
    std::array<std::vector<float>, kVertLevelsN> hgt_lvl;
};

// ---- Cached ICON Coordinates & Snapshots ----
constexpr int kIconVertN = 18;
constexpr int kIconEuVertLvls[kIconVertN] = { 72, 69, 66, 63, 60, 56, 52, 48, 44, 40, 36, 32, 28, 25, 22, 19, 16, 14 };
constexpr int kIconGlVertLvls[kIconVertN] = { 118, 115, 112, 108, 104, 100, 96, 92, 88, 84, 80, 76, 72, 68, 64, 61, 58, 55 };

struct IconGridCoords
{
    bool ready = false;
    bool hhl_ready = false;
    size_t npts = 0;
    std::vector<float> ux, uy, uz;
    static constexpr int kLonN = 1440;
    static constexpr int kLatN = 720;
    std::vector<uint32_t> offsets;
    std::vector<uint32_t> cells;
    std::array<std::vector<uint16_t>, kIconVertN> hhl_m;
};

struct IconSnap
{
    bool ready = false;
    bool is_eu = false;
    bool has_vert = false;
    int64_t cycle_utc_s = 0;
    int fcst_hr = 0;
    std::string run_tag;
    size_t npts = 0;
    std::vector<float> low, med, high, total, prate, snow;
    std::array<std::vector<uint8_t>, kIconVertN> clc_lvl;
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_thread;
bool g_running = false;
int g_cfg_provider = 0;
bool g_cfg_eu = true;
int64_t g_cfg_utc = -1;
double g_focus_lat = 47.0;
double g_focus_lon = 10.0;
double g_focus_zoom = 5.0;
std::function<void()> g_notify_cb;

std::atomic<uint64_t> g_data_seq{0};
std::atomic<bool> g_fetching{false};

GfsGlobalSnap g_gfs;
IconGridCoords g_icon_gl_coords, g_icon_eu_coords;
IconSnap g_icon_gl, g_icon_eu;

void build_coord_buckets(IconGridCoords &c, const std::vector<float> &lats, const std::vector<float> &lons)
{
    const size_t n = lats.size();
    c.npts = n;
    c.ux.resize(n);
    c.uy.resize(n);
    c.uz.resize(n);
    const size_t nb = static_cast<size_t>(IconGridCoords::kLonN) * IconGridCoords::kLatN;
    std::vector<uint32_t> counts(nb, 0);
    std::vector<uint32_t> cell_b(n);
    for (size_t i = 0; i < n; ++i)
    {
        const double la = std::clamp<double>(lats[i], -89.999, 89.999);
        const double lo = wrap_lon_180(lons[i]);
        const double lar = la * kDegToRad;
        const double lor = lo * kDegToRad;
        c.ux[i] = static_cast<float>(std::cos(lar) * std::cos(lor));
        c.uy[i] = static_cast<float>(std::cos(lar) * std::sin(lor));
        c.uz[i] = static_cast<float>(std::sin(lar));
        const int bx = std::clamp(static_cast<int>((lo + 180.0) * 4.0), 0, IconGridCoords::kLonN - 1);
        const int by = std::clamp(static_cast<int>((la + 90.0) * 4.0), 0, IconGridCoords::kLatN - 1);
        const uint32_t b = static_cast<uint32_t>(by) * IconGridCoords::kLonN + static_cast<uint32_t>(bx);
        cell_b[i] = b;
        counts[b]++;
    }
    c.offsets.assign(nb + 1, 0);
    for (size_t b = 0; b < nb; ++b)
        c.offsets[b + 1] = c.offsets[b] + counts[b];
    c.cells.resize(n);
    std::vector<uint32_t> curs(c.offsets.begin(), c.offsets.begin() + nb);
    for (size_t i = 0; i < n; ++i)
        c.cells[curs[cell_b[i]]++] = static_cast<uint32_t>(i);
    c.ready = true;
}

size_t find_nearest_icon(const IconGridCoords &c, double lat_deg, double lon_deg)
{
    const double la = std::clamp(lat_deg, -89.999, 89.999);
    const double lo = wrap_lon_180(lon_deg);
    const double lar = la * kDegToRad;
    const double lor = lo * kDegToRad;
    const float vx = static_cast<float>(std::cos(lar) * std::cos(lor));
    const float vy = static_cast<float>(std::cos(lar) * std::sin(lor));
    const float vz = static_cast<float>(std::sin(lar));

    const int bx0 = std::clamp(static_cast<int>((lo + 180.0) * 4.0), 0, IconGridCoords::kLonN - 1);
    const int by0 = std::clamp(static_cast<int>((la + 90.0) * 4.0), 0, IconGridCoords::kLatN - 1);
    const int dx_lim = std::min(40, static_cast<int>(std::ceil(2.0 / std::max(0.08, std::cos(lar)))));
    size_t best = 0;
    float best_dot = -2.0f;
    for (int dy = -2; dy <= 2; ++dy)
    {
        const int by = std::clamp(by0 + dy, 0, IconGridCoords::kLatN - 1);
        for (int dx = -dx_lim; dx <= dx_lim; ++dx)
        {
            int bx = (bx0 + dx) % IconGridCoords::kLonN;
            if (bx < 0)
                bx += IconGridCoords::kLonN;
            const size_t b = static_cast<size_t>(by) * IconGridCoords::kLonN + static_cast<size_t>(bx);
            for (uint32_t k = c.offsets[b]; k < c.offsets[b + 1]; ++k)
            {
                const uint32_t idx = c.cells[k];
                const float d = vx * c.ux[idx] + vy * c.uy[idx] + vz * c.uz[idx];
                if (d > best_dot)
                {
                    best_dot = d;
                    best = idx;
                }
            }
        }
    }
    return best;
}

bool ensure_icon_coords(HINTERNET hSess, bool eu, IconGridCoords &c)
{
    if (c.ready)
        return true;
    const auto cache_path = cswx::data_dir() / (eu ? "map_eu_coords.bin" : "map_gl_coords.bin");
    {
        std::ifstream in(cache_path, std::ios::binary);
        if (in.is_open())
        {
            uint32_t hdr[2] = {};
            in.read(reinterpret_cast<char *>(hdr), 8);
            if (hdr[0] == kMapMagic && hdr[1] > 1000 && hdr[1] < 20000000u)
            {
                std::vector<float> lats(hdr[1]), lons(hdr[1]);
                in.read(reinterpret_cast<char *>(lats.data()), static_cast<std::streamsize>(hdr[1]) * 4);
                in.read(reinterpret_cast<char *>(lons.data()), static_cast<std::streamsize>(hdr[1]) * 4);
                if (in.good())
                {
                    build_coord_buckets(c, lats, lons);
                    return true;
                }
            }
        }
    }

    const std::string mod = eu ? "icon-eu" : "icon";
    const std::string p_lat = "/weather/nwp/v1/m/" + mod + "/p/CLAT/r/0000-00-00T00%3A00/s/PT000H00M.grib2";
    const std::string p_lon = "/weather/nwp/v1/m/" + mod + "/p/CLON/r/0000-00-00T00%3A00/s/PT000H00M.grib2";
    // Find latest valid run tag for CLAT/CLON
    const time_t now_t = std::time(nullptr);
    const int64_t now_s = static_cast<int64_t>(now_t);
    const int64_t cyc_base = (now_s / 21600LL) * 21600LL;
    std::string run_tag;
    for (int back = 0; back < 4; ++back)
    {
        const time_t ct = static_cast<time_t>(cyc_base - back * 21600LL);
        struct tm g = {};
        if (gmtime_s(&g, &ct) != 0)
            continue;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d%%3A00", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday,
                      g.tm_hour);
        std::vector<uint8_t> dummy;
        const std::string tp = "/weather/nwp/v1/m/" + mod + "/p/CLCT/r/" + buf + "/s/PT000H00M.grib2";
        if (http_get(hSess, L"opendata.dwd.de", utf8_w(tp), dummy, L"", true))
        {
            run_tag = buf;
            break;
        }
    }
    if (run_tag.empty())
        return false;

    std::vector<uint8_t> bz_lat, bz_lon, g_lat, g_lon;
    const std::wstring host = L"opendata.dwd.de";
    if (!http_get(hSess, host, utf8_w("/weather/nwp/v1/m/" + mod + "/p/CLAT/r/" + run_tag + "/s/PT000H00M.grib2"),
                  bz_lat) ||
        !http_get(hSess, host, utf8_w("/weather/nwp/v1/m/" + mod + "/p/CLON/r/" + run_tag + "/s/PT000H00M.grib2"),
                  bz_lon))
        return false;
    // DWD /v1 API files may be raw GRIB2 or bzip2; try direct decode then bz2
    std::vector<float> lats, lons;
    auto dec_any = [](const std::vector<uint8_t> &raw, std::vector<float> &vals) -> bool {
        if (raw.size() >= 4 && std::memcmp(raw.data(), "GRIB", 4) == 0)
            return decode_grib2(raw.data(), raw.size(), vals, false);
        std::vector<uint8_t> dec;
        return decompress_bz2(raw.data(), raw.size(), dec) && decode_grib2(dec.data(), dec.size(), vals, false);
    };
    if (!dec_any(bz_lat, lats) || !dec_any(bz_lon, lons) || lats.size() != lons.size() || lats.empty())
        return false;

    {
        std::ofstream out(cache_path, std::ios::binary | std::ios::trunc);
        if (out.is_open())
        {
            const uint32_t hdr[2] = { kMapMagic, static_cast<uint32_t>(lats.size()) };
            out.write(reinterpret_cast<const char *>(hdr), 8);
            out.write(reinterpret_cast<const char *>(lats.data()), static_cast<std::streamsize>(lats.size()) * 4);
            out.write(reinterpret_cast<const char *>(lons.data()), static_cast<std::streamsize>(lons.size()) * 4);
        }
    }
    build_coord_buckets(c, lats, lons);
    return true;
}

bool fetch_gfs_cycle(HINTERNET hSess, int64_t target_s)
{
    const int64_t now_s = static_cast<int64_t>(std::time(nullptr));
    const int64_t use_t = (target_s > 0) ? std::min(target_s, now_s) : now_s;
    const int64_t base_cyc = (use_t / 21600LL) * 21600LL;

    int64_t cyc = 0;
    int hr = 0;
    std::vector<uint8_t> idx_bytes;
    std::wstring grib_path;
    for (int back = 0; back < 6; ++back)
    {
        const int64_t c = base_cyc - back * 21600LL;
        const int fhr = std::clamp(static_cast<int>((use_t - c) / 3600LL), 1, 120);
        const time_t ct = static_cast<time_t>(c);
        struct tm g = {};
        if (gmtime_s(&g, &ct) != 0)
            continue;
        char pbuf[128];
        std::snprintf(pbuf, sizeof(pbuf), "/gfs.%04d%02d%02d/%02d/atmos/gfs.t%02dz.pgrb2.0p25.f%03d",
                      g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_hour, fhr);
        if (http_get(hSess, L"noaa-gfs-bdp-pds.s3.amazonaws.com", utf8_w(std::string(pbuf) + ".idx"), idx_bytes) &&
            !idx_bytes.empty())
        {
            cyc = c;
            hr = fhr;
            grib_path = utf8_w(pbuf);
            break;
        }
    }
    if (cyc == 0)
        return false;

    struct IdxEntry
    {
        uint64_t start = 0;
        uint64_t end = 0;
        std::string var;
        std::string lvl;
    };
    std::vector<IdxEntry> entries;
    std::istringstream iss(std::string(reinterpret_cast<const char *>(idx_bytes.data()), idx_bytes.size()));
    std::string line;
    while (std::getline(iss, line))
    {
        if (line.empty())
            continue;
        std::vector<std::string> cols;
        std::stringstream ls(line);
        std::string part;
        while (std::getline(ls, part, ':'))
            cols.push_back(part);
        if (cols.size() >= 5)
        {
            IdxEntry e;
            e.start = std::strtoull(cols[1].c_str(), nullptr, 10);
            e.var = cols[3];
            e.lvl = cols[4];
            if (!entries.empty() && e.start > entries.back().start)
                entries.back().end = e.start - 1;
            entries.push_back(std::move(e));
        }
    }
    if (entries.empty())
        return false;

    auto find_entry = [&](const std::string &var, const std::string &lvl) -> const IdxEntry * {
        for (const auto &e : entries)
        {
            if (e.var == var && e.lvl == lvl && e.end > e.start)
                return &e;
        }
        return nullptr;
    };

    auto fetch_field = [&](const std::string &var, const std::string &lvl, std::vector<float> &out) -> bool {
        const auto *e = find_entry(var, lvl);
        if (!e)
            return false;
        wchar_t hdr[96];
        swprintf_s(hdr, L"Range: bytes=%llu-%llu", static_cast<unsigned long long>(e->start),
                   static_cast<unsigned long long>(e->end));
        std::vector<uint8_t> raw;
        return http_get(hSess, L"noaa-gfs-bdp-pds.s3.amazonaws.com", grib_path, raw, hdr) &&
               decode_grib2(raw.data(), raw.size(), out, true) && out.size() == kGfsPts;
    };

    GfsGlobalSnap next;
    next.cycle_utc_s = cyc;
    next.fcst_hr = hr;
    std::vector<float> tmp;
    if (!fetch_field("TCDC", "entire atmosphere", tmp))
        return false;
    next.total.resize(kGfsPts);
    for (size_t i = 0; i < kGfsPts; ++i)
        next.total[i] = pct_to_cover(tmp[i]);

    auto load_band = [&](const char *v, const char *l, std::vector<float> &dst) {
        std::vector<float> raw;
        dst.assign(kGfsPts, 0.0f);
        if (fetch_field(v, l, raw))
        {
            for (size_t i = 0; i < kGfsPts; ++i)
                dst[i] = pct_to_cover(raw[i]);
        }
    };
    load_band("LCDC", "low cloud layer", next.low);
    load_band("MCDC", "middle cloud layer", next.med);
    load_band("HCDC", "high cloud layer", next.high);

    if (fetch_field("PRATE", "surface", tmp))
    {
        next.prate.resize(kGfsPts);
        for (size_t i = 0; i < kGfsPts; ++i)
            next.prate[i] = std::max(0.0f, tmp[i] * 3600.0f);
    }
    else
    {
        next.prate.assign(kGfsPts, 0.0f);
    }

    if (fetch_field("SNOD", "surface", tmp))
    {
        next.snow.resize(kGfsPts);
        for (size_t i = 0; i < kGfsPts; ++i)
            next.snow[i] = std::max(0.0f, tmp[i]);
    }
    else
    {
        next.snow.assign(kGfsPts, 0.0f);
    }
    next.ready = true;
    {
        const std::lock_guard lk(g_mutex);
        const bool keep_vert = g_gfs.has_vert && g_gfs.cycle_utc_s == cyc && g_gfs.fcst_hr == hr;
        if (keep_vert)
        {
            next.has_vert = true;
            next.tcdc_lvl = g_gfs.tcdc_lvl;
            next.hgt_lvl = g_gfs.hgt_lvl;
        }
        g_gfs = std::move(next);
    }
    g_data_seq.fetch_add(1, std::memory_order_release);
    if (g_notify_cb)
        g_notify_cb();

    // Fetch up to 20 pressure levels in background for max-resolution vertical profile
    bool need_vert = false;
    {
        const std::lock_guard lk(g_mutex);
        need_vert = !g_gfs.has_vert;
    }
    if (need_vert)
    {
        std::array<std::vector<float>, kVertLevelsN> tl{}, hl{};
        int valid_lvls = 0;
        for (int k = 0; k < kVertLevelsN; ++k)
        {
            const std::string lvl = std::to_string(kVertMb[k]) + " mb";
            if (fetch_field("TCDC", lvl, tl[k]) && fetch_field("HGT", lvl, hl[k]))
            {
                ++valid_lvls;
            }
            else
            {
                tl[k].clear();
                hl[k].clear();
            }
        }
        if (valid_lvls >= 10)
        {
            const std::lock_guard lk(g_mutex);
            if (g_gfs.ready && g_gfs.cycle_utc_s == cyc && g_gfs.fcst_hr == hr)
            {
                g_gfs.tcdc_lvl = std::move(tl);
                g_gfs.hgt_lvl = std::move(hl);
                g_gfs.has_vert = true;
                g_data_seq.fetch_add(1, std::memory_order_release);
            }
            if (g_notify_cb)
                g_notify_cb();
        }
    }
    return true;
}

bool fetch_icon_surface(HINTERNET hSess, bool eu, int64_t target_s, IconSnap &out)
{
    IconGridCoords &coords = eu ? g_icon_eu_coords : g_icon_gl_coords;
    if (!ensure_icon_coords(hSess, eu, coords))
        return false;

    const std::string mod = eu ? "icon-eu" : "icon";
    const int64_t now_s = static_cast<int64_t>(std::time(nullptr));
    const int64_t use_t = (target_s > 0) ? std::min(target_s, now_s) : now_s;
    const int64_t cyc_step = eu ? 10800LL : 21600LL;
    const int64_t base_cyc = (use_t / cyc_step) * cyc_step;

    std::string run_tag;
    int64_t cyc = 0;
    int hr = 0;
    for (int back = 0; back < 6; ++back)
    {
        const int64_t c = base_cyc - back * cyc_step;
        const int fhr = std::clamp(static_cast<int>((use_t - c) / 3600LL), 0, 72);
        const time_t ct = static_cast<time_t>(c);
        struct tm g = {};
        if (gmtime_s(&g, &ct) != 0)
            continue;
        char rbuf[32], fbuf[8];
        std::snprintf(rbuf, sizeof(rbuf), "%04d-%02d-%02dT%02d%%3A00", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday,
                      g.tm_hour);
        std::snprintf(fbuf, sizeof(fbuf), "%03d", fhr);
        std::vector<uint8_t> dummy;
        const std::string tp = "/weather/nwp/v1/m/" + mod + "/p/CLCT/r/" + rbuf + "/s/PT" + fbuf + "H00M.grib2";
        if (http_get(hSess, L"opendata.dwd.de", utf8_w(tp), dummy, L"", true))
        {
            run_tag = rbuf;
            cyc = c;
            hr = fhr;
            break;
        }
    }
    if (run_tag.empty())
        return false;

    auto fetch_var = [&](const char *var, int fhr, std::vector<float> &vals) -> bool {
        char fbuf[8];
        std::snprintf(fbuf, sizeof(fbuf), "%03d", fhr);
        const std::string path =
            "/weather/nwp/v1/m/" + mod + "/p/" + var + "/r/" + run_tag + "/s/PT" + fbuf + "H00M.grib2";
        std::vector<uint8_t> raw;
        if (!http_get(hSess, L"opendata.dwd.de", utf8_w(path), raw))
            return false;
        if (raw.size() >= 4 && std::memcmp(raw.data(), "GRIB", 4) == 0)
            return decode_grib2(raw.data(), raw.size(), vals, false) && vals.size() == coords.npts;
        std::vector<uint8_t> dec;
        return decompress_bz2(raw.data(), raw.size(), dec) && decode_grib2(dec.data(), dec.size(), vals, false) &&
               vals.size() == coords.npts;
    };

    IconSnap next;
    next.is_eu = eu;
    next.cycle_utc_s = cyc;
    next.fcst_hr = hr;
    next.run_tag = run_tag;
    next.npts = coords.npts;

    std::vector<float> tmp;
    if (!fetch_var("CLCT", hr, tmp))
        return false;
    next.total.resize(coords.npts);
    for (size_t i = 0; i < coords.npts; ++i)
        next.total[i] = pct_to_cover(tmp[i]);

    auto load_band = [&](const char *v, std::vector<float> &dst) {
        std::vector<float> raw;
        dst.assign(coords.npts, 0.0f);
        if (fetch_var(v, hr, raw))
        {
            for (size_t i = 0; i < coords.npts; ++i)
                dst[i] = pct_to_cover(raw[i]);
        }
    };
    load_band("CLCL", next.low);
    load_band("CLCM", next.med);
    load_band("CLCH", next.high);

    if (fetch_var("H_SNOW", hr, next.snow))
    {
        for (float &v : next.snow)
            v = std::max(0.0f, v);
    }
    else
    {
        next.snow.assign(coords.npts, 0.0f);
    }

    next.prate.assign(coords.npts, 0.0f);
    const int p_hr = (hr > 0) ? (hr - 1) : 0;
    std::vector<float> tp_cur, tp_prev;
    if (hr > 0 && fetch_var("TOT_PREC", hr, tp_cur) && fetch_var("TOT_PREC", p_hr, tp_prev))
    {
        for (size_t i = 0; i < coords.npts; ++i)
            next.prate[i] = std::max(0.0f, tp_cur[i] - tp_prev[i]);
    }
    else if (fetch_var("TOT_PREC", 1, tp_cur))
    {
        for (size_t i = 0; i < coords.npts; ++i)
            next.prate[i] = std::max(0.0f, tp_cur[i]);
    }
    next.ready = true;
    out = std::move(next);
    return true;
}

bool ensure_icon_hhl(HINTERNET hSess, bool eu, const std::string &run_tag, IconGridCoords &coords)
{
    if (coords.hhl_ready)
        return true;
    if (!coords.ready || coords.npts == 0 || run_tag.empty())
        return false;

    const auto cache_path = cswx::data_dir() / (eu ? "map_eu_hhl_v1.bin" : "map_gl_hhl_v1.bin");
    {
        std::ifstream in(cache_path, std::ios::binary);
        if (in.is_open())
        {
            uint32_t hdr[3] = {};
            in.read(reinterpret_cast<char *>(hdr), 12);
            if (hdr[0] == kMapMagic && hdr[1] == coords.npts && hdr[2] == static_cast<uint32_t>(kIconVertN))
            {
                std::array<std::vector<uint16_t>, kIconVertN> loaded{};
                bool ok = true;
                for (int l = 0; l < kIconVertN; ++l)
                {
                    loaded[l].resize(coords.npts);
                    in.read(reinterpret_cast<char *>(loaded[l].data()),
                            static_cast<std::streamsize>(coords.npts * sizeof(uint16_t)));
                    if (!in.good())
                    {
                        ok = false;
                        break;
                    }
                }
                if (ok)
                {
                    const std::lock_guard lk(g_mutex);
                    coords.hhl_m = std::move(loaded);
                    coords.hhl_ready = true;
                    return true;
                }
            }
        }
    }

    const std::string mod = eu ? "icon-eu" : "icon";
    const int *lvls = eu ? kIconEuVertLvls : kIconGlVertLvls;
    std::array<std::vector<uint16_t>, kIconVertN> dl{};
    std::atomic<int> next_idx{0};
    std::atomic<int> ok_cnt{0};

    std::vector<std::thread> pool;
    for (int t = 0; t < 6; ++t)
    {
        pool.emplace_back([&]() {
            for (;;)
            {
                const int l = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (l >= kIconVertN)
                    break;
                const std::string path = "/weather/nwp/v1/m/" + mod + "/p/HHL/lvt1/150/lv1/" +
                                         std::to_string(lvls[l]) + "/r/" + run_tag + "/s/PT000H00M.grib2";
                std::vector<uint8_t> raw;
                std::vector<float> vals;
                bool ok = false;
                if (http_get(hSess, L"opendata.dwd.de", utf8_w(path), raw))
                {
                    if (raw.size() >= 4 && std::memcmp(raw.data(), "GRIB", 4) == 0)
                        ok = decode_grib2(raw.data(), raw.size(), vals, false) && vals.size() == coords.npts;
                    else
                    {
                        std::vector<uint8_t> dec;
                        ok = decompress_bz2(raw.data(), raw.size(), dec) &&
                             decode_grib2(dec.data(), dec.size(), vals, false) && vals.size() == coords.npts;
                    }
                }
                if (ok)
                {
                    dl[l].resize(coords.npts);
                    for (size_t i = 0; i < coords.npts; ++i)
                    {
                        const float h = std::isfinite(vals[i]) ? std::clamp(vals[i], 0.0f, 65535.0f) : 0.0f;
                        dl[l][i] = static_cast<uint16_t>(std::lround(h));
                    }
                    ok_cnt.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &th : pool)
        th.join();

    if (ok_cnt.load() < kIconVertN)
        return false;

    {
        std::ofstream out(cache_path, std::ios::binary | std::ios::trunc);
        if (out.is_open())
        {
            const uint32_t hdr[3] = { kMapMagic, static_cast<uint32_t>(coords.npts),
                                      static_cast<uint32_t>(kIconVertN) };
            out.write(reinterpret_cast<const char *>(hdr), 12);
            for (int l = 0; l < kIconVertN; ++l)
                out.write(reinterpret_cast<const char *>(dl[l].data()),
                          static_cast<std::streamsize>(coords.npts * sizeof(uint16_t)));
        }
    }

    const std::lock_guard lk(g_mutex);
    coords.hhl_m = std::move(dl);
    coords.hhl_ready = true;
    return true;
}

bool fetch_icon_vertical(HINTERNET hSess, bool eu, const std::string &run_tag, int64_t cyc, int hr)
{
    IconGridCoords &coords = eu ? g_icon_eu_coords : g_icon_gl_coords;
    if (!ensure_icon_hhl(hSess, eu, run_tag, coords))
        return false;

    const std::string mod = eu ? "icon-eu" : "icon";
    const int *lvls = eu ? kIconEuVertLvls : kIconGlVertLvls;
    char fbuf[8];
    std::snprintf(fbuf, sizeof(fbuf), "%03d", hr);

    std::array<std::vector<uint8_t>, kIconVertN> clc{};
    std::atomic<int> next_idx{0};
    std::atomic<int> ok_cnt{0};

    std::vector<std::thread> pool;
    for (int t = 0; t < 6; ++t)
    {
        pool.emplace_back([&]() {
            for (;;)
            {
                const int l = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (l >= kIconVertN)
                    break;
                const std::string path = "/weather/nwp/v1/m/" + mod + "/p/CLC/lvt1/150/lv1/" +
                                         std::to_string(lvls[l]) + "/r/" + run_tag + "/s/PT" + fbuf + "H00M.grib2";
                std::vector<uint8_t> raw;
                std::vector<float> vals;
                bool ok = false;
                if (http_get(hSess, L"opendata.dwd.de", utf8_w(path), raw))
                {
                    if (raw.size() >= 4 && std::memcmp(raw.data(), "GRIB", 4) == 0)
                        ok = decode_grib2(raw.data(), raw.size(), vals, false) && vals.size() == coords.npts;
                    else
                    {
                        std::vector<uint8_t> dec;
                        ok = decompress_bz2(raw.data(), raw.size(), dec) &&
                             decode_grib2(dec.data(), dec.size(), vals, false) && vals.size() == coords.npts;
                    }
                }
                if (ok)
                {
                    clc[l].resize(coords.npts);
                    for (size_t i = 0; i < coords.npts; ++i)
                        clc[l][i] = static_cast<uint8_t>(std::lround(pct_to_cover(vals[i]) * 255.0f));
                    ok_cnt.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &th : pool)
        th.join();

    if (ok_cnt.load() < 10)
        return false;

    {
        const std::lock_guard lk(g_mutex);
        IconSnap &dst = eu ? g_icon_eu : g_icon_gl;
        if (dst.ready && dst.cycle_utc_s == cyc && dst.fcst_hr == hr)
        {
            dst.clc_lvl = std::move(clc);
            dst.has_vert = true;
            g_data_seq.fetch_add(1, std::memory_order_release);
        }
    }
    if (g_notify_cb)
        g_notify_cb();
    return true;
}

void worker()
{
    HINTERNET hSess = WinHttpOpen(L"ClearStreamWX-Map/0.4.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess)
        return;
    WinHttpSetTimeouts(hSess, 5000, 10000, 15000, 30000);

    ULONGLONG last_gfs_ms = 0;
    ULONGLONG last_icon_gl_ms = 0;
    ULONGLONG last_icon_eu_ms = 0;
    int64_t prev_utc = -1;

    while (true)
    {
        int prov = 0;
        bool use_eu = true;
        int64_t utc = -1;
        double flat = 47.0, flon = 10.0, fzoom = 5.0;
        {
            std::unique_lock lk(g_mutex);
            g_cv.wait_for(lk, std::chrono::seconds(2), [] { return !g_running; });
            if (!g_running)
                break;
            prov = g_cfg_provider;
            use_eu = g_cfg_eu;
            utc = g_cfg_utc;
            flat = g_focus_lat;
            flon = g_focus_lon;
            fzoom = g_focus_zoom;
        }

        const ULONGLONG now_ms = GetTickCount64();
        const bool time_changed = (utc != prev_utc);
        prev_utc = utc;

        const bool want_gfs = (prov == 0);
        if (want_gfs && (time_changed || !g_gfs.ready || (now_ms - last_gfs_ms) >= 600000ULL))
        {
            g_fetching.store(true, std::memory_order_relaxed);
            if (fetch_gfs_cycle(hSess, utc))
                last_gfs_ms = GetTickCount64();
            g_fetching.store(false, std::memory_order_relaxed);
        }

        if (prov == 1)
        {
            const double flon_w = wrap_lon_180(flon);
            const bool in_eu = use_eu && fzoom >= 5.0 && flat >= kEuLatMin && flat <= kEuLatMax &&
                               flon_w >= kEuLonMin && flon_w <= kEuLonMax;
            if (time_changed || !g_icon_gl.ready || (now_ms - last_icon_gl_ms) >= 600000ULL)
            {
                g_fetching.store(true, std::memory_order_relaxed);
                IconSnap snap;
                if (fetch_icon_surface(hSess, false, utc, snap))
                {
                    std::string rtag;
                    int64_t cyc = 0;
                    int hr = 0;
                    bool need_v = true;
                    {
                        const std::lock_guard lk(g_mutex);
                        if (g_icon_gl.has_vert && g_icon_gl.cycle_utc_s == snap.cycle_utc_s &&
                            g_icon_gl.fcst_hr == snap.fcst_hr)
                        {
                            snap.clc_lvl = std::move(g_icon_gl.clc_lvl);
                            snap.has_vert = true;
                            need_v = false;
                        }
                        rtag = snap.run_tag;
                        cyc = snap.cycle_utc_s;
                        hr = snap.fcst_hr;
                        g_icon_gl = std::move(snap);
                    }
                    last_icon_gl_ms = GetTickCount64();
                    g_data_seq.fetch_add(1, std::memory_order_release);
                    if (g_notify_cb)
                        g_notify_cb();
                    if (need_v)
                        fetch_icon_vertical(hSess, false, rtag, cyc, hr);
                }
                g_fetching.store(false, std::memory_order_relaxed);
            }
            if (in_eu && (time_changed || !g_icon_eu.ready || (now_ms - last_icon_eu_ms) >= 600000ULL))
            {
                g_fetching.store(true, std::memory_order_relaxed);
                IconSnap snap;
                if (fetch_icon_surface(hSess, true, utc, snap))
                {
                    std::string rtag;
                    int64_t cyc = 0;
                    int hr = 0;
                    bool need_v = true;
                    {
                        const std::lock_guard lk(g_mutex);
                        if (g_icon_eu.has_vert && g_icon_eu.cycle_utc_s == snap.cycle_utc_s &&
                            g_icon_eu.fcst_hr == snap.fcst_hr)
                        {
                            snap.clc_lvl = std::move(g_icon_eu.clc_lvl);
                            snap.has_vert = true;
                            need_v = false;
                        }
                        rtag = snap.run_tag;
                        cyc = snap.cycle_utc_s;
                        hr = snap.fcst_hr;
                        g_icon_eu = std::move(snap);
                    }
                    last_icon_eu_ms = GetTickCount64();
                    g_data_seq.fetch_add(1, std::memory_order_release);
                    if (g_notify_cb)
                        g_notify_cb();
                    if (need_v)
                        fetch_icon_vertical(hSess, true, rtag, cyc, hr);
                }
                g_fetching.store(false, std::memory_order_relaxed);
            }
        }
    }
    WinHttpCloseHandle(hSess);
}
} // namespace

void start(std::function<void()> on_data_updated)
{
    const std::lock_guard lk(g_mutex);
    if (g_running)
        return;
    g_notify_cb = std::move(on_data_updated);
    g_running = true;
    g_thread = std::thread(worker);
}

void stop()
{
    {
        const std::lock_guard lk(g_mutex);
        if (!g_running)
            return;
        g_running = false;
    }
    g_cv.notify_all();
    if (g_thread.joinable())
        g_thread.join();
}

void set_config(int provider, bool icon_eu, int64_t target_utc_s, double focus_lat, double focus_lon, double zoom)
{
    bool wake = false;
    {
        const std::lock_guard lk(g_mutex);
        if (g_cfg_provider != provider || g_cfg_eu != icon_eu || std::abs(target_utc_s - g_cfg_utc) >= 300LL ||
            (!g_icon_eu.ready && provider == 1 && icon_eu && zoom >= 5.0))
            wake = true;
        g_cfg_provider = provider;
        g_cfg_eu = icon_eu;
        g_cfg_utc = target_utc_s;
        g_focus_lat = focus_lat;
        g_focus_lon = focus_lon;
        g_focus_zoom = zoom;
    }
    if (wake)
        g_cv.notify_one();
}

uint64_t data_version()
{
    return g_data_seq.load(std::memory_order_acquire);
}

StatusInfo status()
{
    StatusInfo si;
    si.fetching = g_fetching.load(std::memory_order_relaxed);
    const std::lock_guard lk(g_mutex);
    if (g_cfg_provider == 1)
    {
        si.ready = g_icon_gl.ready || g_icon_eu.ready;
        si.has_snow = si.ready;
        si.label = g_icon_eu.ready ? "ICON-EU / Global" : (g_icon_gl.ready ? "DWD ICON Global" : "DWD ICON");
    }
    else
    {
        si.ready = g_gfs.ready;
        si.has_snow = g_gfs.ready;
        si.label = g_gfs.ready ? "NOAA GFS Global" : "NOAA GFS";
    }
    return si;
}

bool sample_viewport(const ViewportRequest &req, std::vector<uint8_t> &out_bin)
{
    const std::lock_guard lk(g_mutex);

    const double raw_south = std::clamp(req.south, -85.0, 84.5);
    const double raw_north = std::clamp(req.north, raw_south + 0.25, 85.0);
    double west = req.west;
    double east = req.east;
    if (east <= west)
        east += 360.0;
    if (east - west > 360.0)
    {
        const double mid_lon = 0.5 * (west + east);
        west = mid_lon - 180.0;
        east = mid_lon + 180.0;
    }
    const double span_lon = std::clamp(east - west, 0.25, 360.0);

    const bool use_eu = (req.provider == 1) && req.icon_eu && g_icon_eu.ready && g_icon_eu_coords.ready &&
                        req.zoom >= 5.0 && raw_north >= kEuLatMin && raw_south <= kEuLatMax &&
                        (span_lon > 120.0 ||
                         (wrap_lon_180(east) >= kEuLonMin && wrap_lon_180(west) <= kEuLonMax));
    const bool use_icon_gl = (req.provider == 1) && !use_eu && g_icon_gl.ready && g_icon_gl_coords.ready;
    const bool use_gfs = !use_eu && !use_icon_gl && g_gfs.ready;
    if (!use_eu && !use_icon_gl && !use_gfs)
        return false;

    constexpr int kMaxCols = 240;
    constexpr int kMaxRows = 180;
    const double native_step = use_eu ? 0.0625 : (use_icon_gl ? 0.125 : 0.25);

    // Pick longitude step >= native_step and world-snap west edge to avoid cell swimming on pan.
    const double ideal_lon_step = std::max(native_step, span_lon / static_cast<double>(kMaxCols - 2));
    const double mult_x = std::max(1.0, std::ceil(ideal_lon_step / native_step - 1e-9));
    const double step_lon = native_step * mult_x;
    const double snap_west = std::floor(west / step_lon) * step_lon;
    const int cols = std::clamp(static_cast<int>(std::ceil((east - snap_west) / step_lon)), 4, kMaxCols);
    const double used_east = snap_west + cols * step_lon;

    // Sample rows uniformly in Web Mercator Y (exact match to MapLibre ImageSource projection) and world-snap Y.
    const double my_min_lim = lat_to_merc_y(-85.0);
    const double my_max_lim = lat_to_merc_y(85.0);
    const double my_s = std::max(my_min_lim, lat_to_merc_y(raw_south));
    const double my_n = std::min(my_max_lim, std::max(my_s + 0.002, lat_to_merc_y(raw_north)));
    const double base_my_quantum = native_step * kDegToRad;
    const double min_my_step = std::max(step_lon * kDegToRad, (my_n - my_s) / static_cast<double>(kMaxRows - 2));
    const double mult_y = std::max(1.0, std::ceil(min_my_step / base_my_quantum - 1e-9));
    const double step_my = base_my_quantum * mult_y;
    const double snap_my_s = std::max(my_min_lim, std::floor(my_s / step_my) * step_my);
    const int rows = std::clamp(static_cast<int>(std::ceil((my_n - snap_my_s) / step_my)), 4, kMaxRows);
    const double used_my_n = std::min(my_max_lim, snap_my_s + rows * step_my);
    const double used_south = merc_y_to_lat(snap_my_s);
    const double used_north = merc_y_to_lat(used_my_n);

    out_bin.resize(32 + static_cast<size_t>(cols) * rows * kMapCellFloats * sizeof(float));
    uint32_t hdr[4] = { kMapMagic, static_cast<uint32_t>(cols), static_cast<uint32_t>(rows), 1u };
    float bounds[4] = { static_cast<float>(snap_west), static_cast<float>(used_south), static_cast<float>(used_east),
                        static_cast<float>(used_north) };
    std::memcpy(out_bin.data(), hdr, 16);
    std::memcpy(out_bin.data() + 16, bounds, 16);

    float *dst = reinterpret_cast<float *>(out_bin.data() + 32);
    for (int gy = 0; gy < rows; ++gy)
    {
        const double my = snap_my_s + (gy + 0.5) * (used_my_n - snap_my_s) / static_cast<double>(rows);
        const double lat = merc_y_to_lat(my);
        for (int gx = 0; gx < cols; ++gx)
        {
            const double lon = snap_west + (gx + 0.5) * step_lon;
            size_t cell_off = (static_cast<size_t>(gy) * cols + gx) * kMapCellFloats;
            if (use_eu || use_icon_gl)
            {
                const double lw = wrap_lon_180(lon);
                const bool eu_pt = use_eu && lat >= kEuLatMin && lat <= kEuLatMax && lw >= kEuLonMin && lw <= kEuLonMax;
                const IconSnap &sn = eu_pt ? g_icon_eu : (g_icon_gl.ready ? g_icon_gl : g_icon_eu);
                const IconGridCoords &co = eu_pt ? g_icon_eu_coords : (g_icon_gl.ready ? g_icon_gl_coords : g_icon_eu_coords);
                const size_t pt = find_nearest_icon(co, lat, lon);
                dst[cell_off + 0] = sn.low[pt];
                dst[cell_off + 1] = sn.med[pt];
                dst[cell_off + 2] = sn.high[pt];
                dst[cell_off + 3] = sn.total[pt];
                dst[cell_off + 4] = sn.prate[pt];
                dst[cell_off + 5] = sn.snow[pt];
            }
            else
            {
                const int iy = std::clamp(static_cast<int>(std::lround((lat + 90.0) / kGfsStep)), 0, kGfsLatN - 1);
                double lo_pos = std::fmod(lon, 360.0);
                if (lo_pos < 0.0)
                    lo_pos += 360.0;
                const int ix = std::clamp(static_cast<int>(std::lround(lo_pos / kGfsStep)) % kGfsLonN, 0, kGfsLonN - 1);
                const size_t pt = static_cast<size_t>(iy) * kGfsLonN + ix;
                dst[cell_off + 0] = g_gfs.low[pt];
                dst[cell_off + 1] = g_gfs.med[pt];
                dst[cell_off + 2] = g_gfs.high[pt];
                dst[cell_off + 3] = g_gfs.total[pt];
                dst[cell_off + 4] = g_gfs.prate[pt];
                dst[cell_off + 5] = g_gfs.snow[pt];
            }
        }
    }
    return true;
}

bool sample_route(const float *lats, const float *lons, size_t count, int provider, bool icon_eu,
                  std::vector<float> &out_cols)
{
    if (!lats || !lons || count == 0)
        return false;
    const std::lock_guard lk(g_mutex);
    if (!g_gfs.ready && !g_icon_gl.ready && !g_icon_eu.ready)
        return false;

    out_cols.assign(count * kVertStride, 0.0f);
    for (size_t i = 0; i < count; ++i)
    {
        float *dst = out_cols.data() + i * kVertStride;
        const double lat = lats[i];
        const double lon = lons[i];
        if (!std::isfinite(lat) || !std::isfinite(lon))
            continue;

        const int iy = std::clamp(static_cast<int>(std::lround((lat + 90.0) / kGfsStep)), 0, kGfsLatN - 1);
        double lo_pos = std::fmod(lon, 360.0);
        if (lo_pos < 0.0)
            lo_pos += 360.0;
        const int ix = std::clamp(static_cast<int>(std::lround(lo_pos / kGfsStep)) % kGfsLonN, 0, kGfsLonN - 1);
        const size_t gfs_pt = static_cast<size_t>(iy) * kGfsLonN + ix;

        const bool use_icon = (provider == 1 && (g_icon_eu.ready || g_icon_gl.ready));
        if (use_icon)
        {
            const double lw = wrap_lon_180(lon);
            const bool eu_pt =
                icon_eu && g_icon_eu.ready && lat >= kEuLatMin && lat <= kEuLatMax && lw >= kEuLonMin &&
                lw <= kEuLonMax;
            const IconSnap &sn = eu_pt ? g_icon_eu : (g_icon_gl.ready ? g_icon_gl : g_icon_eu);
            const IconGridCoords &co = eu_pt ? g_icon_eu_coords : (g_icon_gl.ready ? g_icon_gl_coords : g_icon_eu_coords);
            const size_t pt = find_nearest_icon(co, lat, lon);
            if (sn.has_vert && co.hhl_ready)
            {
                std::array<int, kIconVertN> valid_idx{};
                int nvalid = 0;
                for (int l = 0; l < kIconVertN; ++l)
                {
                    if (!sn.clc_lvl[l].empty() && !co.hhl_m[l].empty())
                        valid_idx[nvalid++] = l;
                }
                constexpr double kBinMeters = 800.0 * 0.3048;
                for (int vi = 0; vi < nvalid; ++vi)
                {
                    const int l = valid_idx[vi];
                    const float c = static_cast<float>(sn.clc_lvl[l][pt]) / 255.0f;
                    if (!(c > 0.0f))
                        continue;
                    const double h_cur = static_cast<double>(co.hhl_m[l][pt]);
                    const double h_prev = (vi > 0) ? static_cast<double>(co.hhl_m[valid_idx[vi - 1]][pt]) : std::max(0.0, h_cur - 300.0);
                    const double h_next = (vi + 1 < nvalid) ? static_cast<double>(co.hhl_m[valid_idx[vi + 1]][pt]) : (h_cur + 500.0);
                    const double lo_m = std::min(h_cur, 0.5 * (h_prev + h_cur));
                    const double hi_m = std::max(h_cur, 0.5 * (h_cur + h_next));
                    const int k0 = std::clamp(static_cast<int>(std::floor(lo_m / kBinMeters)), 0, kVertSlices - 1);
                    const int k1 = std::clamp(static_cast<int>(std::floor(hi_m / kBinMeters)), 0, kVertSlices - 1);
                    for (int k = k0; k <= k1; ++k)
                        dst[k] = std::max(dst[k], c);
                }
            }
            else
            {
                const float lo_c = sn.low[pt];
                const float md_c = sn.med[pt];
                const float hi_c = sn.high[pt];
                for (int k = 2; k <= 6; ++k)
                    dst[k] = lo_c;
                for (int k = 14; k <= 20; ++k)
                    dst[k] = md_c;
                for (int k = 33; k <= 41; ++k)
                    dst[k] = hi_c;
            }
            dst[kVertSlices + 0] = sn.prate[pt];
            dst[kVertSlices + 1] = sn.snow[pt];
        }
        else if (g_gfs.ready && g_gfs.has_vert)
        {
            // Collect non-empty vertical levels in order
            std::array<int, kVertLevelsN> valid_idx{};
            int nvalid = 0;
            for (int l = 0; l < kVertLevelsN; ++l)
            {
                if (!g_gfs.tcdc_lvl[l].empty() && !g_gfs.hgt_lvl[l].empty() &&
                    std::isfinite(g_gfs.hgt_lvl[l][gfs_pt]))
                {
                    valid_idx[nvalid++] = l;
                }
            }
            for (int vi = 0; vi < nvalid; ++vi)
            {
                const int l = valid_idx[vi];
                const float c = pct_to_cover(g_gfs.tcdc_lvl[l][gfs_pt]);
                const float h_cur = g_gfs.hgt_lvl[l][gfs_pt];
                if (!(c > 0.0f))
                    continue;
                const float h_prev = (vi > 0) ? g_gfs.hgt_lvl[valid_idx[vi - 1]][gfs_pt] : NAN;
                const float h_next = (vi + 1 < nvalid) ? g_gfs.hgt_lvl[valid_idx[vi + 1]][gfs_pt] : NAN;
                const double lo_m = std::isfinite(h_prev) ? 0.5 * (h_prev + h_cur) : std::max(0.0, h_cur - 250.0);
                const double hi_m = std::isfinite(h_next) ? 0.5 * (h_cur + h_next) : (h_cur + 650.0);
                // Map into uniform 800-ft vertical bins (243.84 m per bin, 0 .. 63)
                constexpr double kBinMeters = 800.0 * 0.3048;
                const int k0 = std::clamp(static_cast<int>(std::floor(lo_m / kBinMeters)), 0, kVertSlices - 1);
                const int k1 = std::clamp(static_cast<int>(std::floor(hi_m / kBinMeters)), 0, kVertSlices - 1);
                for (int k = k0; k <= k1; ++k)
                    dst[k] = std::max(dst[k], c);
            }
            dst[kVertSlices + 0] = g_gfs.prate[gfs_pt];
            dst[kVertSlices + 1] = g_gfs.snow[gfs_pt];
        }
        else if (g_gfs.ready)
        {
            const float lo_c = g_gfs.low[gfs_pt];
            const float md_c = g_gfs.med[gfs_pt];
            const float hi_c = g_gfs.high[gfs_pt];
            for (int k = 1; k < 8; ++k)
                dst[k] = lo_c;
            for (int k = 8; k < 25; ++k)
                dst[k] = md_c;
            for (int k = 25; k < 56; ++k)
                dst[k] = hi_c;
            dst[kVertSlices + 0] = g_gfs.prate[gfs_pt];
            dst[kVertSlices + 1] = g_gfs.snow[gfs_pt];
        }
    }
    return true;
}
} // namespace map_wx
