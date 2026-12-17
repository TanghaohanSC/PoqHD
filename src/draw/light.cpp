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
#include "follow.hpp"
#include "draw.hpp"
#include "gfx3d.hpp"

#include <algorithm>
#include <cstring>

namespace draw::light
{

namespace
{

/* POQ.exe (build 8087562): the functions' thunks and where they jump */
constexpr struct
{
    DWORD thunk, target;
} hooks_at[] = {
    { 0x8BF7, 0xA5010 },    /* scene */
    { 0x9381, 0xA4460 },    /* opaque sprite */
    { 0x5AAB, 0xA3F80 },    /* 50% sprite */
    { 0x9318, 0xA48B0 },    /* object sprite */
    { 0x30F8, 0xA4CF0 },    /* sprite at one level */
};

/* the light manager */
constexpr int mgr_cell = 0x60;
constexpr int mgr_ambient = 0x64;   /* byte: the level outside the grid */
constexpr int mgr_tables = 0x65;    /* the 18 tables, 64K WORDs each */

/* the grid */
constexpr int grid_stride = 0x1C;
constexpr int grid_rows = 0x20;
constexpr int grid_levels = 0x28;

constexpr DWORD rva_alpha_call = 0x82483;   /* the alpha sprites' Paint call in the shared sprite path */
constexpr DWORD rva_manager = 0x4C4218;
constexpr DWORD rva_grid = 0x4C4240;

struct GRECT
{
    int x, y, w, h;
    int extra;
};

using Scene = void(__fastcall*)(BYTE* mgr, void* edx, BYTE* dst, BYTE* src, BYTE* grid, GRECT rect);
using SpriteGrid = int(__fastcall*)(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip);
using SpriteRow = int(__fastcall*)(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip, int base_y);
using SpriteLevel = int(__fastcall*)(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, int x, int y, int level, const int* clip);
using SpritePaint = int(__fastcall*)(BYTE* spr, void* edx, BYTE* dst, int x, int y, DWORD flags, const int* clip);

Scene g_scene;
SpriteGrid g_opaque, g_blend;
SpriteRow g_row;
SpriteLevel g_level;
BYTE* g_base;

/* ---- the levels' factors, recovered from the game's tables ---- */

/* every entry floor(c * k), clamped to the channel's maximum: k (the narrowest bound), -1 if none fits */
double factor(const u16* table, int shift, int max)
{
    double lo = 0.0, hi = 4.0;

    for (int c = 1; c <= max; c++)
    {
        int v = (table[c << shift] >> shift) & max;

        lo = std::max(lo, static_cast<double>(v) / c);

        if (v < max)
            hi = std::min(hi, (v + 1.0) / c);
    }

    return lo < hi + 1e-9 ? lo : -1.0;
}

const u16* g_tables;
u16 g_signature[light_levels];
float g_k[light_levels][3];
bool g_k_new = true;

/* the tables as they are now (the game makes them again for day and night) */
void factors(BYTE* mgr)
{
    auto* tables = *reinterpret_cast<const u16**>(mgr + mgr_tables);

    if (!tables)
        return;

    bool same = tables == g_tables;

    for (int l = 0; l < light_levels && same; l++)
        same = g_signature[l] == tables[(l << 16) | 0xFFFF];

    if (same)
        return;

    bool plain = true;

    for (int l = 0; l < light_levels; l++)
    {
        const u16* t = tables + (static_cast<size_t>(l) << 16);
        double k[3] = { factor(t, 11, 31), factor(t, 5, 63), factor(t, 0, 31) };

        for (int c = 0; c < 3; c++)
        {
            plain = plain && k[c] >= 0;
            g_k[l][c] = static_cast<float>(k[c] >= 0 ? k[c] : (t[0xFFFF] >> (c == 0 ? 11 : c == 1 ? 5 : 0) & (c == 1 ? 63 : 31)) /
                (c == 1 ? 63.0 : 31.0));
        }

        g_signature[l] = tables[(l << 16) | 0xFFFF];
    }

    g_tables = tables;
    g_k_new = true;

    if (!plain)
        poqhd_log("light: the tables are not factors per channel (approximated)\n");

#ifdef POQHD_DEV
    poqhd_log("light: level 0 = %.3f %.3f %.3f, level %d = %.3f %.3f %.3f\n", g_k[0][0], g_k[0][1], g_k[0][2], light_levels - 1,
        g_k[light_levels - 1][0], g_k[light_levels - 1][1], g_k[light_levels - 1][2]);
#endif
}

/* ---- the grid, sent when it changes ---- */

u32 g_grid_id;
u32 g_grid_hash;

u32 grid_now(BYTE* mgr, BYTE* grid)
{
    factors(mgr);

    auto* levels = *reinterpret_cast<const u8**>(grid + grid_levels);
    int stride = *reinterpret_cast<int*>(grid + grid_stride);
    int rows = *reinterpret_cast<int*>(grid + grid_rows);

    if (!levels || stride <= 0 || rows <= 0 || stride > 4096 || rows > 4096)
        return g_grid_id;

    u32 h = 2166136261u;

    for (int i = 0; i < stride * rows; i++)
        h = (h ^ levels[i]) * 16777619u;

    h ^= static_cast<u32>(stride) * 31 + static_cast<u32>(rows) + mgr[mgr_ambient];

    if (g_grid_id && h == g_grid_hash && !g_k_new)
        return g_grid_id;

    Blob b;
    void* p = blob_new(static_cast<size_t>(stride) * rows, &b);
    auto* op = p ? put<OpGrid>(Kind::grid, 0) : nullptr;

    if (!op)
    {
        blob_free(b);
        return g_grid_id;
    }

    std::memcpy(p, levels, static_cast<size_t>(stride) * rows);
    op->id = ++g_grid_id;
    op->cols = static_cast<i16>(stride);
    op->rows = static_cast<i16>(rows);
    op->cell = static_cast<i16>(*reinterpret_cast<int*>(mgr + mgr_cell));
    op->ambient = mgr[mgr_ambient];
    op->levels = b;
    std::memcpy(op->k, g_k, sizeof(g_k));
    g_grid_hash = h;
    g_k_new = false;
    return g_grid_id;
}

/* ---- the painters ---- */

/*
 * Each followed if it is the outermost call, the game's own carried out where
 * the game draws; a sprite painter's result, 1 if it draws anything, either way.
 */
#define RESULT(...) follow::result(drawn, [&] { return __VA_ARGS__; }, __builtin_return_address(0))

/* whether a sprite at x, y draws anything into dst */
bool covers(BYTE* dst, BYTE* spr, int x, int y, const int* clip)
{
    int w = gfx3d::width(spr), h = gfx3d::height(spr);

    return dst && spr && follow::covers(dst, x, y, w, h, x, y, w, h, clip);
}

void sprite(BYTE* dst, BYTE* spr, int x, int y, const int* clip, follow::Mode m)
{
    follow::draw(spr, dst, x, y, gfx3d::width(spr), gfx3d::height(spr), x, y, clip, m);
}

/* the rectangle, given by value, goes on to the original (which destroys it) */
void __fastcall scene(BYTE* mgr, void* edx, BYTE* dst, BYTE* src, BYTE* grid, GRECT rect)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        follow::Mode m;

