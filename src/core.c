/*
 * PoqHD DirectDraw layer: settings, window, mouse mapping and API hooks.
 *
 * The game believes it runs in an exclusive full screen mode of its own
 * resolution (1920x1080 in game, 800x600 in the menus). The window really
 * is a borderless window covering the monitor at its native resolution, or a
 * normal resizable window (Alt+Enter, F11); the game picture is scaled into
 * the "viewport" and everything the game learns about the mouse and window
 * geometry is translated into its coordinates.
 */
#include <windows.h>
#include <windowsx.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "core.h"
#include "render_d3d11.h"
#include "poqhd.h"

DDSTATE g_ddraw;
CONFIG g_config;

/* -------------------------------------------------------------------------
 * settings
 */

static void core_load_config()
{
    char* ini = g_config.ini_path;
    char path[MAX_PATH];

    GetModuleFileNameA(NULL, path, sizeof(path));

    char* name = strrchr(path, '\\');
    strncpy(g_config.process_file_name, name ? name + 1 : path, sizeof(g_config.process_file_name) - 1);

    char* ext = strrchr(g_config.process_file_name, '.');

    if (ext)
        *ext = 0;

    if (name)
        name[1] = 0;

    strncpy(g_config.game_path, path, sizeof(g_config.game_path) - 1);
    _snprintf(ini, MAX_PATH - 1, "%sddraw.ini", g_config.game_path);

    g_config.filter = GetPrivateProfileIntA("PoqHD", "filter", FILTER_CUBIC, ini);

    g_config.vsync = GetPrivateProfileIntA("PoqHD", "vsync", 0, ini);
    g_config.screenshot_key = GetPrivateProfileIntA("PoqHD", "screenshot_key", VK_SNAPSHOT, ini);

    char dir[MAX_PATH];
    GetPrivateProfileStringA("PoqHD", "screenshot_dir", ".\\Screenshots\\", dir, sizeof(dir), ini);
    strncpy(g_config.screenshot_dir, dir, sizeof(g_config.screenshot_dir) - 1);

    g_config.windowed = GetPrivateProfileIntA("PoqHD", "window_mode", 0, ini) == 1;
    g_config.window.left = GetPrivateProfileIntA("PoqHD", "window_x", CW_USEDEFAULT, ini);
    g_config.window.top = GetPrivateProfileIntA("PoqHD", "window_y", CW_USEDEFAULT, ini);
    g_config.window.right = GetPrivateProfileIntA("PoqHD", "window_width", 0, ini);
    g_config.window.bottom = GetPrivateProfileIntA("PoqHD", "window_height", 0, ini);
    g_config.window_max = GetPrivateProfileIntA("PoqHD", "window_maximized", 0, ini);
}

static void core_ini_int(const char* key, int value)
{
    char buf[16];
    _snprintf(buf, sizeof(buf), "%d", value);
    WritePrivateProfileStringA("PoqHD", key, buf, g_config.ini_path);
}

/* -------------------------------------------------------------------------
 * coordinates
 *
 * "real" = window client pixels, "game" = the game's display mode pixels.
 */

static void core_real_to_game(int* x, int* y)
{
    VIEWPORT* vp = &g_ddraw.render.viewport;

    if (!g_ddraw.width || vp->width <= 0 || vp->height <= 0)
        return;

    int gx = (int)roundf((*x - vp->x) * (float)g_ddraw.width / vp->width);
    int gy = (int)roundf((*y - vp->y) * (float)g_ddraw.height / vp->height);

    gx = max(0, min(gx, g_ddraw.width - 1));
    gy = max(0, min(gy, g_ddraw.height - 1));

    poqhd_ui_map_mouse(&gx, &gy);

    *x = gx;
    *y = gy;
}

static void core_game_to_real(int* x, int* y)
{
    VIEWPORT* vp = &g_ddraw.render.viewport;

    if (!g_ddraw.width)
        return;

    *x = vp->x + (int)roundf(*x * (float)vp->width / g_ddraw.width);
    *y = vp->y + (int)roundf(*y * (float)vp->height / g_ddraw.height);
}

static BOOL core_active()
{
    return g_ddraw.hwnd && g_ddraw.width && g_ddraw.exclusive;
}

/* -------------------------------------------------------------------------
 * hooks (import address tables of the game's own modules)
 */

BOOL WINAPI fake_GetCursorPos(LPPOINT pt)
{
    POINT p;

    if (!GetCursorPos(&p))
        return FALSE;

    if (core_active() && ScreenToClient(g_ddraw.hwnd, &p))
    {
        int x = p.x, y = p.y;
        core_real_to_game(&x, &y);
        p.x = x;
        p.y = y;
    }

    if (pt)
        *pt = p;

    return TRUE;
}

static BOOL WINAPI fake_SetCursorPos(int x, int y)
{
    if (!core_active())
        return SetCursorPos(x, y);

    POINT p;
    core_game_to_real(&x, &y);
    p.x = x;
    p.y = y;

    return ClientToScreen(g_ddraw.hwnd, &p) && SetCursorPos(p.x, p.y);
}

