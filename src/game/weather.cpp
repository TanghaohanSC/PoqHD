/*
 * The game draws every raindrop as an opaque 2x10 block and every snowflake
 * as a 3x3 block from tiny sprites (CRAIN/CSnow, vtable +14h), at integer
 * positions; at 4K a raindrop is a solid 4x20 bar. Here the two paint
 * functions record the particles instead (position, velocity, the colour of
 * the sprite the game built for them) and the GPU draws them at the display's
 * resolution: raindrops as thin translucent streaks along their direction of
 * fall, as long as the distance they cover in a tick (motion blur), snowflakes
 * as soft round flakes.
 *
 * The particles of a frame go with the frame the game shows (draw::frame), so
 * they always match the picture. Snow retires flakes whose paint call drew
 * nothing; that result (on screen or not) is computed exactly as Paint does.
 * weather_hd=0 keeps the original drawing.
 *
 * Their number the game picks for 640, 800 and 1024 wide screens: here by the
 * picture's area, as dense as the original's.
 */
#include "game/weather.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "draw/draw.hpp"
#include "draw/gfx3d.hpp"
#include "window/window.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <vector>

namespace weather
{

namespace
{

/* POQ.exe (build 8087562) */
constexpr DWORD rain_paint_slot = 0x1ECF78 + 0x14, rain_paint_at = 0x45700;     /* CRAIN::Paint */
constexpr DWORD snow_paint_slot = 0x1ECFA8 + 0x14, snow_paint_at = 0x460B0;     /* CSnow::Paint */
constexpr DWORD set_amount_thunk = 0x3B4D, set_amount_at = 0x44BC0;
constexpr DWORD clip_at = 0x25C9DC;     /* GRECT: the screen, the clip of all particle paints */

/* a particle of the game's */
struct Drop
{
    int unused0;
    int life;
    int type;           /* rain: which of its sprites */
    int x, y;
    int unused1[2];
    int w, h;
    int unused2;
    int vx, vy;
    int unused3;
};

static_assert(sizeof(Drop) == 0x34);

using Paint = void __thiscall(BYTE* self, BYTE* dst);
using SetAmount = int __thiscall(BYTE* self, int percent);
using Colour = std::array<float, 3>;
using Clock = std::chrono::steady_clock;

Paint* g_rain_paint;
Paint* g_snow_paint;
SetAmount* g_set_amount;

std::vector<Particle> g_pending;    /* painted since the last frame */
std::vector<Particle> g_shown;
bool g_painted;                     /* a weather paint ran since the last frame */
Clock::time_point g_last_paint;

/* the mean colour of a particle's sprite, black its colour key */
Colour sprite_colour(BYTE* sprite)
{
    /* the game fills it pixel by pixel (SetPixel): drawn on the GPU */
    int pitch, n = 0;
    const BYTE* pixels = sprite ? draw::pixels(sprite, &pitch) : nullptr;
    Colour sum = {};

    for (int y = 0; pixels && y < gfx3d::height(sprite); y++)
        for (int x = 0; x < gfx3d::width(sprite); x++)
            if (WORD c = at<WORD>(pixels, y * pitch + x * 2))
            {
                sum[0] += (c >> 11) / 31.0f;
                sum[1] += (c >> 5 & 63) / 63.0f;
                sum[2] += (c & 31) / 31.0f;
                n++;
            }

    if (!n)
        return { 0.8f, 0.8f, 0.8f };

    for (float& v : sum)
        v /= n;

    return sum;
}

/* whether DBUF::Paint draws anything of a drop on dst */
bool on_screen(const BYTE* dst, const Drop& d)
{
    const int* clip = &at<int>(exe, clip_at);
    int x0 = std::max({ d.x, clip[0], 0 }), x1 = std::min({ d.x + d.w, clip[0] + clip[2], gfx3d::width(dst) });
    int y0 = std::max({ d.y, clip[1], 0 }), y1 = std::min({ d.y + d.h, clip[1] + clip[3], gfx3d::height(dst) });

    return x1 > x0 && y1 > y0;
}

void add(const Particle& p)
{
    if (g_pending.size() < max_particles)
        g_pending.push_back(p);
}

/* what a paint of the weather's draws: all its drops */
std::span<Drop> drops(BYTE* self, int count)
{
    Drop* first = at<Drop*>(self, 8);

    g_painted = true;
    g_last_paint = Clock::now();
    return { first, static_cast<std::size_t>(first && count > 0 ? count : 0) };
}

void __thiscall rain_paint(BYTE* self, BYTE* dst)
{
    if (!g_config.weather_hd)
        return g_rain_paint(self, dst);

    std::array<Colour, 3> colours;

    for (int type = 0; type < 3; type++)
        colours[type] = sprite_colour(at<BYTE*>(self, 0x1C + type * 4));

    for (const Drop& d : drops(self, at<int>(self, 4)))
    {
        if (d.life <= 0 || d.type < 0 || d.type > 2 || !on_screen(dst, d))
            continue;

        /*
         * The streak ends where the original drop ends and reaches back over
         * the distance covered in one tick (at least the original length).
         */
        bool slow = d.vx * d.vx + d.vy * d.vy < d.h * d.h;
        float x = d.x + d.w * 0.5f, y = static_cast<float>(d.y + d.h);
        float dx = static_cast<float>(slow ? 0 : d.vx), dy = static_cast<float>(slow ? d.h : d.vy);
        auto [r, g, b] = colours[d.type];

        add({ { x - dx, y - dy }, { x, y }, d.w * 0.6f, 0, {}, { r, g, b, 0.55f } });
    }
}

/* a flake drawn nowhere dies */
void __thiscall snow_paint(BYTE* self, BYTE* dst)
{
    if (!g_config.weather_hd)
        return g_snow_paint(self, dst);

    auto [r, g, b] = sprite_colour(at<BYTE*>(self, 0x14));

    for (Drop& d : drops(self, at<int>(self, 0x24)))
    {
        if (!on_screen(dst, d))
        {
            d.life = 0;
            continue;
        }

        float x = d.x + d.w * 0.5f, y = d.y + d.h * 0.5f;

        add({ { x, y }, { x, y }, std::max(d.w, d.h) * 0.65f, 1, {}, { r, g, b, 0.9f } });
    }
}

/* the drops' number for a strength in percent: the game's for a wide screen is 1024x768's */
int __thiscall set_amount(BYTE* self, int percent)
{
    int result = g_set_amount(self, percent);
    auto [w, h] = window::mode();
    int& count = at<int>(self, 4);

    if (w != 640 && w != 800 && w * h > 1024 * 768)
        count = static_cast<int>(static_cast<long long>(count) * w * h / (1024 * 768));

    return result;
}

}

std::span<const Particle> frame()
{
    /*
     * Only a frame that painted weather replaces the particles, and they go
     * away once no weather has been painted for a while (it stopped, another
     * scene).
     */
    if (g_painted)
    {
        std::swap(g_shown, g_pending);
        g_pending.clear();
        g_painted = false;
    }
    else if (Clock::now() - g_last_paint > std::chrono::milliseconds(100))
        g_shown.clear();

    return g_shown;
}

void init()
{
    /* the slots hold thunks to the functions */
    if (patch::jump_target(at<BYTE*>(exe, rain_paint_slot)) == exe + rain_paint_at &&
        patch::jump_target(at<BYTE*>(exe, snow_paint_slot)) == exe + snow_paint_at)
    {
        g_rain_paint = patch::pointer(exe + rain_paint_slot, rain_paint);
        g_snow_paint = patch::pointer(exe + snow_paint_slot, snow_paint);
    }
    else
        log_line("weather: its painting is not where expected, left as the game's");

    g_set_amount = patch::thunk(exe, set_amount_thunk, set_amount_at, set_amount);

    if (!g_set_amount)
        log_line("weather: its amount is not where expected, left as the game's");
}

}
