#include "window/window.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "draw/draw.hpp"
#include "game/pacing.hpp"
#include "game/resolution.hpp"
#include "game/typing.hpp"
#include "video/video.hpp"

#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

namespace window
{

namespace
{

constexpr LONG windowed_style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
constexpr Size least_client = { 640, 360 };

HWND g_hwnd;
WNDPROC g_procedure;            /* the game's */
bool g_exclusive;
Size g_mode;
int g_depth;
Size g_client;                  /* as the renderer was given it */
Place g_picture;                /* the game's picture in it */

bool g_placed;                  /* the window has the frame and place of the current window mode */
bool g_placing;                 /* by us: its WM_SIZE is not the user's */
bool g_sizing;                  /* the user drags its frame */

std::wstring g_display;         /* the display whose refresh rate is ours for now (its device); empty: none */
bool g_switching;               /* by us, while the window is being placed: its WM_DISPLAYCHANGE is not to place it */

int width(const RECT& r) { return r.right - r.left; }
int height(const RECT& r) { return r.bottom - r.top; }

Size client_size()
{
    RECT r = {};

    GetClientRect(g_hwnd, &r);
    return { r.right, r.bottom };
}

/* the size of a window with a client area of this size, at the window's DPI */
Size framed(Size client)
{
    RECT r = { 0, 0, client.w, client.h };

    AdjustWindowRectExForDpi(&r, GetWindowLongA(g_hwnd, GWL_STYLE), FALSE, GetWindowLongA(g_hwnd, GWL_EXSTYLE), GetDpiForWindow(g_hwnd));
    return { width(r), height(r) };
}

MONITORINFO monitor()
{
    MONITORINFO info = { .cbSize = sizeof(info) };

    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &info);
    return info;
}

/* the in-game picture's shape, which the window's client area keeps */
float shape()
{
    const Size size = resolution::in_game().size;

    return static_cast<float>(size.w) / size.h;
}

/* a borderless window is all of its monitor */
bool covers_monitor()
{
    RECT r = {};
    const MONITORINFO on = monitor();

    return GetWindowRect(g_hwnd, &r) && EqualRect(&r, &on.rcMonitor);
}

/*
 * The window is where it is seen: not minimized, nor, for a moment as Windows
 * restores it, as small as it can be off every monitor.
 */
bool on_monitor()
{
    return !IsIconic(g_hwnd) && MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONULL);
}

/* the window's place kept in ddraw.ini */
void save_place()
{
    if (!g_config.windowed || !g_placed || !on_monitor())
        return;

    g_config.window_maximized = IsZoomed(g_hwnd);
    ini_write(L"window_maximized", g_config.window_maximized);

    RECT r;
    const Size client = client_size();

    if (g_config.window_maximized || !GetWindowRect(g_hwnd, &r) || client.w <= 0 || client.h <= 0)
        return;

    g_config.window = { r.left, r.top, client.w, client.h };
    ini_write(L"window_x", r.left);
    ini_write(L"window_y", r.top);
    ini_write(L"window_width", client.w);
    ini_write(L"window_height", client.h);
}

/* the window's styles changed; not maximized any more first, else Windows would still take it for that */
void set_style(LONG remove, LONG add, LONG remove_extended)
{
    if (IsZoomed(g_hwnd))
        ShowWindow(g_hwnd, SW_RESTORE);

    SetWindowLongA(g_hwnd, GWL_STYLE, (GetWindowLongA(g_hwnd, GWL_STYLE) & ~remove) | add);
    SetWindowLongA(g_hwnd, GWL_EXSTYLE, GetWindowLongA(g_hwnd, GWL_EXSTYLE) & ~remove_extended);
}

void place_borderless()
{
    const RECT r = monitor().rcMonitor;

    set_style(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MAXIMIZEBOX, WS_POPUP | WS_MINIMIZEBOX | WS_VISIBLE,
        WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE | WS_EX_TOPMOST);
    SetWindowPos(g_hwnd, HWND_TOP, r.left, r.top, width(r), height(r), SWP_FRAMECHANGED | SWP_SHOWWINDOW);
}

/* the client area: the width last used (first: three quarters of the work area) in the picture's shape, its frame within the work area */
Size windowed_client(Size work)
{
    const float k = shape();
    int w = g_config.window.right;

    if (w < least_client.w || g_config.window.bottom < least_client.h)
        w = std::min<int>(std::lround(work.h * 0.75f * k), work.w * 3 / 4);

    const Size client = { w, static_cast<int>(std::lround(w / k)) };
    const Size outer = framed(client);
    const Size most = { work.w - (outer.w - client.w), work.h - (outer.h - client.h) };

    if (client.w <= most.w && client.h <= most.h)
        return client;

    w = std::min(most.w, static_cast<int>(most.h * k));
    return { w, static_cast<int>(std::lround(w / k)) };
}

