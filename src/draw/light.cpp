/*
 * The game's light, followed.
 *
 * The engine lights the scene and the sprites through a grid of light levels
 * (one byte a 4x4 cell) and 18 colour tables, one a level, each scaling red,
 * green and blue by its factors and truncating. Five functions of POQ.exe
 * use them (they write the pixels themselves, through Prepare):
 *
 *   0xB35010  the scene: the view's buffer copied through the grid
 *   0xB34460  an opaque sprite, a level a pixel
 *   0xB33F80  a 50% sprite, a level a pixel
 *   0xB348B0  an object's sprite, the levels along the grid row under its base
 *   0xB34CF0  a sprite at one level
 *
 * Each becomes a draw lit on the GPU: a level a pixel, bilinear between the
 * cells' centres, the factors exact (the original: 4x4 blocks, truncation,
 * a darkening 50% blend). Sprites with an alpha channel, which the original
 * left unlit at night, are lit like the rest (the call at 0xB12483).
 */
#include "draw/draw.hpp"
#include "draw/follow.hpp"
#include "draw/gfx3d.hpp"

#include "base/log.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace draw::light
{

namespace
{

/* POQ.exe (build 8087562): the functions' thunks and where they jump */
struct Hooked
{
    DWORD thunk, target;
};

constexpr Hooked scene_at = { 0x8BF7, 0xA5010 };
constexpr Hooked opaque_at = { 0x9381, 0xA4460 };
constexpr Hooked blend_at = { 0x5AAB, 0xA3F80 };
constexpr Hooked row_at = { 0x9318, 0xA48B0 };
constexpr Hooked level_at = { 0x30F8, 0xA4CF0 };

constexpr DWORD alpha_call_at = 0x82483;    /* the alpha sprites' Paint call in the shared sprite path */
constexpr DWORD manager_at = 0x4C4218;
constexpr DWORD grid_at = 0x4C4240;

/* the light manager */
constexpr int mgr_cell = 0x60;
constexpr int mgr_ambient = 0x64;   /* byte: the level outside the grid */
constexpr int mgr_tables = 0x65;    /* the 18 tables, 64K WORDs each */

/* the grid */
constexpr int grid_stride = 0x1C;
constexpr int grid_rows = 0x20;
constexpr int grid_levels = 0x28;

struct GRECT
{
    int x, y, w, h;
    int extra;
};

using Scene = void __thiscall(BYTE* mgr, BYTE* dst, BYTE* src, BYTE* grid, GRECT rect);
using SpriteGrid = int __thiscall(BYTE* mgr, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip);
using SpriteRow = int __thiscall(BYTE* mgr, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip, int base_y);
using SpriteLevel = int __thiscall(BYTE* mgr, BYTE* dst, BYTE* spr, int x, int y, int level, const int* clip);

Scene* g_scene;
SpriteGrid* g_opaque;
SpriteGrid* g_blend;
SpriteRow* g_row;
SpriteLevel* g_level;

/* ---- the levels' factors, recovered from the game's tables ---- */

/* a channel of a 565 colour */
struct Channel
{
    int shift, max;
};

constexpr std::array<Channel, 3> channels = { { { 11, 31 }, { 5, 63 }, { 0, 31 } } };

/* every entry is floor(c * k), clamped to the channel's maximum: k (the narrowest bound), below 0 if none fits */
double factor(const u16* table, Channel ch)
{
    double lo = 0.0, hi = 4.0;

    for (int c = 1; c <= ch.max; c++)
    {
        int v = table[c << ch.shift] >> ch.shift & ch.max;

        lo = std::max(lo, static_cast<double>(v) / c);

        if (v < ch.max)
            hi = std::min(hi, (v + 1.0) / c);
    }

    return lo < hi + 1e-9 ? lo : -1.0;
}

using Factors = std::array<std::array<float, 3>, light_levels>;

Factors factors_of(const u16* tables)
{
    Factors k;

    for (int l = 0; l < light_levels; l++)
    {
        const u16* table = tables + (static_cast<size_t>(l) << 16);

        for (int c = 0; c < 3; c++)
        {
            Channel ch = channels[c];
            double f = factor(table, ch);

            if (f < 0)
            {
                f = static_cast<double>(table[0xFFFF] >> ch.shift & ch.max) / ch.max;
                log_line("light: level {}'s table is not a factor (about {:.3f})", l, f);
            }

            k[l][c] = static_cast<float>(f);
        }
    }

    return k;
}

/* ---- the light as last sent ---- */

std::vector<u8> g_levels;
int g_cols, g_rows;
const u16* g_tables;
std::array<u16, light_levels> g_whites;     /* the tables' last entries: they tell day's from night's */

/* sent when it has changed */
void send_light(BYTE* mgr, const BYTE* grid)
{
    auto* tables = at<const u16*>(mgr, mgr_tables);
    auto* levels = at<const u8*>(grid, grid_levels);
    int cols = at<int>(grid, grid_stride), rows = at<int>(grid, grid_rows);

    if (!tables || !levels || cols <= 0 || rows <= 0 || cols > 4096 || rows > 4096)
        return;

    std::span<const u8> now(levels, static_cast<size_t>(cols) * rows);
    std::array<u16, light_levels> whites;

    for (int l = 0; l < light_levels; l++)
        whites[l] = tables[l << 16 | 0xFFFF];

    static Factors k;
    bool same_tables = tables == g_tables && whites == g_whites;

    if (same_tables && cols == g_cols && rows == g_rows && std::ranges::equal(now, g_levels))
        return;

    if (!same_tables)
        k = factors_of(tables);

    auto* op = put<OpGrid>(Kind::grid, 0);

    op->cols = static_cast<i16>(cols);
    op->rows = static_cast<i16>(rows);
    op->cell = static_cast<i16>(at<int>(mgr, mgr_cell));
    op->levels = blob_new(now.size());
    std::memcpy(op->levels, now.data(), now.size());
    std::memcpy(op->k, &k, sizeof(op->k));
    g_levels.assign(now.begin(), now.end());
    g_cols = cols;
    g_rows = rows;
    g_tables = tables;
    g_whites = whites;
}

/* ---- the painters ---- */

/*
 * Each followed if it is the outermost call, the game's own carried out where
 * the game draws; a sprite painter's result, 1 if it draws anything, either way.
 */

/* whether a sprite at x, y draws anything into dst */
bool covers(BYTE* dst, BYTE* spr, int x, int y, const int* clip)
{
    if (!dst || !spr)
        return false;

    int w = gfx3d::width(spr), h = gfx3d::height(spr);

    return follow::covers(dst, x, y, w, h, x, y, w, h, clip);
}

void sprite(BYTE* dst, BYTE* spr, int x, int y, const int* clip, const Mode& m)
{
    follow::draw(spr, dst, x, y, gfx3d::width(spr), gfx3d::height(spr), x, y, clip, m);
}

/* the rectangle, given by value, goes on to the original (which destroys it) */
void __thiscall scene(BYTE* mgr, BYTE* dst, BYTE* src, BYTE* grid, GRECT rect)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        send_light(mgr, grid);
        follow::draw(src, dst, rect.x, rect.y, rect.w, rect.h, 0, 0, nullptr, { .cover = Cover::all, .light = Light::scene });
    }

    follow::reference([&] { g_scene(mgr, dst, src, grid, rect); });
}

