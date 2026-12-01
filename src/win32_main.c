// Windows platform layer: desktop embedding behind the icons, D3D11 device and
// swapchain, frame pacing, tray menu, settings and auto-pause.
//
// Two windows:
//  - G.ctrl: hidden top-level window. Owns the tray icon and receives
//    broadcasts (TaskbarCreated, power, session lock, display changes).
//  - G.wall: the render surface, re-parented into the desktop window tree
//    below SHELLDLL_DefView (the icon layer).
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_IE
#define _WIN32_IE 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <wtsapi32.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <math.h>

#include "sokol_gfx.h"
#include "sokol_log.h"
#include "rain_scene.h"

#define APP_NAME L"RainWallpaper"
#define WM_TRAY (WM_APP + 1)
#define TIMER_WATCH 1          // covered-screen check and health check
#define WATCH_INTERVAL_MS 500

enum {
    ID_WEATHER_BASE = 100,     // + weather_id
    ID_HALF_RES = 200,
    ID_FPS30,
    ID_PAUSE,
    ID_AUTOSTART,
    ID_OPEN_LOG,
    ID_EXIT,
};

static const wchar_t* WEATHER_LABELS[WEATHER_COUNT] = {
    L"晴天", L"小雨", L"大雨", L"暴雨（闪电）"
};
static const wchar_t* WEATHER_KEYS[WEATHER_COUNT] = {
    L"sunny", L"drizzle", L"rain", L"storm"
};

// {6FE69556-704A-47A0-8F24-C28D936FDA47}
static const GUID RW_GUID_CONSOLE_DISPLAY_STATE =
    { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };

static struct {
    HINSTANCE inst;
    HWND ctrl, wall;
    HWND parent, defview;
    bool raised;               // 24H2+ desktop layout (icons stay in Progman)
    bool layered;              // wall is a WS_EX_LAYERED child (24H2+ default attach)
    RECT vs;                   // virtual screen, physical pixels
    bool exiting, wall_lost, scene_ok;

    ID3D11Device* dev;
    ID3D11DeviceContext* ctx;
    IDXGISwapChain1* swap;
    ID3D11RenderTargetView* rtv;
    bool flip_model;
    int sw, sh;

    // settings
    int weather;
    bool half_res, fps30, user_paused;
    wchar_t swap_mode[16];     // auto | flip | blt
    wchar_t attach_mode[16];   // auto | progman | workerw (24H2+ layout only)
    bool embed;                // false: run in a normal window (diagnostics)
    bool embed_setting;        // value from settings.ini (--window does not change it)

    // diagnostics
    unsigned long long frames_rendered, presents_ok, presents_failed;
    HRESULT last_present_hr;
    double last_stats;
    unsigned pause_bits;
    wchar_t cover_desc[160];

    // auto-pause state
    bool locked, display_off, covered, on_battery;

    UINT wm_taskbar_created;
    NOTIFYICONDATAW nid;
    HICON icon;
    wchar_t dir[MAX_PATH], ini_path[MAX_PATH], log_path[MAX_PATH], exe_path[MAX_PATH];
    char asset_dir[MAX_PATH * 3];
    HANDLE timer;
    LARGE_INTEGER qpf;
    double last_frame, next_frame;
    int refresh_hz;
} G;

// --------------------------------------------------------------- logging ---
static void log_msg(const char* fmt, ...) {
    if (!G.log_path[0]) return;
    FILE* f = _wfopen(G.log_path, L"ab");
    if (!f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d.%03d  ", st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputs("\r\n", f);
    fclose(f);
}

static void sokol_log_bridge(const char* tag, uint32_t level, uint32_t item, const char* msg,
                             uint32_t line, const char* file, void* user) {
    (void)user; (void)file;
    log_msg("sokol[%s] level=%u item=%u line=%u: %s", tag ? tag : "", level, item, line, msg ? msg : "");
}

static double now_s(void) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)G.qpf.QuadPart;
}

// -------------------------------------------------------------- settings ---
static void load_settings(void) {
    wchar_t buf[32];
    GetPrivateProfileStringW(L"wallpaper", L"weather", L"rain", buf, 32, G.ini_path);
    G.weather = WEATHER_RAIN;
    for (int i = 0; i < WEATHER_COUNT; i++)
        if (!lstrcmpiW(buf, WEATHER_KEYS[i])) G.weather = i;
    G.half_res = GetPrivateProfileIntW(L"wallpaper", L"half_res_drops", 0, G.ini_path) != 0;
    G.fps30 = GetPrivateProfileIntW(L"wallpaper", L"fps30", 0, G.ini_path) != 0;
    GetPrivateProfileStringW(L"advanced", L"swap_mode", L"auto", G.swap_mode, 16, G.ini_path);
    GetPrivateProfileStringW(L"advanced", L"attach", L"auto", G.attach_mode, 16, G.ini_path);
    G.embed_setting = GetPrivateProfileIntW(L"advanced", L"embed", 1, G.ini_path) != 0;
    G.embed = G.embed_setting;
}

static void save_settings(void) {
    WritePrivateProfileStringW(L"wallpaper", L"weather", WEATHER_KEYS[G.weather], G.ini_path);
    WritePrivateProfileStringW(L"wallpaper", L"half_res_drops", G.half_res ? L"1" : L"0", G.ini_path);
    WritePrivateProfileStringW(L"wallpaper", L"fps30", G.fps30 ? L"1" : L"0", G.ini_path);
    WritePrivateProfileStringW(L"advanced", L"swap_mode", G.swap_mode, G.ini_path);
    WritePrivateProfileStringW(L"advanced", L"attach", G.attach_mode, G.ini_path);
    WritePrivateProfileStringW(L"advanced", L"embed", G.embed_setting ? L"1" : L"0", G.ini_path);
}