void place_windowed()
{
    const RECT work = monitor().rcWork;

    set_style(WS_POPUP, windowed_style, WS_EX_TOPMOST);

    const Size client = windowed_client({ width(work), height(work) });
    const Size outer = framed(client);
    int x = g_config.window.left, y = g_config.window.top;
    const RECT there = { x, y, x + outer.w, y + outer.h };

    if (x == CW_USEDEFAULT || y == CW_USEDEFAULT || !MonitorFromRect(&there, MONITOR_DEFAULTTONULL))
    {
        /* no place kept, or on no monitor any more: in the middle */
        x = work.left + (width(work) - outer.w) / 2;
        y = work.top + (height(work) - outer.h) / 2;
    }

    /* all of it on the work area, the title bar within reach */
    x = std::max<int>(work.left, std::min<int>(x, work.right - outer.w));
    y = std::max<int>(work.top, std::min<int>(y, work.bottom - outer.h));
    SetWindowPos(g_hwnd, HWND_NOTOPMOST, x, y, outer.w, outer.h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);

    /*
     * The frame can come out other than computed (the DPI of the monitor the
     * window ends up on): the client area is made the size it is to have, else
     * the window would grow by that much at every start.
     */
    if (const Size now = client_size(); now != client)
        SetWindowPos(g_hwnd, nullptr, 0, 0, outer.w + client.w - now.w, outer.h + client.h - now.h,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    if (g_config.window_maximized)
        ShowWindow(g_hwnd, SW_MAXIMIZE);
}

/* a display's mode set (null: its own again); the window stays as it is */
bool set_display(const std::wstring& device, DEVMODEW* mode)
{
    g_switching = true;

    /* (for now, not for good: Windows also sets it back when the process ends, however it ends) */
    const LONG result = ChangeDisplaySettingsExW(device.c_str(), mode, nullptr, mode ? CDS_FULLSCREEN : 0, nullptr);

    g_switching = false;
    return result == DISP_CHANGE_SUCCESSFUL;
}

/* the game's picture as large as it fits, in the middle */
Place fitted(Size picture, Size client)
{
    const float k = std::min(static_cast<float>(client.w) / picture.w, static_cast<float>(client.h) / picture.h);
    const Size shown = { static_cast<int>(std::lround(picture.w * k)), static_cast<int>(std::lround(picture.h * k)) };

    return { (client.w - shown.w) / 2, (client.h - shown.h) / 2, shown.w, shown.h };
}

/* the window placed (once for a window mode), the renderer started on it; minimized: when it is shown again (refit) */
void layout()
{
    if (!active())
        return;

    draw::gpu::stop();

    if (IsIconic(g_hwnd))
    {
        g_client = {};
        return;
    }

    fit_display();

    if (!g_placed)
    {
        g_placing = true;

        if (g_config.windowed)
            place_windowed();
        else
            place_borderless();

        g_placing = false;
        g_placed = true;
    }

    g_client = client_size();
    g_client = { std::max(g_client.w, 1), std::max(g_client.h, 1) };
    g_picture = fitted(g_mode, g_client);

    if (!draw::gpu::start({ g_hwnd, g_mode, g_client, g_picture }))
    {
        log_line("window: Direct3D 11 is not available");
        MessageBoxW(g_hwnd, L"无法初始化 Direct3D 11，请更新显卡驱动。", L"PoqHD", MB_ICONERROR);
        return;
    }

    log_line("window: {}x{} {} bit shown at {},{} {}x{} in a {}x{} {}", g_mode.w, g_mode.h, g_depth, g_picture.x, g_picture.y,
        g_picture.w, g_picture.h, g_client.w, g_client.h, g_config.windowed ? "window" : "borderless full screen window");
}

/* the client area has another size (dragged, maximized, another DPI, shown again) */
void refit()
{
    const Size client = client_size();

    if (on_monitor() && client.w > 0 && client.h > 0 && (!g_placed || client != g_client))
        layout();
}

/* the frame dragged at an edge: the client area keeps the picture's shape, by the side dragged; at a corner, by the width */
void keep_shape(WPARAM edge, RECT& r)
{
    const Size frame = framed({ 0, 0 });
    Size client = { width(r) - frame.w, height(r) - frame.h };

    if (edge == WMSZ_TOP || edge == WMSZ_BOTTOM)
        client.w = std::lround(client.h * shape());
    else
        client.h = std::lround(client.w / shape());

    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT)
        r.top = r.bottom - client.h - frame.h;
    else
        r.bottom = r.top + client.h + frame.h;

    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT)
        r.left = r.right - client.w - frame.w;
    else
        r.right = r.left + client.w + frame.w;
}