/* the game's "screen" is its display mode, so for its window screen and client coordinates are the same */
static BOOL WINAPI fake_ScreenToClient(HWND hwnd, LPPOINT pt)
{
    if (!core_active())
        return ScreenToClient(hwnd, pt);

    if (hwnd != g_ddraw.hwnd)
        return ClientToScreen(g_ddraw.hwnd, pt) && ScreenToClient(hwnd, pt);

    return TRUE;
}

static BOOL WINAPI fake_ClientToScreen(HWND hwnd, LPPOINT pt)
{
    if (!core_active())
        return ClientToScreen(hwnd, pt);

    if (hwnd != g_ddraw.hwnd)
        return ClientToScreen(hwnd, pt) && ScreenToClient(g_ddraw.hwnd, pt);

    return TRUE;
}

static int WINAPI fake_MapWindowPoints(HWND from, HWND to, LPPOINT pts, UINT n)
{
    if (core_active())
    {
        if (to == HWND_DESKTOP)
        {
            if (from == g_ddraw.hwnd)
                return 0;

            MapWindowPoints(from, to, pts, n);
            return MapWindowPoints(HWND_DESKTOP, g_ddraw.hwnd, pts, n);
        }

        if (from == HWND_DESKTOP)
        {
            if (to == g_ddraw.hwnd)
                return 0;

            MapWindowPoints(g_ddraw.hwnd, HWND_DESKTOP, pts, n);
            return MapWindowPoints(from, to, pts, n);
        }
    }

    return MapWindowPoints(from, to, pts, n);
}

static BOOL WINAPI fake_GetClientRect(HWND hwnd, LPRECT rc)
{
    if (rc && core_active() && (hwnd == g_ddraw.hwnd || hwnd == GetDesktopWindow()))
    {
        SetRect(rc, 0, 0, g_ddraw.width, g_ddraw.height);
        return TRUE;
    }

    return GetClientRect(hwnd, rc);
}

static BOOL WINAPI fake_GetWindowRect(HWND hwnd, LPRECT rc)
{
    if (rc && core_active())
    {
        if (hwnd == g_ddraw.hwnd || hwnd == GetDesktopWindow())
        {
            SetRect(rc, 0, 0, g_ddraw.width, g_ddraw.height);
            return TRUE;
        }

        if (GetWindowRect(hwnd, rc))
        {
            MapWindowPoints(HWND_DESKTOP, g_ddraw.hwnd, (LPPOINT)rc, 2);
            return TRUE;
        }

        return FALSE;
    }

    return GetWindowRect(hwnd, rc);
}

/*
 * The game's screen is its display mode. This also matters for Gfx3D's CDD,
 * which sizes its offscreen buffers by the screen: save game thumbnails are
 * scaled down from that buffer and showed only its top left quarter when the
 * desktop was larger than the game resolution.
 */
static int WINAPI fake_GetSystemMetrics(int index)
{
    if (g_ddraw.width && (index == SM_CXSCREEN || index == SM_CYSCREEN))
        return index == SM_CXSCREEN ? g_ddraw.width : g_ddraw.height;

    return GetSystemMetrics(index);
}

/* the game window is placed by us; other top level windows are positioned in game coordinates */
static BOOL WINAPI fake_SetWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    if (core_active())
    {
        if (hwnd == g_ddraw.hwnd)
        {
            UINT keep = SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER;

            if ((flags & keep) != keep)
                return TRUE;
        }
        else if (!IsChild(g_ddraw.hwnd, hwnd) && !(GetWindowLongA(hwnd, GWL_STYLE) & WS_CHILD))
        {
            POINT pt = { 0, 0 };

            if (ClientToScreen(g_ddraw.hwnd, &pt))
            {
                x += pt.x;
                y += pt.y;
            }
        }
    }

    return SetWindowPos(hwnd, after, x, y, cx, cy, flags);
}

static BOOL WINAPI fake_MoveWindow(HWND hwnd, int x, int y, int cx, int cy, BOOL repaint)
{
    if (core_active())
    {
        if (hwnd == g_ddraw.hwnd)
            return TRUE;

        if (!IsChild(g_ddraw.hwnd, hwnd) && !(GetWindowLongA(hwnd, GWL_STYLE) & WS_CHILD))
        {
            POINT pt = { 0, 0 };

            if (ClientToScreen(g_ddraw.hwnd, &pt))
            {
                x += pt.x;
                y += pt.y;
            }
        }
    }

    return MoveWindow(hwnd, x, y, cx, cy, repaint);
}

static BOOL WINAPI fake_ClipCursor(const RECT* rc)
{
    /* full screen the window covers the monitor; in a window the mouse stays free */
    return core_active() ? TRUE : ClipCursor(rc);
}

static HWND WINAPI fake_WindowFromPoint(POINT pt)
{
    if (!core_active())
        return WindowFromPoint(pt);

    return ClientToScreen(g_ddraw.hwnd, &pt) ? WindowFromPoint(pt) : NULL;
}

