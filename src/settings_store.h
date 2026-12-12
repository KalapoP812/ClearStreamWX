#pragma once

#include "weather_grid.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace cswx
{
inline std::filesystem::path data_dir()
{
    PWSTR appdata = nullptr;
    std::filesystem::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &appdata)) && appdata)
    {
        dir = std::filesystem::path(appdata) / "ClearStreamWX";
        CoTaskMemFree(appdata);
    }
    else
    {
        dir = std::filesystem::current_path() / "ClearStreamWXData";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

inline std::filesystem::path settings_path()
{
    return data_dir() / "settings.ini";
}

inline WeatherSettings load_settings_ini()
{
    WeatherSettings s;
    std::ifstream in(settings_path());
    if (!in.is_open())
        return s;
    std::string line;
    while (std::getline(in, line))
    {
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line.empty() || line[0] == ';')
            continue;
        auto trim = [](std::string str) {
            const size_t a = str.find_first_not_of(" \t\r\n");
            const size_t b = str.find_last_not_of(" \t\r\n");
            return (a == std::string::npos) ? std::string() : str.substr(a, b - a + 1);
        };
        const std::string key = trim(line.substr(0, eq));
        const std::string val = trim(line.substr(eq + 1));
        if (key.empty() || val.empty())
            continue;
        if (key == "simbrief_user")
        {
            s.simbrief_user = val.substr(0, 63);
            continue;
        }
        try
        {
            const float f = std::stof(val);
            if (key == "dynamic_clouds")
                s.dynamic_clouds = f > 0.0f;
            else if (key == "provider")
                s.provider = (f >= 0.5f) ? Provider::DwdIcon : Provider::NoaaGfs;
            else if (key == "icon_eu")
                s.icon_eu = f > 0.0f;
            else if (key == "inject_snow")
                s.inject_snow = f > 0.0f;
            else if (key == "persistent_wetness")
                s.persistent_wetness = f > 0.0f;
            else if (key == "inject_fog")
                s.inject_fog = f > 0.0f;
            else if (key == "inject_atmosphere")
                s.inject_atmosphere = f > 0.0f;
            else if (key == "night_fog_mode")
                s.night_fog_mode = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(f)), 0, 2));
            else if (key == "aerosol_mode")
                s.aerosol_mode = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(f)), 0, 3));
            else if (key == "twilight_darken")
                s.twilight_darken = std::clamp(f, 0.0f, 1.0f);
            else if (key == "sky_clarity")
                s.sky_clarity = std::clamp(f, 0.0f, 1.0f);
            else if (key == "ozone_strength")
                s.ozone_strength = std::clamp(f, 0.0f, 1.0f);
            else if (key == "haze_density")
                s.haze_density = std::clamp(f, 0.0f, 1.0f);
            else if (key == "sun_glare")
                s.sun_glare = std::clamp(f, 0.0f, 1.0f);
            else if (key == "moon_brightness")
                s.moon_brightness = std::clamp(f, 0.0f, 1.0f);
            else if (key == "historical")
                s.historical = f > 0.0f;
            else if (key == "scatter")
                s.scatter = std::clamp(f, 0.0f, 1.0f);
            else if (key == "cell_blend")
                s.cell_blend = std::clamp(f, 0.0f, 1.0f);
            else if (key == "grid_smooth")
                s.grid_smooth = std::clamp(f, 0.0f, 1.0f);
            else if (key == "cloud_structure")
                s.cloud_structure = std::clamp(f, 0.0f, 1.0f);
            else if (key == "vert_bleed")
                s.vert_bleed = std::clamp(f, 0.0f, 1.0f);
            else if (key == "map_smooth")
                s.map_smooth = std::clamp(f, 0.0f, 1.0f);
            else if (key == "map_layer_precip")
                s.map_layer_precip = f > 0.0f;
            else if (key == "map_layer_clouds")
                s.map_layer_clouds = f > 0.0f;
            else if (key == "map_layer_snow")
                s.map_layer_snow = f > 0.0f;
            else if (key == "map_cloud_band")
                s.map_cloud_band = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(f)), 0, 3));
        }
        catch (...)
        {
        }
    }
    return s;
}

