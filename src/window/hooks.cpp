#include "window/hooks.hpp"

#include "base/config.hpp"
#include "base/patch.hpp"
#include "game/gbk.hpp"
#include "game/typing.hpp"
#include "window/window.hpp"

#include <span>
#include <unordered_map>

namespace hooks
{

namespace
{

using window::active;
using window::handle;

/* ---- the mouse ---- */

/*
 * The mouse at p on the screen, where the game is to see it. Only while its
 * window is in front: else (minimized, another window over it) it rests in
 * the middle, at an edge it would scroll the map all along.
 */
POINT mouse(POINT p)
{
    const Size mode = window::mode();

    if (GetForegroundWindow() != handle() || IsIconic(handle()) || !ScreenToClient(handle(), &p))
        return { mode.w / 2, mode.h / 2 };

    return window::mouse_in_game(p);
}

BOOL WINAPI get_cursor_pos(POINT* p)
{
    if (!GetCursorPos(p))
        return FALSE;

    if (active())
        *p = mouse(*p);

    return TRUE;
}

BOOL WINAPI set_cursor_pos(int x, int y)
{
    const POINT p = active() ? window::game_to_screen({ x, y }) : POINT{ x, y };

    return SetCursorPos(p.x, p.y);
}

/* full screen the window covers the monitor; in a window the mouse stays free */
BOOL WINAPI clip_cursor(const RECT* r)
{
    return active() || ClipCursor(r);
}

HWND WINAPI window_from_point(POINT p)
{
    return WindowFromPoint(active() ? window::game_to_screen(p) : p);
}

void translate(MSG* message)
{
    if (active())
        message->pt = mouse(message->pt);
}

BOOL WINAPI peek_message(MSG* message, HWND hwnd, UINT first, UINT last, UINT remove)
{
    typing::follow();

    const BOOL got = PeekMessageA(message, hwnd, first, last, remove);

    if (got)
        translate(message);

    return got;
}

BOOL WINAPI get_message(MSG* message, HWND hwnd, UINT first, UINT last)
{
    typing::follow();

    const BOOL got = GetMessageA(message, hwnd, first, last);

    if (got > 0)
        translate(message);

    return got;
}

/* ---- the keys ---- */

/* Alt+Enter is ours (window.cpp): the game would switch to a window mode of its own */
template <auto State> bool alt_enter(int key)
{
    return active() && (key == VK_RETURN || key == VK_MENU || key == VK_LMENU || key == VK_RMENU) && State(VK_MENU) & 0x8000 &&
        State(VK_RETURN) & 0x8000;
}

/*
 * Keys count only while the game is in front. Print Screen never: the game
 * polls it for a screenshot of its own (a 6 MB BMP, written by the game
 * thread); ours is a PNG.
 */
SHORT WINAPI get_async_key_state(int key)
{
    if ((active() && GetForegroundWindow() != handle()) || key == g_config.screenshot_key || alt_enter<GetAsyncKeyState>(key))
        return 0;

    return GetAsyncKeyState(key);
}

SHORT WINAPI get_key_state(int key)
{
    return alt_enter<GetKeyState>(key) ? 0 : GetKeyState(key);
}

/* ---- windows' places ---- */

/*
 * The game's screen is its display mode, so for its window screen and client
 * coordinates are the same. Other windows (an MFC prompt that centres itself)
 * keep their real size on the game's screen and are placed there by their
 * middle: from the real screen to the game's, a point in one moves as the
 * middle of its top level window does.
 */
POINT shift_of(HWND hwnd)
{
    RECT r;

    if (!GetWindowRect(GetAncestor(hwnd, GA_ROOT), &r))
        return {};

    const POINT middle = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    const POINT in_game = window::screen_to_game(middle);

    return { in_game.x - middle.x, in_game.y - middle.y };
}

BOOL WINAPI screen_to_client(HWND hwnd, POINT* p)
{
    if (active())
    {
        if (hwnd == handle())
            return TRUE;

        const POINT shift = shift_of(hwnd);

        *p = { p->x - shift.x, p->y - shift.y };
    }

    return ScreenToClient(hwnd, p);
}

BOOL WINAPI client_to_screen(HWND hwnd, POINT* p)
{
    if (active() && hwnd == handle())
        return TRUE;

    if (!ClientToScreen(hwnd, p))
        return FALSE;

    if (active())
    {
        const POINT shift = shift_of(hwnd);

        *p = { p->x + shift.x, p->y + shift.y };
    }

    return TRUE;
}

int WINAPI map_window_points(HWND from, HWND to, POINT* points, UINT n)
{
    const bool game_from = from == HWND_DESKTOP || from == handle();
    const bool game_to = to == HWND_DESKTOP || to == handle();

    if (!active() || (!game_from && !game_to))
        return MapWindowPoints(from, to, points, n);

    if (game_from && game_to)
        return 0;

    const std::span all(points, n);
    const POINT shift = shift_of(game_from ? to : from);

    if (game_from)
    {
        for (POINT& p : all)
            p = { p.x - shift.x, p.y - shift.y };

        return MapWindowPoints(HWND_DESKTOP, to, points, n);
    }

    const int moved = MapWindowPoints(from, HWND_DESKTOP, points, n);

    for (POINT& p : all)
        p = { p.x + shift.x, p.y + shift.y };

    return moved;
}

bool is_screen(HWND hwnd)
{
    return active() && (hwnd == handle() || hwnd == GetDesktopWindow());
}

BOOL screen_rect(RECT* r)
{
    return SetRect(r, 0, 0, window::mode().w, window::mode().h);
}

BOOL WINAPI get_client_rect(HWND hwnd, RECT* r)
{
    return is_screen(hwnd) ? screen_rect(r) : GetClientRect(hwnd, r);
}

BOOL WINAPI get_window_rect(HWND hwnd, RECT* r)
{
    if (is_screen(hwnd))
        return screen_rect(r);

    if (!GetWindowRect(hwnd, r))
        return FALSE;

    if (active())
    {
        const POINT shift = shift_of(hwnd);

        OffsetRect(r, shift.x, shift.y);
    }

    return TRUE;
}

/* the screen's size is also what Gfx3D's CDD makes its buffers by: a save's thumbnail is scaled down from one */
int WINAPI get_system_metrics(int index)
{
    const Size mode = window::mode();

    if (mode.w && index == SM_CXSCREEN)
        return mode.w;

    if (mode.w && index == SM_CYSCREEN)
        return mode.h;

    return GetSystemMetrics(index);
}

/* where the game places another window of its of w x h, on the real screen */
POINT placed(HWND hwnd, int x, int y, int w, int h)
{
    if (!active() || GetWindowLongA(hwnd, GWL_STYLE) & WS_CHILD)
        return { x, y };

    const POINT middle = window::game_to_screen({ x + w / 2, y + h / 2 });

    return { middle.x - w / 2, middle.y - h / 2 };
}

/* (its own window's place is ours) */
BOOL WINAPI set_window_pos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    constexpr UINT stays = SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER;