/* keys only count while the game is in front and the settings overlay is closed */
static SHORT WINAPI fake_GetAsyncKeyState(int key)
{
    if (core_active() && (GetForegroundWindow() != g_ddraw.hwnd || poqhd_menu_is_open()))
        return 0;

    /* the game polls Print Screen for its own screenshot (a 6 MB BMP written on the game thread); ours is the PNG */
    if (key == g_config.screenshot_key)
        return 0;

    /* Alt+Enter is ours: the game would switch to its own 800x600 window mode */
    if (core_active() && (key == VK_RETURN || key == VK_MENU || key == VK_LMENU || key == VK_RMENU) &&
        (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState(VK_RETURN) & 0x8000))
        return 0;

    return GetAsyncKeyState(key);
}

static SHORT WINAPI fake_GetKeyState(int key)
{
    if (core_active() && (key == VK_RETURN || key == VK_MENU || key == VK_LMENU || key == VK_RMENU) &&
        (GetKeyState(VK_MENU) & 0x8000) && (GetKeyState(VK_RETURN) & 0x8000))
        return 0;

    return GetKeyState(key);
}

static void core_map_msg(LPMSG msg)
{
    if (msg && core_active() && ScreenToClient(g_ddraw.hwnd, &msg->pt))
    {
        int x = msg->pt.x, y = msg->pt.y;
        core_real_to_game(&x, &y);
        msg->pt.x = x;
        msg->pt.y = y;
    }
}

static BOOL WINAPI fake_PeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove)
{
    BOOL result = PeekMessageA(msg, hwnd, min, max, remove);

    if (result)
        core_map_msg(msg);

    return result;
}

static BOOL WINAPI fake_GetMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max)
{
    BOOL result = GetMessageA(msg, hwnd, min, max);

    if (result > 0)
        core_map_msg(msg);

    return result;
}

/* the display mode is never changed */
static LONG WINAPI fake_ChangeDisplaySettingsA(DEVMODEA* mode, DWORD flags)
{
    return DISP_CHANGE_SUCCESSFUL;
}

static LONG WINAPI fake_ChangeDisplaySettingsExA(LPCSTR dev, DEVMODEA* mode, HWND hwnd, DWORD flags, LPVOID param)
{
    return DISP_CHANGE_SUCCESSFUL;
}

/* our window procedure must stay in front of whatever the game installs later */
static LONG WINAPI fake_SetWindowLongA(HWND hwnd, int index, LONG value)
{
    if (hwnd == g_ddraw.hwnd && g_ddraw.wndproc && index == GWL_WNDPROC)
    {
        LONG old = (LONG)g_ddraw.wndproc;
        g_ddraw.wndproc = (WNDPROC)value;
        return old;
    }

    /* the game window's frame is ours (windowed or borderless): the game's own style changes would take its title bar */
    if (hwnd == g_ddraw.hwnd && core_active() && (index == GWL_STYLE || index == GWL_EXSTYLE))
        return GetWindowLongA(hwnd, index);

    return SetWindowLongA(hwnd, index, value);
}

static LONG WINAPI fake_GetWindowLongA(HWND hwnd, int index)
{
    if (hwnd == g_ddraw.hwnd && g_ddraw.wndproc && index == GWL_WNDPROC)
        return (LONG)g_ddraw.wndproc;

    return GetWindowLongA(hwnd, index);
}

static void core_hook_modules();

static HMODULE WINAPI fake_LoadLibraryA(LPCSTR name)
{
    HMODULE mod = LoadLibraryA(name);
    core_hook_modules();
    return mod;
}

static HMODULE WINAPI fake_LoadLibraryW(LPCWSTR name)
{
    HMODULE mod = LoadLibraryW(name);
    core_hook_modules();
    return mod;
}

static HMODULE WINAPI fake_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags)
{
    HMODULE mod = LoadLibraryExA(name, file, flags);
    core_hook_modules();
    return mod;
}

static HMODULE WINAPI fake_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
    HMODULE mod = LoadLibraryExW(name, file, flags);
    core_hook_modules();
    return mod;
}

typedef struct
{
    const char* dll;
    const char* name;
    void* hook;
    void* real;
} HOOK;