inline bool save_settings_ini(const WeatherSettings &s)
{
    std::ofstream out(settings_path(), std::ios::trunc);
    if (!out.is_open())
        return false;
    out << "; ClearStream WX settings\n";
    out << "dynamic_clouds = " << (s.dynamic_clouds ? 1 : 0) << "\n";
    out << "provider = " << static_cast<uint32_t>(s.provider) << "\n";
    out << "icon_eu = " << (s.icon_eu ? 1 : 0) << "\n";
    out << "inject_snow = " << (s.inject_snow ? 1 : 0) << "\n";
    out << "persistent_wetness = " << (s.persistent_wetness ? 1 : 0) << "\n";
    out << "inject_fog = " << (s.inject_fog ? 1 : 0) << "\n";
    out << "inject_atmosphere = " << (s.inject_atmosphere ? 1 : 0) << "\n";
    out << "night_fog_mode = " << s.night_fog_mode << "\n";
    out << "aerosol_mode = " << std::min(s.aerosol_mode, 3u) << "\n";
    out << "twilight_darken = " << s.twilight_darken << "\n";
    out << "sky_clarity = " << s.sky_clarity << "\n";
    out << "ozone_strength = " << s.ozone_strength << "\n";
    out << "haze_density = " << s.haze_density << "\n";
    out << "sun_glare = " << s.sun_glare << "\n";
    out << "moon_brightness = " << s.moon_brightness << "\n";
    out << "historical = " << (s.historical ? 1 : 0) << "\n";
    out << "scatter = " << s.scatter << "\n";
    out << "cell_blend = " << s.cell_blend << "\n";
    out << "grid_smooth = " << s.grid_smooth << "\n";
    out << "cloud_structure = " << s.cloud_structure << "\n";
    out << "vert_bleed = " << s.vert_bleed << "\n";
    out << "map_smooth = " << s.map_smooth << "\n";
    out << "map_layer_precip = " << (s.map_layer_precip ? 1 : 0) << "\n";
    out << "map_layer_clouds = " << (s.map_layer_clouds ? 1 : 0) << "\n";
    out << "map_layer_snow = " << (s.map_layer_snow ? 1 : 0) << "\n";
    out << "map_cloud_band = " << std::min(s.map_cloud_band, 3u) << "\n";
    out << "simbrief_user = " << s.simbrief_user << "\n";
    return out.good();
}

class IpcChannel
{
public:
    IpcChannel() = default;
    ~IpcChannel() { close(); }

    IpcChannel(const IpcChannel &) = delete;
    IpcChannel &operator=(const IpcChannel &) = delete;