static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static bool autostart_enabled(void) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    LONG r = RegQueryValueExW(k, APP_NAME, NULL, NULL, NULL, NULL);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static void set_autostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t cmd[MAX_PATH + 4];
        swprintf(cmd, MAX_PATH + 4, L"\"%ls\"", G.exe_path);
        RegSetValueExW(k, APP_NAME, 0, REG_SZ, (const BYTE*)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, APP_NAME);
    }
    RegCloseKey(k);
}

// ----------------------------------------------------------------- icon ---
// A small raindrop, drawn at runtime so the build needs no resource compiler.
static HICON make_icon(int size) {
    BITMAPV5HEADER bi = {0};
    bi.bV5Size = sizeof bi;
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000; bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF; bi.bV5AlphaMask = 0xFF000000;
    void* bits = NULL;
    HDC dc = GetDC(NULL);
    HBITMAP color = CreateDIBSection(dc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    if (!color) return NULL;
    uint32_t* px = (uint32_t*)bits;
    const float s = (float)size;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            // 4x4 supersampling of a drop: circle at the bottom, cone on top
            int hits = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float fx = (x + (sx + 0.5f) / 4) / s, fy = (y + (sy + 0.5f) / 4) / s;
                    float cx = 0.5f, cy = 0.64f, r = 0.30f;
                    float dx = fx - cx, dy = fy - cy;
                    bool in = dx * dx + dy * dy <= r * r;
                    if (!in && fy < cy && fy > 0.06f) {
                        float half = r * (fy - 0.06f) / (cy - 0.06f);
                        in = fabsf(dx) <= half;
                    }
                    hits += in;
                }
            uint32_t a = (uint32_t)(hits * 255 / 16);
            // light blue, straight alpha (icons are not premultiplied)
            px[y * size + x] = a ? ((a << 24) | 0x004FC3F7u) : 0;
        }
    }
    static const BYTE zero_mask[64 * 64 / 8] = {0};
    HBITMAP mask = CreateBitmap(size, size, 1, 1, zero_mask);
    ICONINFO ii = {0};
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = mask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}

// --------------------------------------------------------------- tray ---
static void tray_add(void) {
    memset(&G.nid, 0, sizeof G.nid);
    G.nid.cbSize = sizeof G.nid;
    G.nid.hWnd = G.ctrl;
    G.nid.uID = 1;
    G.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    G.nid.uCallbackMessage = WM_TRAY;
    G.nid.hIcon = G.icon;
    lstrcpynW(G.nid.szTip, L"雨天壁纸", ARRAYSIZE(G.nid.szTip));
    Shell_NotifyIconW(NIM_ADD, &G.nid);
    G.nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &G.nid);
}

static void tray_remove(void) { Shell_NotifyIconW(NIM_DELETE, &G.nid); }

static void apply_menu_command(int id);

static void show_menu(void) {
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < WEATHER_COUNT; i++)
        AppendMenuW(m, MF_STRING | (G.weather == i ? MF_CHECKED : 0), ID_WEATHER_BASE + i, WEATHER_LABELS[i]);
    CheckMenuRadioItem(m, ID_WEATHER_BASE, ID_WEATHER_BASE + WEATHER_COUNT - 1, ID_WEATHER_BASE + G.weather, MF_BYCOMMAND);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (G.half_res ? MF_CHECKED : 0), ID_HALF_RES, L"雨滴半分辨率（更省资源）");
    AppendMenuW(m, MF_STRING | (G.fps30 ? MF_CHECKED : 0), ID_FPS30, L"30 帧（更省资源）");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (G.user_paused ? MF_CHECKED : 0), ID_PAUSE, L"暂停");
    AppendMenuW(m, MF_STRING | (autostart_enabled() ? MF_CHECKED : 0), ID_AUTOSTART, L"开机自动启动");
    AppendMenuW(m, MF_STRING, ID_OPEN_LOG, L"打开日志");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"退出");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(G.ctrl);
    int cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, G.ctrl, NULL);
    PostMessageW(G.ctrl, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (cmd) apply_menu_command(cmd);
}

// ------------------------------------------------------ desktop embedding ---
static void update_virtual_screen(void) {
    G.vs.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    G.vs.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    G.vs.right = G.vs.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    G.vs.bottom = G.vs.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
}

typedef struct { HWND top, defview; } defview_search;

static BOOL CALLBACK find_defview_cb(HWND h, LPARAM lp) {
    defview_search* s = (defview_search*)lp;
    HWND dv = FindWindowExW(h, NULL, L"SHELLDLL_DefView", NULL);
    if (dv) { s->top = h; s->defview = dv; return FALSE; }
    return TRUE;
}

static bool parent_is_progman(void) {
    wchar_t cls[32] = {0};
    GetClassNameW(G.parent, cls, 32);
    return !lstrcmpW(cls, L"Progman");
}