static HOOK g_hooks[] =
{
    { "user32.dll", "GetCursorPos", (void*)fake_GetCursorPos },
    { "user32.dll", "SetCursorPos", (void*)fake_SetCursorPos },
    { "user32.dll", "ScreenToClient", (void*)fake_ScreenToClient },
    { "user32.dll", "ClientToScreen", (void*)fake_ClientToScreen },
    { "user32.dll", "MapWindowPoints", (void*)fake_MapWindowPoints },
    { "user32.dll", "GetClientRect", (void*)fake_GetClientRect },
    { "user32.dll", "GetWindowRect", (void*)fake_GetWindowRect },
    { "user32.dll", "GetSystemMetrics", (void*)fake_GetSystemMetrics },
    { "user32.dll", "SetWindowPos", (void*)fake_SetWindowPos },
    { "user32.dll", "MoveWindow", (void*)fake_MoveWindow },
    { "user32.dll", "ClipCursor", (void*)fake_ClipCursor },
    { "user32.dll", "WindowFromPoint", (void*)fake_WindowFromPoint },
    { "user32.dll", "GetAsyncKeyState", (void*)fake_GetAsyncKeyState },
    { "user32.dll", "GetKeyState", (void*)fake_GetKeyState },
    { "user32.dll", "PeekMessageA", (void*)fake_PeekMessageA },
    { "user32.dll", "GetMessageA", (void*)fake_GetMessageA },
    { "user32.dll", "ChangeDisplaySettingsA", (void*)fake_ChangeDisplaySettingsA },
    { "user32.dll", "ChangeDisplaySettingsExA", (void*)fake_ChangeDisplaySettingsExA },
    { "user32.dll", "SetWindowLongA", (void*)fake_SetWindowLongA },
    { "user32.dll", "GetWindowLongA", (void*)fake_GetWindowLongA },
    { "kernel32.dll", "LoadLibraryA", (void*)fake_LoadLibraryA },
    { "kernel32.dll", "LoadLibraryW", (void*)fake_LoadLibraryW },
    { "kernel32.dll", "LoadLibraryExA", (void*)fake_LoadLibraryExA },
    { "kernel32.dll", "LoadLibraryExW", (void*)fake_LoadLibraryExW },
};

/* the game's own modules; libvlc and the system must see the real window */
static const char* g_hook_modules[] =
{
    NULL /* the executable */, "Gfx3D.dll", "mfc140.dll", "Mfx.dll", "OmUtil.dll", "UIWndEx.dll",
    "EasyRPG.dll", "BNNet.dll"
};

/* poqhd_locale.c replacements, resolved only when they are used */
#define MAX_LOCALE_HOOKS 32
static void* g_locale_real[MAX_LOCALE_HOOKS];

static void core_hook_slot(void** slot, void* hook)
{
    DWORD old_protect;

    if (VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect))
    {
        *slot = hook;
        VirtualProtect(slot, 4, old_protect, &old_protect);
    }
}

static void core_hook_module(HMODULE mod)
{
    BYTE* base = (BYTE*)mod;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

    if (!dir->VirtualAddress)
        return;

    for (IMAGE_IMPORT_DESCRIPTOR* d = (void*)(base + dir->VirtualAddress); d->Name; d++)
    {
        for (void** slot = (void**)(base + d->FirstThunk); *slot; slot++)
        {
            for (int i = 0; i < (int)(sizeof(g_hooks) / sizeof(g_hooks[0])); i++)
            {
                if (g_hooks[i].real && *slot == g_hooks[i].real)
                {
                    core_hook_slot(slot, g_hooks[i].hook);
                    break;
                }
            }

            for (int i = 0; i < MAX_LOCALE_HOOKS && g_locale_hooks[i].name; i++)
            {
                if (g_locale_real[i] && *slot == g_locale_real[i])
                {
                    core_hook_slot(slot, g_locale_hooks[i].hook);
                    break;
                }
            }
        }
    }
}

void core_hook_all()
{
    core_hook_modules();
}

static void core_hook_modules()
{
    for (int i = 0; i < (int)(sizeof(g_hook_modules) / sizeof(g_hook_modules[0])); i++)
    {
        HMODULE mod = GetModuleHandleA(g_hook_modules[i]);

        if (mod)
            core_hook_module(mod);
    }
}

/* -------------------------------------------------------------------------
 * window
 */

static void core_stop_renderer()
{
    if (!g_ddraw.render.thread)
        return;

    EnterCriticalSection(&g_ddraw.cs);
    g_ddraw.render.run = FALSE;
    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
    LeaveCriticalSection(&g_ddraw.cs);

    WaitForSingleObject(g_ddraw.render.thread, INFINITE);
    CloseHandle(g_ddraw.render.thread);
    g_ddraw.render.thread = NULL;
}

/*
 * Window modes. Borderless: the window covers its monitor. Windowed: a normal
 * resizable window; it keeps its size through the game's mode changes (the
 * 800x600 menus are letterboxed in it) and its place is kept in ddraw.ini.
 */
static BOOL g_placed;           /* the window has the frame and place of the current mode */
static BOOL g_in_layout;        /* our own SetWindowPos, its WM_SIZE is not a user resize */
static BOOL g_sizing;           /* the user is dragging the window frame */

#define WINDOW_STYLE (WS_OVERLAPPEDWINDOW | WS_VISIBLE)
#define WINDOW_MIN_W 640
#define WINDOW_MIN_H 360