        m.cover = Cover::all;
        m.light = Light::scene;
        m.grid = grid_now(mgr, grid);
        follow::draw(src, dst, rect.x, rect.y, rect.w, rect.h, 0, 0, nullptr, m);
    }

    follow::reference([&] { g_scene(mgr, edx, dst, src, grid, rect); });
}

int __fastcall opaque(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        follow::Mode m;

        m.light = Light::grid;
        m.grid = grid_now(mgr, grid);
        sprite(dst, spr, x, y, clip, m);
    }

    return RESULT(g_opaque(mgr, edx, dst, spr, grid, x, y, clip));
}

int __fastcall blend(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        follow::Mode m;

        m.blend = Blend::half;
        m.light = Light::grid;
        m.grid = grid_now(mgr, grid);
        sprite(dst, spr, x, y, clip, m);
    }

    return RESULT(g_blend(mgr, edx, dst, spr, grid, x, y, clip));
}

/* lit along the grid row under the object's base; outside the grid at the ambient level */
int __fastcall row(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, BYTE* grid, int x, int y, const int* clip, int base_y)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        follow::Mode m;
        int rows = *reinterpret_cast<int*>(grid + grid_rows);
        int cell = std::max(1, *reinterpret_cast<int*>(mgr + mgr_cell));

        m.grid = grid_now(mgr, grid);

        if (base_y < 0 || base_y / cell >= rows)
        {
            m.light = Light::fixed;
            m.lv = static_cast<i16>(mgr[mgr_ambient] * 256);
        }
        else
        {
            m.light = Light::row;
            m.lv = static_cast<i16>(base_y);
        }

        sprite(dst, spr, x, y, clip, m);
    }

    return RESULT(g_row(mgr, edx, dst, spr, grid, x, y, clip, base_y));
}