static void place_wall(void) {
    POINT o = { 0, 0 };
    ClientToScreen(G.parent, &o);
    int x = G.vs.left - o.x, y = G.vs.top - o.y;
    int w = G.vs.right - G.vs.left, h = G.vs.bottom - G.vs.top;
    // directly below the icon layer when we share a parent with it
    HWND after = (G.raised && parent_is_progman()) ? G.defview : HWND_TOP;
    BOOL ok = SetWindowPos(G.wall, after, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RECT r = {0};
    GetWindowRect(G.wall, &r);
    log_msg("place: parent client origin=(%ld,%ld) pos=(%d,%d) size=%dx%d ok=%d screen rect=(%ld,%ld)-(%ld,%ld) visible=%d",
            o.x, o.y, x, y, w, h, ok, r.left, r.top, r.right, r.bottom, IsWindowVisible(G.wall));
}

static void log_window(const char* indent, HWND h) {
    wchar_t cls[64] = {0}, title[64] = {0};
    GetClassNameW(h, cls, 64);
    GetWindowTextW(h, title, 64);
    RECT r = {0};
    GetWindowRect(h, &r);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    DWORD cloaked = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    char c8[128], t8[128];
    WideCharToMultiByte(CP_UTF8, 0, cls, -1, c8, sizeof c8, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, title, -1, t8, sizeof t8, NULL, NULL);
    log_msg("%s%p %s \"%s\" pid=%lu rect=(%ld,%ld)-(%ld,%ld) vis=%d cloaked=%lu style=%08lx ex=%08lx%s",
            indent, (void*)h, c8, t8, pid, r.left, r.top, r.right, r.bottom, IsWindowVisible(h), cloaked,
            (unsigned long)GetWindowLongPtrW(h, GWL_STYLE), (unsigned long)GetWindowLongPtrW(h, GWL_EXSTYLE),
            h == G.wall ? "  <== RainWallpaper" : "");
}

static BOOL CALLBACK log_toplevel_cb(HWND h, LPARAM lp) {
    (void)lp;
    wchar_t cls[32] = {0};
    GetClassNameW(h, cls, 32);
    if (!lstrcmpW(cls, L"WorkerW") || !lstrcmpW(cls, L"Progman")) {
        log_window("  top: ", h);
        for (HWND c = GetWindow(h, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT))
            log_window("      child: ", c);
    }
    return TRUE;
}

// Progman and top-level WorkerW windows with their children, in z-order (top first).
static void log_desktop_tree(void) {
    log_msg("desktop tree:");
    EnumWindows(log_toplevel_cb, 0);
}

static bool attach_to_desktop(void) {
    HWND progman = FindWindowW(L"Progman", NULL);
    if (!progman) { log_msg("attach: Progman not found"); return false; }

    // Ask Explorer to create the wallpaper WorkerW layer (undocumented 0x052C).
    DWORD_PTR res = 0;
    SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_ABORTIFHUNG, 1000, &res);

    defview_search s = { NULL, NULL };
    EnumWindows(find_defview_cb, (LPARAM)&s);
    if (!s.defview) {
        // fallback variant of the message used by older tools
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_ABORTIFHUNG, 1000, &res);
        EnumWindows(find_defview_cb, (LPARAM)&s);
    }
    if (!s.defview) { log_msg("attach: SHELLDLL_DefView not found"); return false; }

    HWND parent = NULL;
    if (s.top == progman) {
        // Windows 11 24H2+: icons stay inside Progman, the wallpaper WorkerW
        // is a child of Progman. Default: a layered child of Progman between
        // DefView and that WorkerW. attach=workerw: inside the WorkerW child.
        G.raised = true;
        parent = progman;
        if (!lstrcmpiW(G.attach_mode, L"workerw")) {
            HWND w = FindWindowExW(progman, NULL, L"WorkerW", NULL);
            if (w) parent = w;
            else log_msg("attach: attach=workerw requested but Progman has no WorkerW child");
        }
    } else {
        // Up to 23H2: DefView moved to a top-level WorkerW; the wallpaper
        // WorkerW is the next top-level WorkerW after it.
        G.raised = false;
        parent = FindWindowExW(NULL, s.top, L"WorkerW", NULL);
    }
    if (!parent) { log_msg("attach: wallpaper WorkerW not found (raised=%d)", G.raised); return false; }
    G.parent = parent;
    G.defview = s.defview;

    ShowWindow(G.wall, SW_HIDE);
    LONG_PTR style = GetWindowLongPtrW(G.wall, GWL_STYLE);
    style = (style & ~(LONG_PTR)(WS_POPUP | WS_CAPTION | WS_THICKFRAME)) | WS_CHILD | WS_CLIPSIBLINGS;
    SetWindowLongPtrW(G.wall, GWL_STYLE, style);
    LONG_PTR ex = GetWindowLongPtrW(G.wall, GWL_EXSTYLE);
    G.layered = G.raised && parent == progman;
    if (G.layered) {
        // On 24H2 a plain child of Progman is not composited (Progman has no
        // redirection bitmap): use an opaque layered child. Layered child
        // windows only work when the exe manifest declares Windows 8+.
        SetWindowLongPtrW(G.wall, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    } else {
        SetWindowLongPtrW(G.wall, GWL_EXSTYLE, ex & ~(LONG_PTR)WS_EX_LAYERED);
    }
    SetParent(G.wall, parent);
    if (G.layered) {
        SetLastError(0);
        BOOL la = SetLayeredWindowAttributes(G.wall, 0, 255, LWA_ALPHA);
        BYTE alpha = 0; DWORD flags = 0;
        BOOL lg = GetLayeredWindowAttributes(G.wall, NULL, &alpha, &flags);
        log_msg("attach: SetLayeredWindowAttributes ok=%d err=%lu, get ok=%d alpha=%u flags=%lu",
                la, la ? 0ul : (unsigned long)GetLastError(), lg, alpha, (unsigned long)flags);
    }
    place_wall();
    bool ok = GetParent(G.wall) == parent;
    log_msg("attach: raised=%d attach_mode=%ls parent=%p defview=%p ok=%d layered=%d",
            G.raised, G.attach_mode, (void*)parent, (void*)s.defview, ok,
            (GetWindowLongPtrW(G.wall, GWL_EXSTYLE) & WS_EX_LAYERED) != 0);
    log_desktop_tree();
    return ok;
}