/* window size for a client size, at the window's DPI */
static void core_frame_rect(RECT* rc, LONG style, LONG exstyle)
{
    static BOOL(WINAPI * adjust_dpi)(RECT*, DWORD, BOOL, DWORD, UINT);
    static UINT(WINAPI * dpi_for_window)(HWND);
    static BOOL resolved;

    if (!resolved)
    {
        HMODULE user32 = GetModuleHandleA("user32.dll");
        adjust_dpi = (void*)GetProcAddress(user32, "AdjustWindowRectExForDpi");
        dpi_for_window = (void*)GetProcAddress(user32, "GetDpiForWindow");
        resolved = TRUE;
    }

    if (adjust_dpi && dpi_for_window)
        adjust_dpi(rc, style, FALSE, exstyle, dpi_for_window(g_ddraw.hwnd));
    else
        AdjustWindowRectEx(rc, style, FALSE, exstyle);
}

static void core_save_window()
{
    if (!g_config.windowed || !g_placed || IsIconic(g_ddraw.hwnd))
        return;

    g_config.window_max = IsZoomed(g_ddraw.hwnd);
    core_ini_int("window_maximized", g_config.window_max);

    if (g_config.window_max)
        return;

    RECT wr, cr;

    if (GetWindowRect(g_ddraw.hwnd, &wr) && GetClientRect(g_ddraw.hwnd, &cr) && cr.right > 0 && cr.bottom > 0)
    {
        SetRect(&g_config.window, wr.left, wr.top, cr.right, cr.bottom);
        core_ini_int("window_x", wr.left);
        core_ini_int("window_y", wr.top);
        core_ini_int("window_width", cr.right);
        core_ini_int("window_height", cr.bottom);
    }
}

static void core_place_borderless()
{
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoA(MonitorFromWindow(g_ddraw.hwnd, MONITOR_DEFAULTTONEAREST), &mi);

    LONG style = GetWindowLongA(g_ddraw.hwnd, GWL_STYLE);
    LONG exstyle = GetWindowLongA(g_ddraw.hwnd, GWL_EXSTYLE);

    SetWindowLongA(g_ddraw.hwnd, GWL_STYLE,
        (style & ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MAXIMIZEBOX | WS_BORDER | WS_DLGFRAME | WS_MAXIMIZE)) |
        WS_POPUP | WS_MINIMIZEBOX | WS_VISIBLE);

    SetWindowLongA(g_ddraw.hwnd, GWL_EXSTYLE,
        exstyle & ~(WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE | WS_EX_TOPMOST));

    if (IsIconic(g_ddraw.hwnd) || IsZoomed(g_ddraw.hwnd))
        ShowWindow(g_ddraw.hwnd, SW_RESTORE);

    SetWindowPos(g_ddraw.hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
        mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
}

/* the game picture's shape: the window's client area keeps it */
static float core_aspect()
{
    return g_poqhd.width > 0 && g_poqhd.height > 0 ? (float)g_poqhd.width / g_poqhd.height : 16.0f / 9.0f;
}

