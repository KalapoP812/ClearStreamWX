#include "settings_store.h"
#include "weather_grid.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <cmath>
#include <cstdio>
#include <string>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace
{
enum ControlId
{
    ID_CHK_DYNAMIC = 101,
    ID_CMB_PROVIDER = 102,
    ID_CHK_ICON_EU = 103,
    ID_CHK_HISTORICAL = 104,
    ID_SLD_SCATTER = 105,
    ID_SLD_BLEND = 106,
    ID_SLD_SMOOTH = 107,
    ID_SLD_STRUCTURE = 108,
    ID_LBL_SCATTER = 109,
    ID_LBL_BLEND = 110,
    ID_LBL_SMOOTH = 111,
    ID_LBL_STRUCTURE = 112,
    ID_SLD_VBLEED = 113,
    ID_LBL_VBLEED = 114,
    ID_BTN_RESET = 115,
    ID_BTN_DATA_DIR = 116,
    ID_LBL_STATUS = 117,
    ID_LBL_LOG = 118,
    ID_CHK_ICON_SNOW = 119,
    ID_CHK_WETNESS = 120,
    ID_TIMER_POLL = 1
};

cswx::IpcChannel g_ipc;
cswx::WeatherSettings g_settings;
HFONT g_font = nullptr;
HFONT g_bold_font = nullptr;
HWND g_hwnd = nullptr;

void push_settings()
{
    cswx::save_settings_ini(g_settings);
    g_ipc.write_settings(g_settings);
}

void sync_ui_from_settings(HWND hwnd)
{
    SendDlgItemMessageW(hwnd, ID_CHK_DYNAMIC, BM_SETCHECK, g_settings.dynamic_clouds ? BST_CHECKED : BST_UNCHECKED, 0);
    SendDlgItemMessageW(hwnd, ID_CMB_PROVIDER, CB_SETCURSEL, static_cast<WPARAM>(g_settings.provider), 0);
    SendDlgItemMessageW(hwnd, ID_CHK_ICON_EU, BM_SETCHECK, g_settings.icon_eu ? BST_CHECKED : BST_UNCHECKED, 0);
    SendDlgItemMessageW(hwnd, ID_CHK_ICON_SNOW, BM_SETCHECK, g_settings.inject_snow ? BST_CHECKED : BST_UNCHECKED, 0);
    SendDlgItemMessageW(hwnd, ID_CHK_WETNESS, BM_SETCHECK, g_settings.persistent_wetness ? BST_CHECKED : BST_UNCHECKED, 0);
    SendDlgItemMessageW(hwnd, ID_CHK_HISTORICAL, BM_SETCHECK, g_settings.historical ? BST_CHECKED : BST_UNCHECKED, 0);

    const int sc = static_cast<int>(std::lround(g_settings.scatter * 100.0f));
    const int cb = static_cast<int>(std::lround(g_settings.cell_blend * 100.0f));
    const int sm = static_cast<int>(std::lround(g_settings.grid_smooth * 100.0f));
    const int cs = static_cast<int>(std::lround(g_settings.cloud_structure * 100.0f));
    const int vb = static_cast<int>(std::lround(g_settings.vert_bleed * 100.0f));
    SendDlgItemMessageW(hwnd, ID_SLD_SCATTER, TBM_SETPOS, TRUE, sc);
    SendDlgItemMessageW(hwnd, ID_SLD_BLEND, TBM_SETPOS, TRUE, cb);
    SendDlgItemMessageW(hwnd, ID_SLD_SMOOTH, TBM_SETPOS, TRUE, sm);
    SendDlgItemMessageW(hwnd, ID_SLD_STRUCTURE, TBM_SETPOS, TRUE, cs);
    SendDlgItemMessageW(hwnd, ID_SLD_VBLEED, TBM_SETPOS, TRUE, vb);

    wchar_t buf[32];
    swprintf(buf, 32, L"%d %%", sc);
    SetDlgItemTextW(hwnd, ID_LBL_SCATTER, buf);
    swprintf(buf, 32, L"%d %%", cb);
    SetDlgItemTextW(hwnd, ID_LBL_BLEND, buf);
    swprintf(buf, 32, L"%d %%", sm);
    SetDlgItemTextW(hwnd, ID_LBL_SMOOTH, buf);
    swprintf(buf, 32, L"%d %%", cs);
    SetDlgItemTextW(hwnd, ID_LBL_STRUCTURE, buf);
    swprintf(buf, 32, L"%d %%", vb);
    SetDlgItemTextW(hwnd, ID_LBL_VBLEED, buf);

    const BOOL dyn = g_settings.dynamic_clouds ? TRUE : FALSE;
    EnableWindow(GetDlgItem(hwnd, ID_CMB_PROVIDER), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_CHK_ICON_EU),
                 dyn && (g_settings.provider == cswx::Provider::DwdIcon) ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, ID_CHK_ICON_SNOW),
                 dyn && (g_settings.provider == cswx::Provider::DwdIcon) ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, ID_CHK_WETNESS), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_CHK_HISTORICAL), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_SLD_SCATTER), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_SLD_BLEND), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_SLD_SMOOTH), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_SLD_STRUCTURE), dyn);
    EnableWindow(GetDlgItem(hwnd, ID_SLD_VBLEED), dyn);
}