static LRESULT CALLBACK wall_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); return 0; }
    case WM_NCHITTEST:
        if (G.embed) return HTTRANSPARENT;  // the desktop layer never takes input
        break;
    case WM_DESTROY:
        if (!G.embed) { if (!G.exiting) PostQuitMessage(0); return 0; }  // window test mode: closing exits
        if (!G.exiting) G.wall_lost = true;  // e.g. Explorer restarted
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static bool create_wall_window(void) {
    update_virtual_screen();
    G.wall = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"RainWallpaperSurface", L"",
                             WS_POPUP, G.vs.left, G.vs.top, G.vs.right - G.vs.left, G.vs.bottom - G.vs.top,
                             NULL, NULL, G.inst, NULL);
    G.wall_lost = false;
    return G.wall != NULL;
}

// ------------------------------------------------------------- graphics ---
static void release_swapchain(void) {
    if (G.rtv) { ID3D11RenderTargetView_Release(G.rtv); G.rtv = NULL; }
    if (G.swap) { IDXGISwapChain1_Release(G.swap); G.swap = NULL; }
}

static bool create_rtv(void) {
    ID3D11Texture2D* buf = NULL;
    if (FAILED(IDXGISwapChain1_GetBuffer(G.swap, 0, &IID_ID3D11Texture2D, (void**)&buf))) return false;
    HRESULT hr = ID3D11Device_CreateRenderTargetView(G.dev, (ID3D11Resource*)buf, NULL, &G.rtv);
    ID3D11Texture2D_Release(buf);
    return SUCCEEDED(hr);
}

static bool create_swapchain(void) {
    release_swapchain();
    RECT rc;
    GetClientRect(G.wall, &rc);
    G.sw = rc.right - rc.left; G.sh = rc.bottom - rc.top;
    if (G.sw < 1) G.sw = 1;
    if (G.sh < 1) G.sh = 1;

    IDXGIDevice* dxdev = NULL; IDXGIAdapter* adapter = NULL; IDXGIFactory2* factory = NULL;
    ID3D11Device_QueryInterface(G.dev, &IID_IDXGIDevice, (void**)&dxdev);
    if (dxdev) IDXGIDevice_GetAdapter(dxdev, &adapter);
    if (adapter) IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void**)&factory);
    if (!factory) { log_msg("swapchain: no IDXGIFactory2"); goto done; }

    // auto: blt for a layered child (its content goes through the redirection
    // surface), flip otherwise
    bool want_flip = !lstrcmpiW(G.swap_mode, L"flip") || (lstrcmpiW(G.swap_mode, L"blt") && !G.layered);
    for (int attempt = 0; attempt < 2 && !G.swap; attempt++) {
        bool flip = attempt == 0 ? want_flip : !want_flip;
        DXGI_SWAP_CHAIN_DESC1 d = {0};
        d.Width = (UINT)G.sw; d.Height = (UINT)G.sh;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = flip ? 2 : 1;
        d.SwapEffect = flip ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
        d.Scaling = DXGI_SCALING_STRETCH;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        HRESULT hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown*)G.dev, G.wall, &d, NULL, NULL, &G.swap);
        log_msg("swapchain: %s %dx%d hr=0x%08lx", flip ? "flip-discard" : "blt-discard", G.sw, G.sh, (unsigned long)hr);
        if (SUCCEEDED(hr)) G.flip_model = flip;
        else G.swap = NULL;
    }
    if (G.swap) {
        IDXGIFactory2_MakeWindowAssociation(factory, G.wall, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        if (!create_rtv()) { log_msg("swapchain: render target view failed"); release_swapchain(); }
    }
done:
    if (factory) IDXGIFactory2_Release(factory);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxdev) IDXGIDevice_Release(dxdev);
    return G.swap != NULL;
}

static float system_dpi_scale(void) {
    UINT dpi = GetDpiForSystem();
    return dpi ? (float)dpi / 96.0f : 1.0f;
}