static void core_place_windowed()
{
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoA(MonitorFromWindow(g_ddraw.hwnd, MONITOR_DEFAULTTONEAREST), &mi);

    LONG style = GetWindowLongA(g_ddraw.hwnd, GWL_STYLE);
    LONG exstyle = GetWindowLongA(g_ddraw.hwnd, GWL_EXSTYLE);

    style = (style & ~(WS_POPUP | WS_MAXIMIZE | WS_MINIMIZE)) | WINDOW_STYLE;
    exstyle &= ~WS_EX_TOPMOST;
    SetWindowLongA(g_ddraw.hwnd, GWL_STYLE, style);
    SetWindowLongA(g_ddraw.hwnd, GWL_EXSTYLE, exstyle);

    if (IsIconic(g_ddraw.hwnd) || IsZoomed(g_ddraw.hwnd))
        ShowWindow(g_ddraw.hwnd, SW_RESTORE);

    int work_w = mi.rcWork.right - mi.rcWork.left, work_h = mi.rcWork.bottom - mi.rcWork.top;
    int cw = g_config.window.right, ch = g_config.window.bottom;
    float aspect = core_aspect();

    /* first time: three quarters of the work area */
    if (cw < WINDOW_MIN_W || ch < WINDOW_MIN_H)
    {
        ch = work_h * 3 / 4;
        cw = (int)roundf(ch * aspect);

        if (cw > work_w * 3 / 4)
            cw = work_w * 3 / 4;
    }

    /* always the picture's shape (the saved width kept) */
    ch = (int)roundf(cw / aspect);

    RECT rc = { 0, 0, cw, ch };
    core_frame_rect(&rc, style, exstyle);

    int w = rc.right - rc.left, h = rc.bottom - rc.top;

    /* never larger than the work area (a size saved on a bigger screen) */
    if (w > work_w || h > work_h)
    {
        float k = min((float)work_w / w, (float)work_h / h);
        int fw = w - cw, fh = h - ch;

        cw = (int)(cw * k) - fw;
        ch = (int)roundf(cw / aspect);

        if (ch + fh > work_h)
        {
            ch = work_h - fh;
            cw = (int)(ch * aspect);
        }

        w = cw + fw;
        h = ch + fh;
    }
    int x = g_config.window.left, y = g_config.window.top;
    RECT place = { x, y, x + w, y + h };

    /* centred when there is no saved place or it is not on any monitor anymore */
    if (x == CW_USEDEFAULT || y == CW_USEDEFAULT || !MonitorFromRect(&place, MONITOR_DEFAULTTONULL))
    {
        x = mi.rcWork.left + (work_w - w) / 2;
        y = mi.rcWork.top + max(0, (work_h - h) / 2);
    }
    else
    {
        /* all of it on the work area: the title bar reachable */
        x = max((int)mi.rcWork.left, min(x, (int)mi.rcWork.right - w));
        y = max((int)mi.rcWork.top, min(y, (int)mi.rcWork.bottom - h));
    }

    SetWindowPos(g_ddraw.hwnd, HWND_NOTOPMOST, x, y, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);

    /*
     * The frame as measured can differ from the one computed (the DPI of the
     * monitor the window ends up on): the client area is made the size it
     * was, else the window would grow by that much at every start.
     */
    RECT cr;

    if (GetClientRect(g_ddraw.hwnd, &cr) && (cr.right != cw || cr.bottom != ch))
        SetWindowPos(g_ddraw.hwnd, NULL, 0, 0, w + cw - cr.right, h + ch - cr.bottom, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    if (g_config.window_max)
        ShowWindow(g_ddraw.hwnd, SW_MAXIMIZE);
}

/* places the window for the current mode (once per mode) and fits the game picture into its client area */
static void core_layout()
{
    if (!g_ddraw.hwnd || !g_ddraw.width || !g_ddraw.exclusive)
        return;

    core_stop_renderer();

    if (!g_placed)
    {
        g_in_layout = TRUE;

        if (g_config.windowed)
            core_place_windowed();
        else
            core_place_borderless();

        g_in_layout = FALSE;
        g_placed = TRUE;
    }

    RECT cr;
    GetClientRect(g_ddraw.hwnd, &cr);

    int w = max(cr.right, 1);
    int h = max(cr.bottom, 1);

    EnterCriticalSection(&g_ddraw.cs);

    g_ddraw.render.width = w;
    g_ddraw.render.height = h;

    /* keep the aspect ratio, centred */
    VIEWPORT* vp = &g_ddraw.render.viewport;

    if ((float)w / h > (float)g_ddraw.width / g_ddraw.height)
    {
        vp->height = h;
        vp->width = (int)roundf((float)h * g_ddraw.width / g_ddraw.height);
    }
    else
    {
        vp->width = w;
        vp->height = (int)roundf((float)w * g_ddraw.height / g_ddraw.width);
    }

    vp->x = (w - vp->width) / 2;
    vp->y = (h - vp->height) / 2;

    LeaveCriticalSection(&g_ddraw.cs);

    if (!d3d11_create())
    {
        poqhd_log("core: Direct3D 11 is not available\n");
        MessageBoxA(g_ddraw.hwnd, "Direct3D 11 could not be initialised.", "PoqHD", MB_ICONERROR);
        return;
    }

    g_ddraw.renderer = d3d11_render_main;
    g_ddraw.render.run = TRUE;
    g_ddraw.render.thread = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)d3d11_render_main, NULL, 0, NULL);
    SetThreadPriority(g_ddraw.render.thread, THREAD_PRIORITY_ABOVE_NORMAL);

    poqhd_log("core: %dx%d %dbpp shown at %d,%d %dx%d in a %dx%d %s\n", g_ddraw.width, g_ddraw.height, g_ddraw.bpp,
        vp->x, vp->y, vp->width, vp->height, w, h, g_config.windowed ? "window" : "borderless full screen window");
}

/* the client area changed size (user resize, maximize, DPI change) */
static void core_refit()
{
    RECT cr;

    if (!g_placed || IsIconic(g_ddraw.hwnd) || !GetClientRect(g_ddraw.hwnd, &cr) || cr.right <= 0 || cr.bottom <= 0)
        return;

    if (cr.right != g_ddraw.render.width || cr.bottom != g_ddraw.render.height)
        core_layout();
}