    bool open()
    {
        if (view_)
            return true;
        handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SharedState),
                                     kIpcMappingName);
        if (!handle_)
            return false;
        const bool existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        view_ = static_cast<SharedState *>(MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedState)));
        if (!view_)
        {
            CloseHandle(handle_);
            handle_ = nullptr;
            return false;
        }
        if (!existed || view_->magic != kIpcMagic || view_->version != kIpcVersion)
        {
            std::memset(view_, 0, sizeof(SharedState));
            view_->magic = kIpcMagic;
            view_->version = kIpcVersion;
            const WeatherSettings s = load_settings_ini();
            write_settings(s, 1);
            std::snprintf(view_->status_text, sizeof(view_->status_text), "Waiting for MSFS 2024...");
        }
        return true;
    }

    void close()
    {
        if (view_)
        {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (handle_)
        {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }

    SharedState *ptr() const { return view_; }

    void write_settings(const WeatherSettings &s, uint32_t seq_override = 0)
    {
        if (!view_)
            return;
        view_->dynamic_clouds = s.dynamic_clouds ? 1u : 0u;
        view_->provider = static_cast<uint32_t>(s.provider);
        view_->icon_eu = s.icon_eu ? 1u : 0u;
        view_->inject_snow = s.inject_snow ? 1u : 0u;
        view_->persistent_wetness = s.persistent_wetness ? 1u : 0u;
        view_->inject_fog = s.inject_fog ? 1u : 0u;
        view_->inject_atmosphere = s.inject_atmosphere ? 1u : 0u;
        view_->night_fog_mode = std::min(s.night_fog_mode, 2u);
        view_->aerosol_mode = std::min(s.aerosol_mode, 3u);
        view_->twilight_darken = s.twilight_darken;
        view_->sky_clarity = s.sky_clarity;
        view_->ozone_strength = s.ozone_strength;
        view_->haze_density = s.haze_density;
        view_->sun_glare = s.sun_glare;
        view_->moon_brightness = s.moon_brightness;
        view_->historical = s.historical ? 1u : 0u;
        view_->scatter = s.scatter;
        view_->cell_blend = s.cell_blend;
        view_->grid_smooth = s.grid_smooth;
        view_->cloud_structure = s.cloud_structure;
        view_->vert_bleed = s.vert_bleed;
        view_->map_smooth = s.map_smooth;
        view_->map_layer_precip = s.map_layer_precip ? 1u : 0u;
        view_->map_layer_clouds = s.map_layer_clouds ? 1u : 0u;
        view_->map_layer_snow = s.map_layer_snow ? 1u : 0u;
        view_->map_cloud_band = std::min(s.map_cloud_band, 3u);
        std::memset(view_->simbrief_user, 0, sizeof(view_->simbrief_user));
        std::snprintf(view_->simbrief_user, sizeof(view_->simbrief_user), "%s", s.simbrief_user.c_str());
        view_->settings_seq = seq_override ? seq_override : (view_->settings_seq + 1);
    }

    WeatherSettings read_settings() const
    {
        WeatherSettings s;
        if (!view_)
            return s;
        s.dynamic_clouds = view_->dynamic_clouds != 0;
        s.provider = (view_->provider >= 1) ? Provider::DwdIcon : Provider::NoaaGfs;
        s.icon_eu = view_->icon_eu != 0;
        s.inject_snow = view_->inject_snow != 0;
        s.persistent_wetness = view_->persistent_wetness != 0;
        s.inject_fog = view_->inject_fog != 0;
        s.inject_atmosphere = view_->inject_atmosphere != 0;
        s.night_fog_mode = std::min(view_->night_fog_mode, 2u);
        s.aerosol_mode = std::min(view_->aerosol_mode, 3u);
        s.twilight_darken = std::clamp(view_->twilight_darken, 0.0f, 1.0f);
        s.sky_clarity = std::clamp(view_->sky_clarity, 0.0f, 1.0f);
        s.ozone_strength = std::clamp(view_->ozone_strength, 0.0f, 1.0f);
        s.haze_density = std::clamp(view_->haze_density, 0.0f, 1.0f);
        s.sun_glare = std::clamp(view_->sun_glare, 0.0f, 1.0f);
        s.moon_brightness = std::clamp(view_->moon_brightness, 0.0f, 1.0f);
        s.historical = view_->historical != 0;
        s.scatter = std::clamp(view_->scatter, 0.0f, 1.0f);
        s.cell_blend = std::clamp(view_->cell_blend, 0.0f, 1.0f);
        s.grid_smooth = std::clamp(view_->grid_smooth, 0.0f, 1.0f);
        s.cloud_structure = std::clamp(view_->cloud_structure, 0.0f, 1.0f);
        s.vert_bleed = std::clamp(view_->vert_bleed, 0.0f, 1.0f);
        s.map_smooth = std::clamp(view_->map_smooth, 0.0f, 1.0f);
        s.map_layer_precip = view_->map_layer_precip != 0;
        s.map_layer_clouds = view_->map_layer_clouds != 0;
        s.map_layer_snow = view_->map_layer_snow != 0;
        s.map_cloud_band = std::min(view_->map_cloud_band, 3u);
        char sb[64] = {};
        std::memcpy(sb, view_->simbrief_user, 63);
        s.simbrief_user = sb;
        return s;
    }

private:
    HANDLE handle_ = nullptr;
    SharedState *view_ = nullptr;
};

template <typename T>
class TypedIpcChannel
{
public:
    ~TypedIpcChannel() { close(); }

    bool open(const wchar_t *name, size_t bytes = sizeof(T))
    {
        if (view_)
            return true;
        handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(bytes), name);
        if (!handle_)
            return false;
        const bool existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        view_ = static_cast<T *>(MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, bytes));
        if (!view_)
        {
            CloseHandle(handle_);
            handle_ = nullptr;
            return false;
        }
        if (!existed)
            std::memset(view_, 0, bytes);
        return true;
    }

    void close()
    {
        if (view_)
        {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (handle_)
        {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }

    T *ptr() const { return view_; }

private:
    HANDLE handle_ = nullptr;
    T *view_ = nullptr;
};
} // namespace cswx