/* lit by the grid: opaque (Blend::replace) or a darkening 50% blend (Blend::half) */
template <SpriteGrid** original, Blend blend>
int __thiscall gridded(BYTE* mgr, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        send_light(mgr, grid);
        sprite(dst, spr, x, y, clip, { .blend = blend, .light = Light::grid });
    }

    return follow::result(drawn, [&] { return (*original)(mgr, dst, spr, grid, x, y, clip); }, __builtin_return_address(0));
}

/* lit along the grid row under the object's base; outside the grid at the ambient level */
int __thiscall row(BYTE* mgr, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip, int base_y)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        bool outside = base_y < 0 || base_y / std::max(1, at<int>(mgr, mgr_cell)) >= at<int>(grid, grid_rows);

        send_light(mgr, grid);
        sprite(dst, spr, x, y, clip, { .light = outside ? Light::fixed : Light::row,
            .lv = static_cast<i16>(outside ? mgr[mgr_ambient] * 256 : base_y) });
    }

    return follow::result(drawn, [&] { return g_row(mgr, dst, spr, grid, x, y, clip, base_y); }, __builtin_return_address(0));
}

int __thiscall level(BYTE* mgr, BYTE* dst, BYTE* spr, int x, int y, int l, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        send_light(mgr, exe + grid_at);
        sprite(dst, spr, x, y, clip, { .light = Light::fixed, .lv = static_cast<i16>(std::clamp(l, 0, light_levels - 1) * 256) });
    }

    return follow::result(drawn, [&] { return g_level(mgr, dst, spr, x, y, l, clip); }, __builtin_return_address(0));
}