void core_set_windowed(BOOL windowed)
{
    windowed = windowed != FALSE;

    if (windowed == g_config.windowed)
        return;

    core_save_window();
    g_config.windowed = windowed;
    core_ini_int("window_mode", windowed);
    g_placed = FALSE;
    core_layout();
    poqhd_menu_refresh();
}
static LRESULT CALLBACK core_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    /* the PoqHD settings overlay takes keyboard and mouse buttons while it is open */
    if (poqhd_menu_is_open() &&
        (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR || (msg >= WM_LBUTTONDOWN && msg <= WM_MOUSELAST)))
    {
        if (msg == WM_KEYDOWN)
            poqhd_menu_key(wp);

        /* screenshots work with the overlay open (it is in the picture) */
        if (msg == WM_KEYUP && wp == (WPARAM)g_config.screenshot_key && g_ddraw.render.thread)
            d3d11_screenshot();

        return 0;
    }


    switch (msg)
    {
    case WM_KEYDOWN:
        if (poqhd_video_key(wp) || poqhd_menu_key(wp))
            return 0;

        break;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        /* Print Screen only sends key up */
        if (wp == (WPARAM)g_config.screenshot_key && g_ddraw.render.thread)
            d3d11_screenshot();

        /* the game would switch to its own window mode on Alt+Enter */
        if (msg == WM_SYSKEYUP && wp == VK_RETURN && core_active())
            return 0;

        break;

    case WM_SETCURSOR:
        /* the game draws its own cursor */
        if (LOWORD(lp) == HTCLIENT && core_active())
        {
            SetCursor(NULL);
            return TRUE;
        }

        break;

    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        if (core_active())
        {
            POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(hwnd, &pt);

            int x = pt.x, y = pt.y;
            core_real_to_game(&x, &y);
            lp = MAKELPARAM(x, y);
        }

        break;

    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
        if (core_active())
        {
            int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            core_real_to_game(&x, &y);
            lp = MAKELPARAM(x, y);
        }

        break;

    case WM_SYSKEYDOWN:
        /* Alt+Enter: borderless full screen <-> window */
        if (wp == VK_RETURN && (lp & (1 << 29)) && !(lp & (1 << 30)) && core_active())
        {
            core_set_windowed(!g_config.windowed);
            return 0;
        }

        break;

    case WM_SYSCHAR:
        /* no beep for Alt+Enter */
        if (wp == '\r')
            return 0;

        break;

    case WM_ENTERSIZEMOVE:
        g_sizing = TRUE;
        break;

    case WM_EXITSIZEMOVE:
        g_sizing = FALSE;

        if (core_active() && g_config.windowed)
        {
            core_refit();
            core_save_window();
        }

        break;

    case WM_WINDOWPOSCHANGED:
        /*
         * The game believes it owns a full screen display mode and resets DirectDraw
         * when it sees its window change size; the window's geometry is ours to handle.
         * DefWindowProc turns this into WM_SIZE / WM_MOVE.
         */
        if (core_active())
            return DefWindowProcA(hwnd, msg, wp, lp);

        break;

    case WM_MOVE:
        if (core_active())
            return 0;

        break;

    case WM_SIZE:
        if (!core_active())
            break;

        /* while the frame is dragged the swap chain is stretched, the picture is rebuilt when it is let go */
        if (g_config.windowed && !g_in_layout && !g_sizing && wp != SIZE_MINIMIZED)
        {
            core_refit();
            core_save_window();
        }

        return 0;

    case WM_SIZING:
        /* the frame dragged: the client area keeps the picture's shape */
        if (core_active() && g_config.windowed)
        {
            RECT* r = (RECT*)lp;
            RECT fr = { 0, 0, 100, 100 };
            core_frame_rect(&fr, GetWindowLongA(hwnd, GWL_STYLE), GetWindowLongA(hwnd, GWL_EXSTYLE));

            int fw = fr.right - fr.left - 100, fh = fr.bottom - fr.top - 100;
            int cw = r->right - r->left - fw, ch = r->bottom - r->top - fh;
            float aspect = core_aspect();

            /* the side dragged decides; a corner: the width */
            if (wp == WMSZ_TOP || wp == WMSZ_BOTTOM)
                cw = (int)roundf(ch * aspect);
            else
                ch = (int)roundf(cw / aspect);

            if (wp == WMSZ_TOP || wp == WMSZ_TOPLEFT || wp == WMSZ_TOPRIGHT)
                r->top = r->bottom - ch - fh;
            else
                r->bottom = r->top + ch + fh;

            if (wp == WMSZ_LEFT || wp == WMSZ_TOPLEFT || wp == WMSZ_BOTTOMLEFT)
                r->left = r->right - cw - fw;
            else
                r->right = r->left + cw + fw;

            return TRUE;
        }

        break;

    case WM_GETMINMAXINFO:
        if (core_active() && g_config.windowed)
        {
            RECT rc = { 0, 0, WINDOW_MIN_W, WINDOW_MIN_H };
            core_frame_rect(&rc, GetWindowLongA(hwnd, GWL_STYLE), GetWindowLongA(hwnd, GWL_EXSTYLE));
            ((MINMAXINFO*)lp)->ptMinTrackSize.x = rc.right - rc.left;
            ((MINMAXINFO*)lp)->ptMinTrackSize.y = rc.bottom - rc.top;
            return 0;
        }

        break;

    case 0x02E0: /* WM_DPICHANGED: moved to a monitor with another scale */
        if (core_active() && g_config.windowed)
        {
            RECT* r = (RECT*)lp;
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }

        break;

    case WM_DISPLAYCHANGE:
        /* the monitor's resolution changed: a borderless window covers it again */
        if (!g_config.windowed)
            g_placed = FALSE;

        core_layout();
        break;

#ifdef POQHD_DEV
    case WM_CLOSE:
        poqhd_log("exit: the window is asked to close\n");
        break;
#endif

    case WM_DESTROY:
        /* dev: each step of the way out in the log, a process that does not end shows where it stopped */
#ifdef POQHD_DEV
        poqhd_log("exit: window destroyed\n");
        poqhd_exit_watch();
#endif
        core_save_window();
        core_stop_renderer();
#ifdef POQHD_DEV
        poqhd_log("exit: render thread stopped\n");
#endif
        d3d11_release();
#ifdef POQHD_DEV
        poqhd_log("exit: renderer released\n");
#endif
        break;
    }

    return CallWindowProcA(g_ddraw.wndproc, hwnd, msg, wp, lp);
}