static bool gfx_init(void) {
    UINT flags = 0;
#ifdef RAIN_D3D_DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, levels, ARRAYSIZE(levels),
                                   D3D11_SDK_VERSION, &G.dev, &got, &G.ctx);
    if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG)) {
        // the debug layer needs the optional "Graphics Tools" Windows feature
        log_msg("d3d11: debug layer unavailable hr=0x%08lx, continuing without it", (unsigned long)hr);
        flags &= ~(UINT)D3D11_CREATE_DEVICE_DEBUG;
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &G.dev, &got, &G.ctx);
    }
    if (FAILED(hr)) {
        log_msg("d3d11: hardware device failed hr=0x%08lx, trying WARP", (unsigned long)hr);
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, flags, levels, ARRAYSIZE(levels),
                               D3D11_SDK_VERSION, &G.dev, &got, &G.ctx);
    }
    if (FAILED(hr)) { log_msg("d3d11: no device hr=0x%08lx", (unsigned long)hr); return false; }
    log_msg("d3d11: feature level 0x%x", (unsigned)got);

    if (!create_swapchain()) return false;

    sg_desc desc = {0};
    desc.environment.defaults.color_format = SG_PIXELFORMAT_BGRA8;
    desc.environment.defaults.depth_format = SG_PIXELFORMAT_NONE;
    desc.environment.defaults.sample_count = 1;
    desc.environment.d3d11.device = G.dev;
    desc.environment.d3d11.device_context = G.ctx;
    desc.logger.func = sokol_log_bridge;
    sg_setup(&desc);

    scene_config cfg = {0};
    cfg.asset_dir = G.asset_dir;
    cfg.width = G.sw; cfg.height = G.sh;
    cfg.dpi_scale = system_dpi_scale();
    cfg.half_res_water = G.half_res;
    cfg.weather = (weather_id)G.weather;
    cfg.water_flip_y = false;
    cfg.color_format = SG_PIXELFORMAT_BGRA8;
    cfg.seed = (unsigned long long)GetTickCount64();
    G.scene_ok = scene_init(&cfg);
    if (!G.scene_ok) log_msg("scene_init failed (assets in %s?)", G.asset_dir);
    return G.scene_ok;
}

static void gfx_shutdown(void) {
    if (G.scene_ok) { scene_shutdown(); G.scene_ok = false; }
    if (sg_isvalid()) sg_shutdown();
    release_swapchain();
    if (G.ctx) { ID3D11DeviceContext_ClearState(G.ctx); ID3D11DeviceContext_Release(G.ctx); G.ctx = NULL; }
    if (G.dev) { ID3D11Device_Release(G.dev); G.dev = NULL; }
}

static void resize_if_needed(void) {
    RECT old = G.vs;
    update_virtual_screen();
    if (!memcmp(&old, &G.vs, sizeof old) && G.swap) return;
    if (G.wall && G.parent) place_wall();
    RECT rc;
    GetClientRect(G.wall, &rc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w < 1 || h < 1) return;
    if (G.swap && (w != G.sw || h != G.sh)) {
        if (G.rtv) { ID3D11RenderTargetView_Release(G.rtv); G.rtv = NULL; }
        HRESULT hr = IDXGISwapChain1_ResizeBuffers(G.swap, 0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr) || !create_rtv()) { log_msg("resize failed hr=0x%08lx", (unsigned long)hr); create_swapchain(); }
        G.sw = w; G.sh = h;
    }
    if (G.scene_ok) scene_resize(G.sw, G.sh, system_dpi_scale());
    log_msg("resize: %dx%d", G.sw, G.sh);
}

// Rebuild the wall window and swapchain, e.g. after Explorer restarted.
static void rebuild_wall(void) {
    static double last_try = -10;
    double t = now_s();
    if (t - last_try < 2.0) return;  // Explorer may still be starting up
    last_try = t;
    log_msg("rebuild: wall window lost or detached");
    release_swapchain();
    if (G.wall && IsWindow(G.wall)) { G.exiting = true; DestroyWindow(G.wall); G.exiting = false; }
    G.wall = NULL;
    if (!create_wall_window() || !attach_to_desktop()) { log_msg("rebuild: attach failed, retry later"); return; }
    if (!create_swapchain()) return;
    if (G.scene_ok) scene_resize(G.sw, G.sh, system_dpi_scale());
}

// ----------------------------------------------------------- auto pause ---
typedef struct {
    RECT mon[16];
    bool covered[16];
    int count;
} cover_state;

static BOOL CALLBACK monitor_cb(HMONITOR m, HDC dc, LPRECT r, LPARAM lp) {
    (void)m; (void)dc;
    cover_state* s = (cover_state*)lp;
    if (s->count < 16) { s->mon[s->count] = *r; s->covered[s->count] = false; s->count++; }
    return TRUE;
}