/* a sprite with its alpha channel: painted as before (0x100), lit like the scene */
int __stdcall alpha_sprite(BYTE* spr, BYTE* dst, int x, int y, const int* clip)
{
    constexpr int paint = 0x10 / 4;     /* Paint(dst, x, y, flags, clip) */
    gfx3d::Inside in;

    if (in.outermost() && dst)
    {
        send_light(exe + manager_at, exe + grid_at);
        sprite(dst, spr, x, y, clip, { .cover = at<void*>(spr, gfx3d::alpha_data) ? Cover::alpha : Cover::key, .light = Light::grid });
    }

    return call_virtual<int>(spr, paint, dst, x, y, DWORD(0x100), clip);
}

/* the alpha sprites' Paint call made one of alpha_sprite: false: it is not as expected */
bool take_alpha_call()
{
    constexpr std::array<BYTE, 24> game = {
        0xFF, 0x75, 0x10,               /* push [ebp+10h]   clip */
        0x8B, 0xC8,                     /* mov ecx, eax     the sprite */
        0x68, 0x00, 0x01, 0x00, 0x00,   /* push 100h        its alpha */
        0xFF, 0x75, 0xE4,               /* push [ebp-1Ch]   y */
        0x8B, 0x10,                     /* mov edx, [eax] */
        0xFF, 0x75, 0xE0,               /* push [ebp-20h]   x */
        0xFF, 0x75, 0x08,               /* push [ebp+8]     dst */
        0xFF, 0x52, 0x10,               /* call [edx+10h]   Paint(dst, x, y, flags, clip) */
    };
    std::array<BYTE, 24> ours = {
        0xFF, 0x75, 0x10,               /* push [ebp+10h]   clip */
        0xFF, 0x75, 0xE4,               /* push [ebp-1Ch]   y */
        0xFF, 0x75, 0xE0,               /* push [ebp-20h]   x */
        0xFF, 0x75, 0x08,               /* push [ebp+8]     dst */
        0x50,                           /* push eax         the sprite */
        0xE8, 0x00, 0x00, 0x00, 0x00,   /* call alpha_sprite */
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    };
    constexpr int after_call = 18;
    BYTE* call = exe + alpha_call_at;

    at<int>(ours.data(), after_call - 4) = static_cast<int>(reinterpret_cast<BYTE*>(alpha_sprite) - (call + after_call));
    return std::ranges::equal(game, std::span(call, game.size())) && patch::write(call, ours);
}

}

void init()
{
    for (Hooked h : { scene_at, opaque_at, blend_at, row_at, level_at })
        if (patch::jump_target(exe + h.thunk) != exe + h.target)
        {
            log_line("light: POQ.exe not as expected at {:08X}, the light is not followed", h.thunk);
            return;
        }

    g_scene = patch::thunk(exe, scene_at.thunk, scene_at.target, scene);
    g_opaque = patch::thunk(exe, opaque_at.thunk, opaque_at.target, gridded<&g_opaque, Blend::replace>);
    g_blend = patch::thunk(exe, blend_at.thunk, blend_at.target, gridded<&g_blend, Blend::half>);
    g_row = patch::thunk(exe, row_at.thunk, row_at.target, row);
    g_level = patch::thunk(exe, level_at.thunk, level_at.target, level);

    if (!take_alpha_call())
        log_line("light: the alpha sprites' call is not as expected, left unlit");
}

}