void update_telemetry(HWND hwnd)
{
    const cswx::SharedState *st = g_ipc.ptr();
    if (!st)
        return;

    wchar_t hdr[256];
    const wchar_t *sim = !st->sim_connected ? L"SimConnect: Waiting for MSFS 2024"
                         : st->session_active ? L"SimConnect: Connected (In Session)"
                                              : L"SimConnect: Connected (In Menu / Standby)";
    const wchar_t *hook = st->hook_active ? L"Clouds Hook: Active" : L"Clouds Hook: Standby";
    if (st->sim_connected && st->session_active && std::isfinite(st->plane_lat) && std::isfinite(st->plane_lon))
    {
        swprintf(hdr, 256, L"%s  |  %s\nPosition: %.3f°, %.3f°  |  Active GPU grid: %ux%u",
                 sim, hook, st->plane_lat, st->plane_lon, st->active_grid_n, st->active_grid_n);
    }
    else
    {
        swprintf(hdr, 256, L"%s  |  %s\nPosition: --", sim, hook);
    }
    SetDlgItemTextW(hwnd, ID_LBL_STATUS, hdr);

    std::wstring wmsg(st->status_text, st->status_text + strnlen(st->status_text, sizeof(st->status_text)));
    SetDlgItemTextW(hwnd, ID_LBL_LOG, wmsg.c_str());
}