static BOOL CALLBACK cover_window_cb(HWND h, LPARAM lp) {
    cover_state* s = (cover_state*)lp;
    if (h == G.ctrl || h == G.wall || !IsWindowVisible(h) || IsIconic(h)) return TRUE;
    // Only real app windows count: maximized windows, or the foreground
    // window when it fills a monitor (fullscreen apps and games). Invisible
    // full-screen overlays are never the foreground window.
    bool zoomed_win = IsZoomed(h) != 0;
    if (!zoomed_win && h != GetForegroundWindow()) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (ex & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return TRUE;
    wchar_t cls[64];
    GetClassNameW(h, cls, 64);
    if (!lstrcmpW(cls, L"Progman") || !lstrcmpW(cls, L"WorkerW") ||
        !lstrcmpW(cls, L"Shell_TrayWnd") || !lstrcmpW(cls, L"Shell_SecondaryTrayWnd")) return TRUE;
    RECT r;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(h, &r);
    bool zoomed = zoomed_win;
    for (int i = 0; i < s->count; i++) {
        RECT m = s->mon[i];
        bool full = r.left <= m.left && r.top <= m.top && r.right >= m.right && r.bottom >= m.bottom;
        RECT x;
        bool on_this = IntersectRect(&x, &r, &m) && (x.right - x.left) * (x.bottom - x.top) * 2 >= (r.right - r.left) * (r.bottom - r.top);
        if (full || (zoomed && on_this)) {
            if (!s->covered[i]) {
                wchar_t title[64] = {0};
                GetWindowTextW(h, title, 64);
                swprintf(G.cover_desc, 160, L"%ls \"%ls\" %ls", cls, title, zoomed ? L"(maximized)" : L"(fills monitor)");
            }
            s->covered[i] = true;
        }
    }
    return TRUE;
}

static bool all_monitors_covered(void) {
    cover_state s;
    memset(&s, 0, sizeof s);
    EnumDisplayMonitors(NULL, NULL, monitor_cb, (LPARAM)&s);
    if (s.count == 0) return false;
    EnumWindows(cover_window_cb, (LPARAM)&s);
    for (int i = 0; i < s.count; i++) if (!s.covered[i]) return false;
    return true;
}

static void update_power_state(void) {
    SYSTEM_POWER_STATUS ps;
    G.on_battery = GetSystemPowerStatus(&ps) && ps.ACLineStatus == 0;
}

static bool is_paused(void) {
    return G.user_paused || G.locked || G.display_off || G.covered || !G.swap || !G.scene_ok;
}

static int target_fps(void) { return (G.fps30 || G.on_battery) ? 30 : 60; }

static void log_pause_change(void) {
    unsigned bits = (G.user_paused ? 1u : 0) | (G.locked ? 2u : 0) | (G.display_off ? 4u : 0) |
                    (G.covered ? 8u : 0) | (!G.swap ? 16u : 0) | (!G.scene_ok ? 32u : 0);
    if (bits == G.pause_bits) return;
    G.pause_bits = bits;
    char cover[320] = "";
    if (G.covered) WideCharToMultiByte(CP_UTF8, 0, G.cover_desc, -1, cover, sizeof cover, NULL, NULL);
    log_msg("pause state: %s user=%d locked=%d display_off=%d covered=%d no_swapchain=%d no_scene=%d %s",
            bits ? "PAUSED" : "running", G.user_paused, G.locked, G.display_off, G.covered,
            !G.swap, !G.scene_ok, cover);
}

static void watch_tick(void) {
    bool was = is_paused();
    G.cover_desc[0] = 0;
    G.covered = all_monitors_covered();
    // health check: Explorer may have destroyed or re-stacked our window
    if (G.embed) {
        if (G.wall_lost || !G.wall || !IsWindow(G.wall) || !G.parent || !IsWindow(G.parent) || GetParent(G.wall) != G.parent) {
            rebuild_wall();
        } else if (G.raised && parent_is_progman() && GetWindow(G.wall, GW_HWNDPREV) != G.defview && IsWindow(G.defview)) {
            log_msg("health: z-order changed, re-placing below the icon layer");
            place_wall();
        }
    }
    if (was && !is_paused()) G.last_frame = now_s();  // no time jump after a pause
    log_pause_change();
    double t = now_s();
    if (t - G.last_stats >= 10.0) {
        G.last_stats = t;
        log_msg("stats: frames=%llu presents_ok=%llu presents_failed=%llu last_present_hr=0x%08lx fps_target=%d drops=%d",
                G.frames_rendered, G.presents_ok, G.presents_failed, (unsigned long)G.last_present_hr,
                target_fps(), G.scene_ok ? scene_drop_count() : -1);
    }
}

// ------------------------------------------------------------- commands ---
static void apply_menu_command(int id) {
    if (id >= ID_WEATHER_BASE && id < ID_WEATHER_BASE + WEATHER_COUNT) {
        G.weather = id - ID_WEATHER_BASE;
        if (G.scene_ok) scene_set_weather((weather_id)G.weather);
    } else if (id == ID_HALF_RES) {
        G.half_res = !G.half_res;
        if (G.scene_ok) scene_set_half_res(G.half_res);
    } else if (id == ID_FPS30) {
        G.fps30 = !G.fps30;
    } else if (id == ID_PAUSE) {
        G.user_paused = !G.user_paused;
        if (!G.user_paused) G.last_frame = now_s();
    } else if (id == ID_AUTOSTART) {
        set_autostart(!autostart_enabled());
    } else if (id == ID_OPEN_LOG) {
        ShellExecuteW(NULL, L"open", G.log_path, NULL, NULL, SW_SHOWNORMAL);
    } else if (id == ID_EXIT) {
        PostQuitMessage(0);
    }
    save_settings();
}

static LRESULT CALLBACK ctrl_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == G.wm_taskbar_created && G.wm_taskbar_created) {
        log_msg("TaskbarCreated: Explorer restarted");
        tray_add();
        rebuild_wall();
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        if (LOWORD(lp) == WM_CONTEXTMENU || LOWORD(lp) == NIN_SELECT)
            show_menu();
        return 0;
    case WM_TIMER:
        if (wp == TIMER_WATCH) watch_tick();
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        resize_if_needed();
        return 0;
    case WM_SETTINGCHANGE:
        if (wp == SPI_SETWORKAREA) resize_if_needed();
        return 0;
    case WM_WTSSESSION_CHANGE:
        if (wp == WTS_SESSION_LOCK) G.locked = true;
        else if (wp == WTS_SESSION_UNLOCK) { G.locked = false; G.last_frame = now_s(); }
        return 0;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMPOWERSTATUSCHANGE) update_power_state();
        else if (wp == PBT_POWERSETTINGCHANGE) {
            const POWERBROADCAST_SETTING* s = (const POWERBROADCAST_SETTING*)lp;
            if (s && IsEqualGUID(&s->PowerSetting, &RW_GUID_CONSOLE_DISPLAY_STATE) && s->DataLength >= sizeof(DWORD)) {
                DWORD state = *(const DWORD*)s->Data;  // 0 off, 1 on, 2 dimmed
                G.display_off = state == 0;
                if (!G.display_off) G.last_frame = now_s();
            }
        }
        return TRUE;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ------------------------------------------------------------ main loop ---