void core_set_window(HWND hwnd, BOOL exclusive)
{
    if (!hwnd)
        return;

    if (hwnd != g_ddraw.hwnd)
    {
        core_stop_renderer();

        if (g_ddraw.hwnd && g_ddraw.wndproc && IsWindow(g_ddraw.hwnd))
            SetWindowLongA(g_ddraw.hwnd, GWL_WNDPROC, (LONG)g_ddraw.wndproc);

        g_ddraw.hwnd = hwnd;
        g_placed = FALSE;
        g_ddraw.wndproc = (WNDPROC)SetWindowLongA(hwnd, GWL_WNDPROC, (LONG)core_wndproc);
    }

    /* the game leaves exclusive mode to recover lost surfaces and may move its window meanwhile: place it again */
    if (!exclusive)
        g_placed = FALSE;

    g_ddraw.exclusive = exclusive;
}

void core_set_mode(int width, int height, int bpp)
{
    EnterCriticalSection(&g_ddraw.cs);
    g_ddraw.width = width;
    g_ddraw.height = height;
    g_ddraw.bpp = bpp;
    LeaveCriticalSection(&g_ddraw.cs);

    core_layout();
}

void core_signal_frame()
{
    poqhd_weather_frame();
    InterlockedExchange(&g_ddraw.render.surface_updated, TRUE);
    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
}

void core_init()
{
    static BOOL done;

    if (done)
        return;

    done = TRUE;

    core_load_config();
    InitializeCriticalSection(&g_ddraw.cs);
    g_ddraw.render.sem = CreateSemaphoreA(NULL, 0, 1, NULL);

    for (int i = 0; i < (int)(sizeof(g_hooks) / sizeof(g_hooks[0])); i++)
        g_hooks[i].real = (void*)GetProcAddress(GetModuleHandleA(g_hooks[i].dll), g_hooks[i].name);

    /* GBK text on systems whose ANSI code page is not Chinese */
    if (_strcmpi(g_config.process_file_name, "poq") == 0 && poqhd_locale_active())
    {
        for (int i = 0; i < MAX_LOCALE_HOOKS && g_locale_hooks[i].name; i++)
        {
            HMODULE dll = GetModuleHandleA(g_locale_hooks[i].dll);
            g_locale_real[i] = dll ? (void*)GetProcAddress(dll, g_locale_hooks[i].name) : NULL;
        }
    }

    core_hook_modules();
    poqhd_video_early();
}

/* -------------------------------------------------------------------------
 * blitting helpers for the renderer
 */

void blt_clean(BYTE* dst, int dst_x, int dst_y, int width, int height, int dst_pitch,
    const BYTE* src, int src_x, int src_y, int src_pitch, int bpp)
{
    int bytes = bpp / 8;

    for (int y = 0; y < height; y++)
    {
        memcpy(dst + (dst_y + y) * dst_pitch + dst_x * bytes,
            src + (src_y + y) * src_pitch + src_x * bytes, (size_t)width * bytes);
    }
}

void blt_rgb565_to_rgba8888(DWORD* dst, int dst_x, int dst_y, int width, int height, int dst_pitch,
    const WORD* src, int src_x, int src_y, int src_pitch)
{
    for (int y = 0; y < height; y++)
    {
        const WORD* s = (const WORD*)((const BYTE*)src + (src_y + y) * src_pitch) + src_x;
        DWORD* d = (DWORD*)((BYTE*)dst + (dst_y + y) * dst_pitch) + dst_x;

        for (int x = 0; x < width; x++)
        {
            DWORD r = (s[x] >> 11) & 0x1F, g = (s[x] >> 5) & 0x3F, b = s[x] & 0x1F;
            d[x] = 0xFF000000 | (((b << 3) | (b >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((r << 3) | (r >> 2));
        }
    }
}

/* -------------------------------------------------------------------------
 * module entry
 */

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(inst);

        /* physical pixels everywhere; the game window is laid out by us */
        BOOL(WINAPI * set_context)(HANDLE) =
            (void*)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext");

        if (set_context)
            set_context((HANDLE)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);

        /* the game paces itself with Sleep, which needs a 1 ms timer */
        timeBeginPeriod(1);
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);

        core_init();
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
#ifdef POQHD_DEV
        poqhd_log("exit: ddraw detached (%s)\n", reserved ? "process exit" : "unloaded");
#endif
        timeEndPeriod(1);
        SetThreadExecutionState(ES_CONTINUOUS);
    }

    return TRUE;
}