HWND add_ctrl(HWND parent, const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id,
              HFONT font = nullptr)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : g_font), TRUE);
    return c;
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
    {
        g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        g_bold_font = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                  CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        int y = 16;
        add_ctrl(hwnd, L"STATIC", L"ClearStream WX v0.2.0 — Live Weather Controller", SS_LEFT, 18, y, 440, 24, 0, g_bold_font);
        y += 30;
        add_ctrl(hwnd, L"STATIC", L"Initializing...", SS_LEFT, 18, y, 440, 38, ID_LBL_STATUS);
        y += 46;

        add_ctrl(hwnd, L"BUTTON", L"Enable Dynamic Cloud & Precipitation Injection", BS_AUTOCHECKBOX, 18, y, 420, 24,
                 ID_CHK_DYNAMIC, g_bold_font);
        y += 32;

        add_ctrl(hwnd, L"STATIC", L"Weather provider:", SS_LEFT, 18, y + 3, 140, 22, 0);
        HWND cmb = add_ctrl(hwnd, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 170, y, 280, 120, ID_CMB_PROVIDER);
        SendMessageW(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"NOAA GFS (0.25° Global)"));
        SendMessageW(cmb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"DWD ICON (~13 km Global)"));
        y += 32;

        add_ctrl(hwnd, L"BUTTON", L"Use ICON-EU (0.0625°) in Europe", BS_AUTOCHECKBOX, 36, y, 380, 22, ID_CHK_ICON_EU);
        y += 26;
        add_ctrl(hwnd, L"BUTTON", L"Inject Snow Cover from ICON (Experimental)", BS_AUTOCHECKBOX, 36, y, 380, 22,
                 ID_CHK_ICON_SNOW);
        y += 28;
        add_ctrl(hwnd, L"BUTTON", L"Persistent Ground Wetness & Drying (Experimental)", BS_AUTOCHECKBOX, 18, y, 420, 22,
                 ID_CHK_WETNESS);
        y += 28;
        add_ctrl(hwnd, L"BUTTON", L"24h Historical Weather (follow sim UTC clock)", BS_AUTOCHECKBOX, 18, y, 420, 22,
                 ID_CHK_HISTORICAL);
        y += 36;

        auto add_slider = [&](const wchar_t *label, int sld_id, int lbl_id) {
            add_ctrl(hwnd, L"STATIC", label, SS_LEFT, 18, y + 4, 130, 22, 0);
            HWND sld = add_ctrl(hwnd, TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | TBS_HORZ, 155, y, 245, 28, sld_id);
            SendMessageW(sld, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(sld, TBM_SETTICFREQ, 25, 0);
            add_ctrl(hwnd, L"STATIC", L"0 %", SS_RIGHT, 405, y + 4, 48, 22, lbl_id);
            y += 34;
        };
        add_slider(L"Cloud scatter:", ID_SLD_SCATTER, ID_LBL_SCATTER);
        add_slider(L"Cell blending:", ID_SLD_BLEND, ID_LBL_BLEND);
        add_slider(L"Grid smoothing:", ID_SLD_SMOOTH, ID_LBL_SMOOTH);
        add_slider(L"Cloud structure:", ID_SLD_STRUCTURE, ID_LBL_STRUCTURE);
        add_slider(L"Vertical bleed:", ID_SLD_VBLEED, ID_LBL_VBLEED);

        y += 8;
        add_ctrl(hwnd, L"BUTTON", L"Reset Defaults", BS_PUSHBUTTON, 18, y, 130, 28, ID_BTN_RESET);
        add_ctrl(hwnd, L"BUTTON", L"Open Logs & Config Folder", BS_PUSHBUTTON, 160, y, 190, 28, ID_BTN_DATA_DIR);
        y += 38;
        add_ctrl(hwnd, L"STATIC", L"Idle", SS_LEFT | SS_PATHELLIPSIS, 18, y, 440, 22, ID_LBL_LOG);

        sync_ui_from_settings(hwnd);
        update_telemetry(hwnd);
        SetTimer(hwnd, ID_TIMER_POLL, 250, nullptr);
        return 0;
    }
    case WM_COMMAND:
    {
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);
        if (id == ID_CHK_DYNAMIC && code == BN_CLICKED)
        {
            g_settings.dynamic_clouds = (SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED);
            push_settings();
            sync_ui_from_settings(hwnd);
        }
        else if (id == ID_CMB_PROVIDER && code == CBN_SELCHANGE)
        {
            const LRESULT sel = SendDlgItemMessageW(hwnd, id, CB_GETCURSEL, 0, 0);
            g_settings.provider = (sel == 1) ? cswx::Provider::DwdIcon : cswx::Provider::NoaaGfs;
            push_settings();
            sync_ui_from_settings(hwnd);
        }
        else if (id == ID_CHK_ICON_EU && code == BN_CLICKED)
        {
            g_settings.icon_eu = (SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED);
            push_settings();
        }
        else if (id == ID_CHK_ICON_SNOW && code == BN_CLICKED)
        {
            g_settings.inject_snow = (SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED);
            push_settings();
        }
        else if (id == ID_CHK_WETNESS && code == BN_CLICKED)
        {
            g_settings.persistent_wetness = (SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED);
            push_settings();
        }
        else if (id == ID_CHK_HISTORICAL && code == BN_CLICKED)
        {
            g_settings.historical = (SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED);
            push_settings();
        }
        else if (id == ID_BTN_RESET && code == BN_CLICKED)
        {
            g_settings = cswx::WeatherSettings{};
            push_settings();
            sync_ui_from_settings(hwnd);
        }
        else if (id == ID_BTN_DATA_DIR && code == BN_CLICKED)
        {
            const auto dir = cswx::data_dir();
            ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return 0;
    }
    case WM_HSCROLL:
    {
        HWND ctrl = reinterpret_cast<HWND>(lp);
        const int id = GetDlgCtrlID(ctrl);
        if (id == ID_SLD_SCATTER || id == ID_SLD_BLEND || id == ID_SLD_SMOOTH || id == ID_SLD_STRUCTURE ||
            id == ID_SLD_VBLEED)
        {
            const int pos = static_cast<int>(SendMessageW(ctrl, TBM_GETPOS, 0, 0));
            if (id == ID_SLD_SCATTER)
                g_settings.scatter = pos * 0.01f;
            else if (id == ID_SLD_BLEND)
                g_settings.cell_blend = pos * 0.01f;
            else if (id == ID_SLD_SMOOTH)
                g_settings.grid_smooth = pos * 0.01f;
            else if (id == ID_SLD_STRUCTURE)
                g_settings.cloud_structure = pos * 0.01f;
            else
                g_settings.vert_bleed = pos * 0.01f;
            push_settings();
            sync_ui_from_settings(hwnd);
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == ID_TIMER_POLL)
            update_telemetry(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, ID_TIMER_POLL);
        if (g_font)
            DeleteObject(g_font);
        if (g_bold_font)
            DeleteObject(g_bold_font);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nShow)
{
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    HANDLE addon_mtx = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\ClearStreamWX_AddonLoaded");
    if (addon_mtx)
    {
        CloseHandle(addon_mtx);
    }
    else
    {
        const auto log_path = cswx::data_dir() / "clearstream.log";
        if (FILE *lf = _wfsopen(log_path.c_str(), L"w", _SH_DENYNO))
            fclose(lf);
    }

    g_ipc.open();
    g_settings = cswx::load_settings_ini();
    g_ipc.write_settings(g_settings);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"ClearStreamWXWindow";
    RegisterClassExW(&wc);

    RECT rc = { 0, 0, 480, 524 };
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"ClearStream WX v0.2.0",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, hInst, nullptr);
    ShowWindow(g_hwnd, nShow);
    UpdateWindow(g_hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_ipc.close();
    return 0;
}