// Returns false when the scene had nothing new to draw.
static bool render_frame(void) {
    double t = now_s();
    double dt = t - G.last_frame;
    G.last_frame = t;
    if (dt > 0.25) dt = 0.25;

    POINT pt;
    if (GetCursorPos(&pt)) {
        float w = (float)(G.vs.right - G.vs.left), h = (float)(G.vs.bottom - G.vs.top);
        if (w > 0 && h > 0)
            scene_set_cursor((pt.x - G.vs.left) / w * 2 - 1, (pt.y - G.vs.top) / h * 2 - 1);
    }
    if (!scene_update(dt)) return false;  // nothing changed (e.g. sunny and still)

    sg_swapchain sc = {0};
    sc.width = G.sw; sc.height = G.sh;
    sc.sample_count = 1;
    sc.color_format = SG_PIXELFORMAT_BGRA8;
    sc.depth_format = SG_PIXELFORMAT_NONE;
    sc.d3d11.render_view = G.rtv;
    scene_render(&sc);

    // Sync to vblank when the refresh rate is a multiple of the target fps;
    // otherwise the waitable timer does the pacing.
    int fps = target_fps();
    UINT interval = 0;
    if (G.refresh_hz > 0) {
        int n = (G.refresh_hz + fps / 2) / fps;
        if (n >= 1 && n <= 4 && abs(G.refresh_hz - n * fps) <= 2) interval = (UINT)n;
    }
    HRESULT hr = IDXGISwapChain1_Present(G.swap, interval, 0);
    G.frames_rendered++;
    if (SUCCEEDED(hr)) G.presents_ok++; else G.presents_failed++;
    if (G.frames_rendered == 1 || (FAILED(hr) && hr != G.last_present_hr))
        log_msg("present: frame %llu interval=%u hr=0x%08lx", G.frames_rendered, interval, (unsigned long)hr);
    G.last_present_hr = hr;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        log_msg("present: device lost hr=0x%08lx, recreating", (unsigned long)hr);
        gfx_shutdown();
        if (!gfx_init()) log_msg("present: re-init failed");
    }
    return true;
}

