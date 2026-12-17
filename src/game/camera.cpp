#include "game/camera.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"

#include <array>
#include <cmath>

namespace camera
{

namespace
{

/*
 * The pan (0xAEBC50) steps with OmUtil's MoveForAngle, which truncates cos * v
 * and sin * v toward zero. Only that call is redirected: projectiles keep their
 * exact paths.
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

}

void init()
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