    if (active() && hwnd == handle() && (flags & stays) != stays)
        return TRUE;

    RECT r = { 0, 0, cx, cy };

    if (flags & SWP_NOSIZE)
        GetWindowRect(hwnd, &r);

    const POINT p = placed(hwnd, x, y, r.right - r.left, r.bottom - r.top);

    return SetWindowPos(hwnd, after, p.x, p.y, cx, cy, flags);
}

BOOL WINAPI move_window(HWND hwnd, int x, int y, int cx, int cy, BOOL repaint)
{
    if (active() && hwnd == handle())
        return TRUE;

    const POINT p = placed(hwnd, x, y, cx, cy);

    return MoveWindow(hwnd, p.x, p.y, cx, cy, repaint);
}

/* the display mode is never changed */
LONG WINAPI change_display_settings(DEVMODEA*, DWORD)
{
    return DISP_CHANGE_SUCCESSFUL;
}

LONG WINAPI change_display_settings_ex(LPCSTR, DEVMODEA*, HWND, DWORD, void*)
{
    return DISP_CHANGE_SUCCESSFUL;
}

/* our window procedure stays in front of what the game sets; the frame is ours, the game's own styles would take its title bar */
LONG WINAPI set_window_long(HWND hwnd, int index, LONG value)
{
    if (hwnd == handle() && index == GWL_WNDPROC)
        return reinterpret_cast<LONG>(window::set_procedure(reinterpret_cast<WNDPROC>(value)));

    if (hwnd == handle() && active() && (index == GWL_STYLE || index == GWL_EXSTYLE))
        return GetWindowLongA(hwnd, index);

    return SetWindowLongA(hwnd, index, value);
}

LONG WINAPI get_window_long(HWND hwnd, int index)
{
    if (hwnd == handle() && index == GWL_WNDPROC)
        return reinterpret_cast<LONG>(window::procedure());

    return GetWindowLongA(hwnd, index);
}

/* ---- modules loaded later ---- */

void apply();

template <auto Load, class... Args> HMODULE WINAPI load_library(Args... args)
{
    HMODULE module = Load(args...);

    apply();
    return module;
}

template <class F> void* address(F* function)
{
    return reinterpret_cast<void*>(function);
}

const Replacement replacements[] = {
    { "user32.dll", "GetCursorPos", address(get_cursor_pos) },
    { "user32.dll", "SetCursorPos", address(set_cursor_pos) },
    { "user32.dll", "ClipCursor", address(clip_cursor) },
    { "user32.dll", "WindowFromPoint", address(window_from_point) },
    { "user32.dll", "PeekMessageA", address(peek_message) },
    { "user32.dll", "GetMessageA", address(get_message) },
    { "user32.dll", "GetAsyncKeyState", address(get_async_key_state) },
    { "user32.dll", "GetKeyState", address(get_key_state) },
    { "user32.dll", "ScreenToClient", address(screen_to_client) },
    { "user32.dll", "ClientToScreen", address(client_to_screen) },
    { "user32.dll", "MapWindowPoints", address(map_window_points) },
    { "user32.dll", "GetClientRect", address(get_client_rect) },
    { "user32.dll", "GetWindowRect", address(get_window_rect) },
    { "user32.dll", "GetSystemMetrics", address(get_system_metrics) },
    { "user32.dll", "SetWindowPos", address(set_window_pos) },
    { "user32.dll", "MoveWindow", address(move_window) },
    { "user32.dll", "ChangeDisplaySettingsA", address(change_display_settings) },
    { "user32.dll", "ChangeDisplaySettingsExA", address(change_display_settings_ex) },
    { "user32.dll", "SetWindowLongA", address(set_window_long) },
    { "user32.dll", "GetWindowLongA", address(get_window_long) },
    { "kernel32.dll", "LoadLibraryA", address(load_library<LoadLibraryA, LPCSTR>) },
    { "kernel32.dll", "LoadLibraryW", address(load_library<LoadLibraryW, LPCWSTR>) },
    { "kernel32.dll", "LoadLibraryExA", address(load_library<LoadLibraryExA, LPCSTR, HANDLE, DWORD>) },
    { "kernel32.dll", "LoadLibraryExW", address(load_library<LoadLibraryExW, LPCWSTR, HANDLE, DWORD>) },
};

/* the game's own modules; null: POQ.exe */
constexpr const char* modules[] = { nullptr, "Gfx3D.dll", "mfc140.dll", "Mfx.dll", "OmUtil.dll", "UIWndEx.dll", "EasyRPG.dll", "BNNet.dll" };

std::unordered_map<void*, void*> g_replaced;        /* by the system's function */

void find(std::span<const Replacement> list)
{
    for (const Replacement& r : list)
        if (HMODULE dll = GetModuleHandleA(r.dll))
            if (void* function = address(GetProcAddress(dll, r.name)))
                g_replaced[function] = r.function;
}

void apply()
{
    for (const char* name : modules)
        if (HMODULE module = GetModuleHandleA(name))
            patch::each_import(module, [](void*& slot) {
                if (const auto it = g_replaced.find(slot); it != g_replaced.end())
                    patch::write_value(&slot, it->second);
            });
}

}

void init()
{
    find(replacements);
    find(gbk::replacements());
    apply();
}

}
