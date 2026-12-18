#include "game/camera.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/size.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace camera
{

namespace
{

/*
 * The pan (0xAEBC50) steps with OmUtil's MoveForAngle, which truncates cos * v
 * and sin * v toward zero: a small step every tick, so its direction is lost.
 * Only that call is redirected. The game's other calls are jumps of a whole
 * cell (64) and places set once, where the truncation is nothing; what flies
 * (CFlyEffect and its kind) keeps a place and a speed of its own in floats
 * and arrives after an exact count of ticks.
 */
constexpr DWORD step_call = 0x5BD28;    /* call [MoveForAngle] */

struct Point
{
    int x, y;

    bool operator==(const Point&) const = default;
};

using MoveForAngle = void __cdecl(Point* out, const Point* from, float angle, float speed);
MoveForAngle* g_move_for_angle;

/* the step taken at 1024x the speed for its precise direction */
void __cdecl step(Point* out, const Point* from, float angle, float speed)
{
    constexpr float fine = 1024;
    static Point last;
    static double rest_x, rest_y;
    Point far_off = {};

    /* the camera was placed by something else: start over */
    if (*from != last)
        rest_x = rest_y = 0;

    g_move_for_angle(&far_off, from, angle, speed * fine);

    double x = from->x + rest_x + (far_off.x - from->x) / fine;
    double y = from->y + rest_y + (far_off.y - from->y) / fine;

    *out = last = { static_cast<int>(std::floor(x + 0.5)), static_cast<int>(std::floor(y + 0.5)) };
    rest_x = x - last.x;
    rest_y = y - last.y;
}

/*
 * Every move of the view ends in the game's 0x5B780, which keeps it on the
 * map. A map smaller than the view (most rooms) it holds in the screen's top
 * left corner; here it is in the middle.
 */
constexpr DWORD keep_thunk = 0x2257, keep_target = 0x5B780;
constexpr DWORD map_pointer = 0x262C88;
constexpr int view_place = 4, view_bounds = 0xF0;       /* CViewPort's: what it shows, where it may be */
constexpr int map_place = 0x4E;                         /* in the map's header; the bounds are this, wider or narrower by the map's kind */

/* one direction of it, even as the game's */
int kept(int from, int length, int bounds_from, int bounds_length, int middle)
{
    const int last = bounds_from + bounds_length - length;

    return (last < bounds_from ? middle - length / 2 : std::clamp(from, bounds_from, last)) & ~1;
}

void __thiscall keep_on_map(BYTE* view)
{
    const BYTE* header = at<BYTE*>(exe, map_pointer);
    const Place& bounds = at<Place>(view, view_bounds);
    const Place& map = header ? at<Place>(header, map_place) : bounds;
    Place& shown = at<Place>(view, view_place);

    shown.x = kept(shown.x, shown.w, bounds.x, bounds.w, map.x + map.w / 2);
    shown.y = kept(shown.y, shown.h, bounds.y, bounds.h, map.y + map.h / 2);
}

/*
 * Left of or above the map the view's place is negative; the division into
 * tiles truncates, so the game (0x5B900 to 0x5D6E0, inlined in each move)
 * moves it 512 right and 256 down first and takes the 16 tiles off again:
 *   add eax, 200h; add ecx, 100h        and
 *   add dword ptr [esi+154h], -10h
 * Enough for its own 200 around a room, not for a small room in the middle
 * of a large screen: eight times as far (resolution::max_size goes by it).
 */
constexpr DWORD moves_begin = 0x5B900, moves_end = 0x5D700;
constexpr std::size_t moves = 11;

using Shift = std::array<BYTE, 11>;
using Unshift = std::array<BYTE, 7>;

constexpr Shift shift_near = { 0x05, 0, 0x02, 0, 0, 0x81, 0xC1, 0, 0x01, 0, 0 };
constexpr Shift shift_far = { 0x05, 0, 0x10, 0, 0, 0x81, 0xC1, 0, 0x08, 0, 0 };
constexpr Unshift unshift_near = { 0x83, 0x86, 0x54, 0x01, 0, 0, 0xF0 };
constexpr Unshift unshift_far = { 0x83, 0x86, 0x54, 0x01, 0, 0, 0x80 };

std::vector<BYTE*> all_of(std::span<const BYTE> code)
{
    std::vector<BYTE*> found;

    for (BYTE* from = exe + moves_begin;; from += code.size())
    {
        from = std::search(from, exe + moves_end, code.begin(), code.end());

        if (from == exe + moves_end)
            return found;

        found.push_back(from);
    }
}

void keep_small_maps_in_the_middle()
{
    const std::vector<BYTE*> shifts = all_of(shift_near), unshifts = all_of(unshift_near);

    if (shifts.size() != moves || unshifts.size() != moves || !patch::thunk(exe, keep_thunk, keep_target, keep_on_map))
    {
        log_line("camera: where it keeps the view is not as expected, left as the game's");
        return;
    }

    for (BYTE* code : shifts)
        patch::write(code, shift_far);

    for (BYTE* code : unshifts)
        patch::write(code, unshift_far);
}

/*
 * The view made again at another size (0x5E820, its buffers and its size; a
 * new mode in a game) stays where its top left corner was: here what is in the
 * middle of the screen stays there.
 */
constexpr DWORD size_thunk = 0x71D0, size_target = 0x5E820, place_view = 0x5AC40;
constexpr DWORD game_state = 0x226184;
constexpr int state_in_game = 3;

using SizeView = int __thiscall(BYTE* view, int w, int h);
using PlaceView = int __thiscall(BYTE* view, int x, int y);

SizeView* g_size_view;

int __thiscall size_view(BYTE* view, int w, int h)
{
    const Place before = at<Place>(view, view_place);
    const int result = g_size_view(view, w, h);

    if ((before.w != w || before.h != h) && at<int>(exe, game_state) == state_in_game && at<BYTE*>(exe, map_pointer))
        exe_function<PlaceView>(place_view)(view, before.x + (before.w - w) / 2, before.y + (before.h - h) / 2);

    return result;
}

void keep_the_middle()
{
    g_size_view = patch::thunk(exe, size_thunk, size_target, size_view);

    if (!g_size_view)
        log_line("camera: where the view is sized is not as expected: a new size keeps its top left corner");
}

void pan_by_fractions()
{
    BYTE* call = exe + step_call;

    g_move_for_angle = reinterpret_cast<MoveForAngle*>(GetProcAddress(GetModuleHandleW(L"OmUtil.dll"),
        "?MoveForAngle@@YAXPAVGPOINT@@PBV1@MM@Z"));

    if (!g_move_for_angle || call[0] != 0xFF || call[1] != 0x15 || *at<MoveForAngle**>(call, 2) != g_move_for_angle)
    {
        log_line("camera: its pan is not where expected, left as the game's");
        return;
    }

    /* call [import] -> call step; nop */
    std::array<BYTE, 6> code = { 0xE8, 0, 0, 0, 0, 0x90 };

    at<int>(code.data(), 1) = static_cast<int>(reinterpret_cast<BYTE*>(step) - (call + 5));
    patch::write(call, code);
}

}

void init()
{
    pan_by_fractions();
    keep_small_maps_in_the_middle();
    keep_the_middle();
}

}