static void wait_until(double deadline) {
    double wait = deadline - now_s();
    if (wait <= 0) {
        MsgWaitForMultipleObjectsEx(0, NULL, 0, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        return;
    }
    if (G.timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(wait * 1e7);
        SetWaitableTimer(G.timer, &due, 0, NULL, NULL, FALSE);
        MsgWaitForMultipleObjectsEx(1, &G.timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    } else {
        MsgWaitForMultipleObjectsEx(0, NULL, (DWORD)(wait * 1000), QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

static void query_refresh_rate(void) {
    DEVMODEW dm = {0};
    dm.dmSize = sizeof dm;
    G.refresh_hz = EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) ? (int)dm.dmDisplayFrequency : 0;
    if (G.refresh_hz <= 1) G.refresh_hz = 0;
}

static void init_paths(void) {
    GetModuleFileNameW(NULL, G.exe_path, MAX_PATH);
    lstrcpynW(G.dir, G.exe_path, MAX_PATH);
    wchar_t* slash = wcsrchr(G.dir, L'\\');
    if (slash) *slash = 0;
    wchar_t assets[MAX_PATH];
    swprintf(assets, MAX_PATH, L"%ls\\assets", G.dir);
    WideCharToMultiByte(CP_UTF8, 0, assets, -1, G.asset_dir, (int)sizeof G.asset_dir, NULL, NULL);

    wchar_t appdata[MAX_PATH];
    if (GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH)) {
        wchar_t folder[MAX_PATH];
        swprintf(folder, MAX_PATH, L"%ls\\%ls", appdata, APP_NAME);
        CreateDirectoryW(folder, NULL);
        swprintf(G.ini_path, MAX_PATH, L"%ls\\settings.ini", folder);
        swprintf(G.log_path, MAX_PATH, L"%ls\\log.txt", folder);
    } else {
        swprintf(G.ini_path, MAX_PATH, L"%ls\\settings.ini", G.dir);
        swprintf(G.log_path, MAX_PATH, L"%ls\\log.txt", G.dir);
    }
    // keep the log small: start fresh when it grows past 256 KB
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(G.log_path, GetFileExInfoStandard, &fa) && fa.nFileSizeLow > 256 * 1024 && !fa.nFileSizeHigh)
        DeleteFileW(G.log_path);
}

static void log_os_version(void) {
    typedef LONG (WINAPI *RtlGetVersionFn)(OSVERSIONINFOW*);
    RtlGetVersionFn fn = (RtlGetVersionFn)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW v = {0};
    v.dwOSVersionInfoSize = sizeof v;
    if (fn && fn(&v) == 0) log_msg("start: Windows %lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    // GetVersionExW reports 10.0 only when the manifest is embedded (6.2 otherwise)
    OSVERSIONINFOW m = {0};
    m.dwOSVersionInfoSize = sizeof m;
#ifdef _MSC_VER
#pragma warning(suppress: 4996)
#endif
    BOOL got = GetVersionExW(&m);
    log_msg("manifest: %s (GetVersionEx %lu.%lu)",
            got && m.dwMajorVersion >= 10 ? "embedded" : "MISSING - layered child windows will not draw",
            (unsigned long)m.dwMajorVersion, (unsigned long)m.dwMinorVersion);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    (void)prev; (void)cmd; (void)show;
    G.inst = inst;
    QueryPerformanceFrequency(&G.qpf);

    HANDLE mutex = CreateMutexW(NULL, TRUE, L"Local\\RainWallpaper.Singleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"雨天壁纸已经在运行，可以在任务栏右下角的托盘图标里设置。", L"雨天壁纸", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    init_paths();
    log_os_version();
    load_settings();
    save_settings();  // write every key once so settings.ini shows all options
    update_power_state();
    query_refresh_rate();

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = ctrl_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"RainWallpaperControl";
    RegisterClassExW(&wc);
    wc.lpfnWndProc = wall_proc;
    wc.lpszClassName = L"RainWallpaperSurface";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    RegisterClassExW(&wc);

    // hidden top-level window (not message-only: it must get broadcasts)
    G.ctrl = CreateWindowExW(WS_EX_TOOLWINDOW, L"RainWallpaperControl", L"RainWallpaper", WS_POPUP,
                             0, 0, 0, 0, NULL, NULL, inst, NULL);
    G.wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    G.icon = make_icon(GetSystemMetrics(SM_CXSMICON) >= 20 ? 32 : 16);
    tray_add();
    WTSRegisterSessionNotification(G.ctrl, NOTIFY_FOR_THIS_SESSION);
    HPOWERNOTIFY pn = RegisterPowerSettingNotification(G.ctrl, &RW_GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);

    if (wcsstr(GetCommandLineW(), L"--window")) G.embed = false;
    if (!G.embed) {
        // Diagnostics: render into a normal window instead of the desktop layer.
        update_virtual_screen();
        G.wall = CreateWindowExW(0, L"RainWallpaperSurface", L"雨天壁纸（窗口测试模式，关闭窗口即退出）",
                                 WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 760,
                                 NULL, NULL, inst, NULL);
        log_msg("window mode: embed=0, not attaching to the desktop");
    }
    if (G.embed && (!create_wall_window() || !attach_to_desktop())) {
        MessageBoxW(NULL, L"无法把壁纸放到桌面图标后面。详细信息见日志：%APPDATA%\\RainWallpaper\\log.txt",
                    L"雨天壁纸", MB_OK | MB_ICONERROR);
        tray_remove();
        return 1;
    }
    if (!gfx_init()) {
        MessageBoxW(NULL, L"图形初始化失败。请确认 assets 文件夹和 exe 在同一目录。详细信息见日志。",
                    L"雨天壁纸", MB_OK | MB_ICONERROR);
        gfx_shutdown();
        tray_remove();
        return 1;
    }

    G.timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!G.timer) G.timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    SetTimer(G.ctrl, TIMER_WATCH, WATCH_INTERVAL_MS, NULL);
    log_msg("running: %dx%d, refresh %d Hz, weather %d, half_res %d, fps30 %d, %s layout, %s swapchain",
            G.sw, G.sh, G.refresh_hz, G.weather, G.half_res, G.fps30,
            G.raised ? (G.layered ? "24H2+ layered-child" : "24H2+ workerw-child") : "classic",
            G.flip_model ? "flip" : "blt");

    G.last_frame = G.next_frame = now_s();
    bool running = true;
    while (running) {
        if (is_paused()) {
            // sleep until any message arrives (timer ticks, tray, broadcasts)
            MsgWaitForMultipleObjectsEx(0, NULL, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        } else {
            wait_until(G.next_frame);
        }
        MSG m;
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { running = false; break; }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        if (!running) break;
        if (G.wall_lost) rebuild_wall();
        if (is_paused()) continue;
        double t = now_s();
        if (t >= G.next_frame - 0.0005) {
            double period = 1.0 / target_fps();
            if (render_frame()) {
                G.next_frame += period;
                if (G.next_frame < t) G.next_frame = t + period * 0.5;
            } else {
                G.next_frame = t + 0.1;  // still scene: only poll the cursor at 10 Hz
            }
        }
    }

    log_msg("exit");
    G.exiting = true;
    KillTimer(G.ctrl, TIMER_WATCH);
    if (pn) UnregisterPowerSettingNotification(pn);
    WTSUnRegisterSessionNotification(G.ctrl);
    tray_remove();
    gfx_shutdown();
    if (G.wall) DestroyWindow(G.wall);
    if (!G.raised && G.parent && IsWindow(G.parent)) {
        // Classic layout: the WorkerW does not repaint the area we covered.
        // Re-apply the user's current wallpaper path (never NULL or "", which
        // would reset or remove it) without saving anything.
        RedrawWindow(G.parent, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
        wchar_t wp[MAX_PATH] = {0};
        if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, wp, 0) && wp[0])
            SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, wp, SPIF_SENDCHANGE);
    }
    if (G.timer) CloseHandle(G.timer);
    DestroyWindow(G.ctrl);
    if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
    return 0;
}