int __fastcall level(BYTE* mgr, void* edx, BYTE* dst, BYTE* spr, int x, int y, int lvl, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = covers(dst, spr, x, y, clip);

    if (in.outermost() && drawn)
    {
        follow::Mode m;

        m.light = Light::fixed;
        m.lv = static_cast<i16>(std::clamp(lvl, 0, light_levels - 1) * 256);
        m.grid = grid_now(mgr, g_base + rva_grid);
        sprite(dst, spr, x, y, clip, m);
    }

    return RESULT(g_level(mgr, edx, dst, spr, x, y, lvl, clip));
}

#undef RESULT

/* a sprite with its alpha channel: painted as before (0x100), lit like the scene */
int __stdcall alpha_sprite(BYTE* spr, BYTE* dst, int x, int y, const int* clip)
{
    auto paint = reinterpret_cast<SpritePaint>((*reinterpret_cast<void***>(spr))[0x10 / 4]);
    gfx3d::Inside in;

    if (in.outermost() && dst)
    {
        follow::Mode m;

        m.cover = *reinterpret_cast<void**>(spr + gfx3d::alpha_data) ? Cover::alpha : Cover::key;
        m.light = Light::grid;
        m.grid = grid_now(g_base + rva_manager, g_base + rva_grid);
        sprite(dst, spr, x, y, clip, m);
    }

    return paint(spr, nullptr, dst, x, y, 0x100, clip);
}

/* push clip, y, x, dst, the sprite; call alpha_sprite (the original's pushes and call [edx+10h]) */
void alpha_init()
{
    static const BYTE orig[24] = {
        0xFF, 0x75, 0x10,               /* push [ebp+10h]   clip */
        0x8B, 0xC8,                     /* mov ecx, eax     sprite */
        0x68, 0x00, 0x01, 0x00, 0x00,   /* push 100h        alpha */
        0xFF, 0x75, 0xE4,               /* push [ebp-1Ch]   y */
        0x8B, 0x10,                     /* mov edx, [eax] */
        0xFF, 0x75, 0xE0,               /* push [ebp-20h]   x */
        0xFF, 0x75, 0x08,               /* push [ebp+8]     dst */
        0xFF, 0x52, 0x10,               /* call [edx+10h]   Paint(dst, x, y, flags, clip) */
    };
    BYTE* at = g_base + rva_alpha_call;

    if (std::memcmp(at, orig, sizeof(orig)) != 0)
    {
        poqhd_log("light: the alpha sprites' call is not as expected, left unlit\n");
        return;
    }

    BYTE code[24];
    int n = 0;

    for (BYTE b : { 0xFF, 0x75, 0x10, 0xFF, 0x75, 0xE4, 0xFF, 0x75, 0xE0, 0xFF, 0x75, 0x08, 0x50, 0xE8 })
        code[n++] = b;

    *reinterpret_cast<int*>(code + n) = static_cast<int>(reinterpret_cast<BYTE*>(alpha_sprite) - (at + n + 4));
    n += 4;

    while (n < static_cast<int>(sizeof(code)))
        code[n++] = 0x90;

    poqhd_patch(at, code, sizeof(code));
}

}

void init()
{
    g_base = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));

    void* hook[] = { reinterpret_cast<void*>(scene), reinterpret_cast<void*>(opaque), reinterpret_cast<void*>(blend),
        reinterpret_cast<void*>(row), reinterpret_cast<void*>(level) };

    for (const auto& h : hooks_at)
    {
        if (poqhd_jump_target(g_base + h.thunk) != g_base + h.target)
        {
            poqhd_log("light: POQ.exe not as expected at %08X, the light is not followed\n", static_cast<unsigned>(h.thunk));
            return;
        }
    }

    g_scene = reinterpret_cast<Scene>(g_base + hooks_at[0].target);
    g_opaque = reinterpret_cast<SpriteGrid>(g_base + hooks_at[1].target);
    g_blend = reinterpret_cast<SpriteGrid>(g_base + hooks_at[2].target);
    g_row = reinterpret_cast<SpriteRow>(g_base + hooks_at[3].target);
    g_level = reinterpret_cast<SpriteLevel>(g_base + hooks_at[4].target);

    for (int i = 0; i < 5; i++)
        poqhd_patch_thunk(g_base, hooks_at[i].thunk, hooks_at[i].target, hook[i]);

    alpha_init();
    poqhd_log("light: followed\n");
}

}