/* the window goes away (the development build: each step in the log, for a process that does not end) */
void destroyed()
{
    dev_log("exit: window destroyed");
    save_place();

    if (!g_display.empty())
        set_display(std::exchange(g_display, {}), nullptr);

    draw::gpu::stop();
    dev_log("exit: render thread stopped");
    draw::gpu::release();
    dev_log("exit: renderer released");
}

/* a message while the game has its screen; nothing: the game's own window procedure sees it */
std::optional<LRESULT> handle_message(HWND hwnd, UINT message, WPARAM wp, LPARAM& lp)
{
    switch (message)
    {
    case WM_SETCURSOR:
        /* the game draws its own */
        if (LOWORD(lp) != HTCLIENT)
            break;

        SetCursor(nullptr);
        return TRUE;

    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    {
        POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };

        ScreenToClient(hwnd, &p);
        p = mouse_in_game(p);
        lp = MAKELPARAM(p.x, p.y);
        break;
    }

    case WM_SYSKEYDOWN:
        if (wp != VK_RETURN || !(lp & 1 << 29) || lp & 1 << 30)
            break;

        set_windowed(!g_config.windowed);
        return 0;

    case WM_SYSKEYUP:
        /* on Alt+Enter the game would switch to a window mode of its own */
        if (wp == VK_RETURN)
            return 0;

        break;

    case WM_ENTERSIZEMOVE:
        g_sizing = true;
        break;

    case WM_EXITSIZEMOVE:
        g_sizing = false;

        if (g_config.windowed)
        {
            refit();
            save_place();
        }

        break;

    case WM_WINDOWPOSCHANGED:
        /*
         * The game resets DirectDraw when it sees its window change size in
         * the full screen mode it believes in. The default procedure makes
         * WM_SIZE and WM_MOVE of this, for us.
         */
        return DefWindowProcA(hwnd, message, wp, lp);

    case WM_MOVE:
        return 0;

    case WM_SIZE:
        /* (while the frame is dragged the picture is stretched, fitted when it is let go) */
        if (!g_placing && !g_sizing && wp != SIZE_MINIMIZED)
        {
            refit();
            save_place();
        }

        return 0;

    case WM_SIZING:
        if (!g_config.windowed)
            break;

        keep_shape(wp, *reinterpret_cast<RECT*>(lp));
        return TRUE;

    case WM_GETMINMAXINFO:
    {
        if (!g_config.windowed)
            break;

        const Size least = framed(least_client);

        reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = { least.w, least.h };
        return 0;
    }

    case WM_DPICHANGED:
    {
        if (!g_config.windowed)
            break;

        const RECT& r = *reinterpret_cast<RECT*>(lp);

        SetWindowPos(hwnd, nullptr, r.left, r.top, width(r), height(r), SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_DISPLAYCHANGE:
        pacing::display_changed();

        /* a borderless window covers the monitor's new size (a window keeps its own, or is given another: WM_SIZE) */
        if (!g_switching && !g_config.windowed && !covers_monitor())
        {
            g_placed = false;
            layout();
        }

        break;

    default:
        if (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST)
        {
            const POINT p = mouse_in_game({ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) });

            lp = MAKELPARAM(p.x, p.y);
        }
    }

    return std::nullopt;
}

LRESULT CALLBACK our_procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp)
{
    switch (message)
    {
    case WM_KEYDOWN:
        if (video::key(wp))
            return 0;

        break;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        /* (Print Screen comes only as let go) */
        if (wp == static_cast<WPARAM>(g_config.screenshot_key))
            draw::gpu::screenshot();

        break;

    case WM_IME_COMPOSITION:
        /* what an input method made, to the game as its own text; the rest of the message as it is */
        if (lp & GCS_RESULTSTR)
        {
            for (unsigned char c : typing::composed(hwnd))
                CallWindowProcA(g_procedure, hwnd, WM_CHAR, c, 1);

            lp &= ~GCS_RESULTSTR;
        }

        break;

    case WM_SYSCHAR:
        /* no beep on Alt+Enter */
        if (wp == '\r')
            return 0;

        break;

    case WM_CLOSE:
        dev_log("exit: the window is asked to close");
        break;

    case WM_DESTROY:
        destroyed();
        break;
    }

    if (active())
        if (const auto answer = handle_message(hwnd, message, wp, lp))
            return *answer;

    return CallWindowProcA(g_procedure, hwnd, message, wp, lp);
}

}

HWND handle()
{
    return g_hwnd;
}

Size mode()
{
    return g_mode;
}

int depth()
{
    return g_depth;
}

Size shown()
{
    return { g_picture.w, g_picture.h };
}

bool active()
{
    return g_hwnd && g_mode.w && g_exclusive;
}

WNDPROC procedure()
{
    return g_procedure;
}

WNDPROC set_procedure(WNDPROC procedure)
{
    return std::exchange(g_procedure, procedure);
}

void attach(HWND hwnd, bool exclusive)
{
    if (!hwnd)
        return;

    if (hwnd != g_hwnd)
    {
        draw::gpu::stop();

        if (g_hwnd && IsWindow(g_hwnd))
            SetWindowLongPtrA(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_procedure));

        g_hwnd = hwnd;
        g_placed = false;
        g_procedure = reinterpret_cast<WNDPROC>(SetWindowLongPtrA(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(our_procedure)));
    }

    /* the game leaves its exclusive mode to get lost surfaces back, and may move the window meanwhile */
    if (!exclusive)
        g_placed = false;

    g_exclusive = exclusive;
}

void set_mode(Size size, int depth)
{
    /* on entering play the game sets the mode again that it is in */
    if (size == g_mode && depth == g_depth && g_placed && draw::gpu::running())
        return;

    draw::gpu::stop();
    g_mode = size;
    g_depth = depth;
    layout();
}

void set_windowed(bool windowed)
{
    if (windowed == g_config.windowed)
        return;

    save_place();
    g_config.windowed = windowed;
    ini_write(L"window_mode", windowed);
    g_placed = false;
    layout();
}

/*
 * The game's clock can be locked to a display of 60, 120, 180 Hz and so on
 * (pacing.cpp), not to one of 144 or 165. While it is to be locked and the
 * window covers the display, a display at such a rate is set to the highest
 * its mode has that can be locked to (144 Hz: 120); nothing else of the mode
 * changes. It has its own rate again when the window no longer covers it,
 * the clock is no longer to be locked, or the game ends.
 */
void fit_display()
{
    MONITORINFOEXW shows = {};
    DEVMODEW now = { .dmSize = sizeof(now) }, mode = { .dmSize = sizeof(mode) }, best = {};

    shows.cbSize = sizeof(shows);

    const bool locks = g_hwnd && !g_config.windowed && g_config.pacing == Pacing::locked
        && GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &shows);

    if (!g_display.empty() && (!locks || g_display != shows.szDevice))
    {
        set_display(std::exchange(g_display, {}), nullptr);
        log_line("window: the display has its own refresh rate again");
    }

    /* (a rate of 0 or 1 is the display's default, not known) */
    if (!locks || !g_display.empty() || !EnumDisplaySettingsExW(shows.szDevice, ENUM_CURRENT_SETTINGS, &now, 0)
        || now.dmDisplayFrequency <= 1 || pacing::refreshes_a_tick(now.dmDisplayFrequency))
        return;

    for (DWORD i = 0; EnumDisplaySettingsExW(shows.szDevice, i, &mode, 0); i++)
    {
        const bool same = mode.dmPelsWidth == now.dmPelsWidth && mode.dmPelsHeight == now.dmPelsHeight && mode.dmBitsPerPel == now.dmBitsPerPel
            && mode.dmDisplayFlags == now.dmDisplayFlags && mode.dmDisplayOrientation == now.dmDisplayOrientation;

        if (same && mode.dmDisplayFrequency > best.dmDisplayFrequency && pacing::refreshes_a_tick(mode.dmDisplayFrequency))
            best = mode;
    }

    if (!best.dmDisplayFrequency || !set_display(shows.szDevice, &best))
    {
        log_line("window: the display's {} Hz cannot be locked to, and it has no rate that can", now.dmDisplayFrequency);
        return;
    }

    g_display = shows.szDevice;
    log_line("window: the display's {} Hz cannot be locked to: at {} Hz while the game covers it", now.dmDisplayFrequency, best.dmDisplayFrequency);
}

/*
 * The first pixel of one is the first of the other, the last the last: at
 * the edges of the game's screen the mouse scrolls the map.
 */
static int rescaled(int p, int from, int to)
{
    return from > 1 ? MulDiv(p, to - 1, from - 1) : 0;
}

POINT mouse_in_game(POINT p)
{
    if (!g_mode.w || !g_picture.w || !g_picture.h)
        return p;

    const POINT at = {
        std::clamp(rescaled(p.x - g_picture.x, g_picture.w, g_mode.w), 0, g_mode.w - 1),
        std::clamp(rescaled(p.y - g_picture.y, g_picture.h, g_mode.h), 0, g_mode.h - 1),
    };

    return draw::ui::mouse_in_window(at);
}

POINT screen_to_game(POINT p)
{
    ScreenToClient(g_hwnd, &p);

    if (!g_picture.w || !g_picture.h)
        return p;

    return { rescaled(p.x - g_picture.x, g_picture.w, g_mode.w), rescaled(p.y - g_picture.y, g_picture.h, g_mode.h) };
}

POINT game_to_screen(POINT p)
{
    POINT at = { g_picture.x + rescaled(p.x, g_mode.w, g_picture.w), g_picture.y + rescaled(p.y, g_mode.h, g_picture.h) };

    ClientToScreen(g_hwnd, &at);
    return at;
}

}
