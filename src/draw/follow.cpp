/*
 * Following the game's drawing (follow.hpp).
 *
 * Every Gfx3D function that writes pixels is taken over at its thunk; the
 * outermost call is the one followed (Rectangle's Clears, CDD::Paint's
 * BltFast are inside theirs). DirectDraw's blits and fills come from
 * ddraw_obj.c when they are not inside one. The light painters and text
 * are followed in light.cpp and text.cpp.
 */
#include "follow.hpp"
#include "draw.hpp"
#include "gfx3d.hpp"
#include "pictures.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define TC __attribute__((thiscall))

namespace draw::follow
{

namespace
{

/* ---- the GPU buffers (game thread) ---- */

struct Info
{
    BYTE* obj;              /* an SBMP; nullptr: a DirectDraw surface's */
    SURFACE* surface;       /* that surface */
    u16 w, h;
    bool live;
    float scale;            /* relative to the world's (OpHold) */
    bool remade;            /* what it holds the game makes again (OpHold) */
    u32 pulled;             /* changes(b) when its pixels were last read back (pull) */
};

Info g_buf[max_buffers];
Buf g_free[max_buffers];
int g_free_n;
int g_next = 1;

Buf buf_new(int w, int h, Pic pic, BYTE* obj)
{
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
        return 0;

    Buf b = g_free_n ? g_free[--g_free_n] : g_next < max_buffers ? static_cast<Buf>(g_next++) : 0;

    if (!b)
    {
        poqhd_log("draw: more than %d buffers\n", max_buffers - 1);
        return 0;
    }

    g_buf[b] = { obj, nullptr, static_cast<u16>(w), static_cast<u16>(h), true, 1.0f, false, 0 };

    if (auto* op = put<OpCreate>(Kind::create, b))
    {
        op->w = static_cast<i16>(w);
        op->h_ = static_cast<i16>(h);
        op->pic = pic;
    }

    if (pic != no_pic)
        uses(pic);

    return b;
}

void buf_free(Buf b)
{
    if (!b || !g_buf[b].live)
        return;

    put<OpRelease>(Kind::release, b);
    g_buf[b].live = false;
    g_free[g_free_n++] = b;
}

/* ---- the game's SBMPs drawn into, or made blank (CreateSbmp) ---- */

constexpr int obj_slots = 8192;
BYTE* const tomb = reinterpret_cast<BYTE*>(1);

struct Obj
{
    BYTE* obj;
    Buf buf;
    bool blank;             /* made without pixels (CreateSbmp): black, as its memory is */
};

Obj g_obj[obj_slots];
int g_obj_n, g_obj_tombs;

u32 obj_slot(BYTE* p)
{
    return (reinterpret_cast<u32>(p) >> 3) * 2654435761u >> 19;
}

Obj* obj_find(BYTE* p)
{
    u32 h = obj_slot(p);

    for (int i = 0; i < obj_slots; i++)
    {
        Obj& o = g_obj[(h + i) & (obj_slots - 1)];

        if (o.obj == p)
            return &o;

        if (!o.obj)
            return nullptr;
    }

    return nullptr;
}

Obj* obj_add(BYTE* p)
{
    if (Obj* o = obj_find(p))
        return o;

    /* put up again when tombs fill it (a search stops only at an empty slot) */
    if (g_obj_n + g_obj_tombs >= obj_slots * 3 / 4)
    {
        static Obj live[obj_slots];
        int n = 0;

        for (const Obj& o : g_obj)
            if (o.obj > tomb)
                live[n++] = o;

        std::memset(g_obj, 0, sizeof(g_obj));
        g_obj_tombs = 0;
        g_obj_n = 0;

        for (int i = 0; i < n; i++)
        {
            u32 k = obj_slot(live[i].obj);

            while (g_obj[k & (obj_slots - 1)].obj)
                k++;

            g_obj[k & (obj_slots - 1)] = live[i];
            g_obj_n++;
        }

        if (g_obj_n >= obj_slots * 3 / 4)
        {
            poqhd_log("draw: more than %d SBMPs drawn into\n", g_obj_n);
            return nullptr;
        }
    }

    u32 h = obj_slot(p);

    for (int i = 0; i < obj_slots; i++)
    {
        Obj& o = g_obj[(h + i) & (obj_slots - 1)];

        if (!o.obj || o.obj == tomb)
        {
            g_obj_tombs -= o.obj == tomb;
            o = { p, 0, false };
            g_obj_n++;
            return &o;
        }
    }

    return nullptr;
}

void obj_remove(BYTE* p)
{
    if (Obj* o = obj_find(p))
    {
        buf_free(o->buf);
        o->obj = tomb;
        g_obj_n--;
        g_obj_tombs++;
    }
}

/* ---- the classes ---- */

enum class Cls : u8
{
    other,
    cdd,
    sbmp,
    rtbmp,
};

using WhoAmI = int(TC*)(BYTE* self);

/* by its vtable; the game's subclasses (its own CDD) by DBUF::WhoAmI: CDD 0, SBMP 4 */
Cls cls_of(BYTE* o)
{
    static struct { void* vtbl; Cls cls; } seen[32];
    static int seen_n;
    void* v = gfx3d::vtbl(o);

    if (v == gfx3d::g_class.rtbmp)
        return Cls::rtbmp;

    if (v == gfx3d::g_class.sbmp)
        return Cls::sbmp;

    if (v == gfx3d::g_class.cdd)
        return Cls::cdd;

    for (int i = 0; i < seen_n; i++)
        if (seen[i].vtbl == v)
            return seen[i].cls;

    int who = reinterpret_cast<WhoAmI>(static_cast<void**>(v)[0x34 / 4])(o);
    Cls c = who == 0 ? Cls::cdd : who == 4 ? Cls::sbmp : Cls::other;

    poqhd_log("draw: class with vtable %p is %s\n", v, c == Cls::cdd ? "a CDD" : c == Cls::sbmp ? "an SBMP" : "not known");

    if (seen_n < 32)
        seen[seen_n++] = { v, c };

    return c;
}

SURFACE* surface_of(BYTE* cdd)
{
    auto* s = *reinterpret_cast<SURFACE**>(cdd + gfx3d::cdd_surface);
    return dd_is_surface(s) ? s : nullptr;
}

/* ---- how a paint draws: Gfx3D's flags (analysis/gfx3d_primitives.md) ---- */

int field(BYTE* o, int at)
{
    return *reinterpret_cast<int*>(o + at);
}

/* a pixel shade table of the source: the CPixelShade at +0x18, index at */
u16 shade_table(BYTE* src, int at)
{
    BYTE* shade = *reinterpret_cast<BYTE**>(src + gfx3d::shade_obj);
    int i = field(src, at);

    if (!shade || i < 0 || i >= 256)
        return 0xFFFF;

    return table_of(*reinterpret_cast<u16**>(shade + 0x14 + 4 * i));
}

void not_yet(const char* cls, DWORD flags, BYTE* src)
{
#ifdef POQHD_DEV
    static DWORD seen[64];
    static int n;
    DWORD key = flags ^ (cls[0] << 24);

    for (int i = 0; i < n; i++)
        if (seen[i] == key)
            return;

    if (n < 64)
        seen[n++] = key;

    poqhd_log("draw: %s paint flags %X (%dx%d) not followed yet\n", cls, static_cast<unsigned>(flags), gfx3d::width(src),
        gfx3d::height(src));
#else
    (void)cls, (void)flags, (void)src;
#endif
}

float g_fade_level = -1;                /* the scene fade's level while it paints (fade), -1: none */
bool g_in_effect;                       /* an effect paints, glowing (effect_draw) */
bool fade_tables(BYTE* shade, int n, Mode* m);

/* DBUF / SBMP paints of a 16-bit source; false: not drawn (or not yet followed) */
bool mode_dbuf(BYTE* src, DWORD flags, Mode* m)
{
    switch (flags)
    {
    case 0:
    case 1:
        return true;

    case 0x10:
        m->colour = Colour::solid;
        m->c1 = static_cast<u16>(field(src, gfx3d::fill_c1));
        return true;

    case 0x11:
        m->cover = Cover::all;
        m->colour = Colour::two;
        m->c0 = static_cast<u16>(field(src, gfx3d::fill_c0));
        m->c1 = static_cast<u16>(field(src, gfx3d::fill_c1));
        return true;

    case 0x12:
        /* the silhouette with its edge pixels softened: on the GPU the silhouette, smooth */
        m->colour = Colour::solid;
        m->c1 = static_cast<u16>(field(src, gfx3d::fill_c1));
        return true;

    case 0x80:
        m->blend = Blend::half;
        return true;

    case 0x280:
        m->blend = Blend::level;
        m->level = static_cast<u8>(std::clamp(field(src, gfx3d::level16), 0, 16));
        return true;

    case 0x500:
    {
        /* T[n - i][dst] + T[i][src] (n: the shade's +0xC): both tables' matrices, summed on the GPU */
        BYTE* shade = *reinterpret_cast<BYTE**>(src + gfx3d::shade_obj);
        int i = field(src, gfx3d::shade_idx);

        if (!shade)
            return false;

        if (i == -3)
            return true;

        int n = field(shade, 0xC);

        if (i < 0 || n - i < 0 || n >= 256)
            return false;

        m->blend = Blend::shade;

        if (g_fade_level >= 0)
            return fade_tables(shade, n, m);
        m->table = shade_table(src, gfx3d::shade_idx);
        m->c0 = table_of(*reinterpret_cast<u16**>(shade + 0x14 + 4 * (n - i)));
        return m->table != 0xFFFF && m->c0 != 0xFFFF;
    }

    case 0x908:
        not_yet("SBMP", flags, src);
        return false;

    default:
        if ((flags >= 2 && flags <= 0xF) || (flags >= 0x13 && flags <= 0x7F))
        {
            m->cover = Cover::all;
            return true;
        }

        /* Gfx3D: any other value an opaque copy too */
        not_yet("SBMP", flags, src);
        m->cover = Cover::all;
        return true;
    }
}

bool mode_rtbmp(BYTE* src, DWORD flags, Mode* m)
{
    switch (flags)
    {
    case 0:
    case 1:
        return true;

    case 8:
        m->colour = Colour::scale;
        m->level = static_cast<u8>(std::clamp(field(src, gfx3d::rt_level), 0, 28));
        return true;

    case 0x20:
        m->colour = Colour::grey;
        return true;

    case 0x40:
        m->colour = Colour::mask;
        m->c1 = static_cast<u16>(field(src, gfx3d::rt_mask));
        return true;

    case 0x80:
        m->blend = g_in_effect ? Blend::glow : Blend::half;
        return true;

    case 0xA0:
        m->colour = Colour::grey;
        m->blend = Blend::half;
        return true;

    case 0xC0:
        m->colour = Colour::mask;
        m->c1 = static_cast<u16>(field(src, gfx3d::rt_mask));
        m->blend = Blend::half;
        return true;

    case 0x100:
        m->cover = *reinterpret_cast<void**>(src + gfx3d::alpha_data) ? Cover::alpha : Cover::key;
        return true;

    case 0x140:
        /* an item dragged where it cannot go: the cursor's icon through the mask */
        m->cover = *reinterpret_cast<void**>(src + gfx3d::alpha_data) ? Cover::alpha : Cover::key;
        m->colour = Colour::mask;
        m->c1 = static_cast<u16>(field(src, gfx3d::rt_mask));
        return true;

    case 0x280:
        m->blend = Blend::level;
        m->level = static_cast<u8>(std::clamp(field(src, gfx3d::level16), 0, 16));
        return true;

    case 0x300:
        m->cover = *reinterpret_cast<void**>(src + gfx3d::alpha_data) ? Cover::alpha : Cover::key;
        m->blend = Blend::level;
        m->level = static_cast<u8>(std::clamp(field(src, gfx3d::level16), 0, 16));
        return true;

    case 0x408:
    {
        int i = field(src, gfx3d::rt_level);

        if (i == -3)
            return true;

        if (i == -2)
            return mode_rtbmp(src, 8, m);

        m->colour = Colour::table;
        m->table = shade_table(src, gfx3d::rt_level);
        return m->table != 0xFFFF;
    }

    case 0x488:
        m->colour = Colour::table;
        m->table = shade_table(src, gfx3d::rt_level);
        m->blend = Blend::half;
        return m->table != 0xFFFF;

    default:
        not_yet("RTBMP", flags, src);
        return false;
    }
}

/* ---- a paint ---- */

/* a paint, followed if follow (the outermost call); true: it draws anything */
bool paint(BYTE* src, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip, u8 flip, bool follow)
{
    if (!src || !dst || IsBadReadPtr(src, 0x70) || IsBadReadPtr(dst, 0x78))
        return false;

    if (!covers(dst, x, y, w, h, x - sx, y - sy, gfx3d::width(src), gfx3d::height(src), clip))
        return false;

    if (!follow)
        return true;

    Cls cls = cls_of(src);
    Mode m;

    if (src[gfx3d::bpp] != 16)
    {
        not_yet(cls == Cls::rtbmp ? "RTBMP" : "SBMP", flags | 0x8000000, src);
        return true;
    }

    if (cls == Cls::rtbmp ? !mode_rtbmp(src, flags, &m) : !mode_dbuf(src, flags, &m))
        return true;

    /* a CDD onto a CDD, 0 or 1: DirectDraw's BltFast, 1 opaque (Gfx3D's software copy keys both) */
    if (cls == Cls::cdd && flags == 1 && cls_of(dst) == Cls::cdd)
        m.cover = Cover::all;

    m.flip = flip;
    draw(src, dst, x, y, w, h, x - sx, y - sy, clip, m);
    return true;
}

/* a scaled paint, followed if follow; true: it draws anything (Gfx3D: a part of the source and of dst, whatever its flags) */
bool stretch(BYTE* src, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy, DWORD flags, int sw, int sh, const int* clip,
    bool follow)
{
    if (!src || !dst || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0 || IsBadReadPtr(src, 0x70) || IsBadReadPtr(dst, 0x78))
        return false;

    Rect16 c = meet(clip_of(dst, clip), x, y, dw, dh);

    if (c.empty() || sx + sw <= 0 || sy + sh <= 0 || sx >= gfx3d::width(src) || sy >= gfx3d::height(src))
        return false;

    Buf d = follow ? dst_of(dst) : 0;
    Source s;

    if (!d || !source_of(src, &s))
        return true;

    /*
     * 0 keyed, 1 opaque; an RTBMP's other flags as its Paint has them (Gfx3D's
     * StretchPaint draws only 0x100 of them, nothing for the others the effects
     * and the text's icons ask for: drawn, a correction); a buffer's: nothing.
     */
    Mode m;

    if (flags == 1)
        m.cover = Cover::all;
    else if (flags && (cls_of(src) != Cls::rtbmp || !mode_rtbmp(src, flags, &m)))
        return true;

    auto* op = put<OpStretch>(Kind::stretch, d);

    if (!op)
        return true;

    op->src = s.buf;
    op->pic = s.buf ? no_pic : s.pic;
    op->cover = m.cover;
    op->colour = m.colour;
    op->blend = m.blend;
    op->light = Light::none;
    op->level = m.level;
    op->c0 = m.c0;
    op->c1 = m.c1;
    op->table = m.table;
    op->from = { static_cast<i16>(sx), static_cast<i16>(sy), static_cast<i16>(sx + sw), static_cast<i16>(sy + sh) };
    op->to = { static_cast<i16>(x), static_cast<i16>(y), static_cast<i16>(x + dw), static_cast<i16>(y + dh) };
    op->clip = c;

    if (!s.buf)
        uses(s.pic);

    return true;
}

void fill(Buf d, Rect16 r, u16 colour)
{
    if (!d || r.empty())
        return;

    if (auto* op = put<OpFill>(Kind::fill, d))
    {
        op->colour = colour;
        op->r = r;
    }
}

void dim(Buf d, Rect16 r, DimKind kind, u8 level, u16 table)
{
    if (!d || r.empty())
        return;

    if (auto* op = put<OpDim>(Kind::dim, d))
    {
        op->dim = kind;
        op->level = level;
        op->table = table;
        op->r = r;
    }
}

/* a light map's part r (map pixel of dst x, y: map[(y - y0) * stride + x - x0]), in pieces a chunk takes */
void dim_map(Buf d, Rect16 r, const u8* map, int x0, int y0, int stride)
{
    int w = r.x1 - r.x0;
    int rows = std::max(1, 60000 / std::max(w, 1));

    for (int y = r.y0; y < r.y1; y += rows)
    {
        int n = std::min(rows, r.y1 - y);
        auto* op = put<OpDim>(Kind::dim, d, static_cast<size_t>(w) * n);

        if (!op)
            return;

        op->dim = DimKind::map;
        op->r = { r.x0, static_cast<i16>(y), r.x1, static_cast<i16>(y + n) };
        op->mx = r.x0;
        op->my = static_cast<i16>(y);
        op->mw = static_cast<i16>(w);
        op->mh = static_cast<i16>(n);

        auto* out = reinterpret_cast<u8*>(op + 1);

        for (int j = 0; j < n; j++)
            std::memcpy(out + j * w, map + (y + j - y0) * stride + (r.x0 - x0), w);
    }
}

/* single pixels and runs of one colour */
struct Runs
{
    Buf d = 0;
    u16 colour = 0;
    Rect16 clip{};
    Run run[256];
    int n = 0;

    void add(int x, int y, int len)
    {
        if (y < clip.y0 || y >= clip.y1)
            return;

        int x0 = std::max(x, static_cast<int>(clip.x0)), x1 = std::min(x + len, static_cast<int>(clip.x1));

        if (x1 <= x0)
            return;

        if (n && run[n - 1].y == y && run[n - 1].x + run[n - 1].n == x0)
        {
            run[n - 1].n = static_cast<i16>(run[n - 1].n + x1 - x0);
            return;
        }

        if (n == 256)
            flush();

        run[n++] = { static_cast<i16>(x0), static_cast<i16>(y), static_cast<i16>(x1 - x0) };
    }

    void flush()
    {
        if (!n || !d)
            return;

        if (auto* op = put<OpPixels>(Kind::pixels, d, sizeof(Run) * n))
        {
            op->colour = colour;
            op->n = static_cast<u16>(n);
            op->clip = clip;
            std::memcpy(op + 1, run, sizeof(Run) * n);
        }

        n = 0;
    }
};

/* ---- colour tables ---- */

constexpr int max_tables = 1024;
constexpr u16 table_fade = max_tables - 2;     /* the fade's two tables (fade_tables) */

struct Table
{
    const u16* lut;
    bool dirty;
    float m[12];                /* its fit, as sent */
};

Table g_table[max_tables];
int g_tables;

/* out = m * (r, g, b, 1), least squares over the table (channels 0..1) */
void table_fit(const u16* lut, float* m, float* err)
{
    double a[4][4] = {}, b[3][4] = {};

    for (int c = 0; c < 65536; c += 3)
    {
        double in[4] = { (c >> 11) / 31.0, ((c >> 5) & 63) / 63.0, (c & 31) / 31.0, 1.0 };
        u16 o = lut[c];
        double out[3] = { (o >> 11) / 31.0, ((o >> 5) & 63) / 63.0, (o & 31) / 31.0 };

        for (int i = 0; i < 4; i++)
        {
            for (int j = 0; j < 4; j++)
                a[i][j] += in[i] * in[j];

            for (int k = 0; k < 3; k++)
                b[k][i] += in[i] * out[k];
        }
    }

    /* Gauss-Jordan on a, the three right sides at once */
    for (int i = 0; i < 4; i++)
    {
        int p = i;

        for (int r = i + 1; r < 4; r++)
            if (std::fabs(a[r][i]) > std::fabs(a[p][i]))
                p = r;

        for (int j = 0; j < 4; j++)
            std::swap(a[i][j], a[p][j]);

        for (int k = 0; k < 3; k++)
            std::swap(b[k][i], b[k][p]);

        double q = a[i][i];

        if (std::fabs(q) < 1e-12)
            continue;

        for (int j = 0; j < 4; j++)
            a[i][j] /= q;

        for (int k = 0; k < 3; k++)
            b[k][i] /= q;

        for (int r = 0; r < 4; r++)
        {
            if (r == i)
                continue;

            double f = a[r][i];

            for (int j = 0; j < 4; j++)
                a[r][j] -= f * a[i][j];

            for (int k = 0; k < 3; k++)
                b[k][r] -= f * b[k][i];
        }
    }

    for (int k = 0; k < 3; k++)
        for (int i = 0; i < 4; i++)
            m[k * 4 + i] = static_cast<float>(b[k][i]);

    /* the largest difference, in 565 steps of green */
    double worst = 0;

    for (int c = 0; c < 65536; c += 7)
    {
        double in[4] = { (c >> 11) / 31.0, ((c >> 5) & 63) / 63.0, (c & 31) / 31.0, 1.0 };
        double g = 0;

        for (int i = 0; i < 4; i++)
            g += m[4 + i] * in[i];

        worst = std::max(worst, std::fabs(std::clamp(g, 0.0, 1.0) - ((lut[c] >> 5) & 63) / 63.0) * 63);
    }

    *err = static_cast<float>(worst);
}

void table_send(u16 id)
{
    Table& t = g_table[id];
    auto* op = put<OpTable>(Kind::table, 0);

    float err;

    t.dirty = false;
    table_fit(t.lut, t.m, &err);

    if (!op)
        return;

    op->id = id;
    std::memcpy(op->m, t.m, sizeof(t.m));

#ifdef POQHD_DEV
    Blob b;

    if (void* p = blob_new(65536 * 2, &b))
    {
        std::memcpy(p, t.lut, 65536 * 2);
        op->lut = b;
    }

    if (err > 2.5f)
        poqhd_log("draw: colour table %p is not a tint (%.1f steps off)\n", static_cast<const void*>(t.lut), err);
#else
    (void)err;
#endif
}

using MakeTable = void(TC*)(BYTE* self, int i, u16* table);
MakeTable g_make_565, g_make_555;

void TC make_565(BYTE* self, int i, u16* table)
{
    g_make_565(self, i, table);

    for (int k = 0; k < g_tables; k++)
        if (g_table[k].lut == table)
            g_table[k].dirty = true;
}

void TC make_555(BYTE* self, int i, u16* table)
{
    g_make_555(self, i, table);
}

/* ---- the scene fade (POQ.exe) ---- */

/*
 * The fade between scenes (this +0x08 a counter, a tick each; +0x14 its mode
 * 1..3) paints the scene it saved through a CPixelShade's levels (0x500) at
 * counter / 3, in mode 2 at 7 - that (7: a Clear, black): a level every three
 * ticks. On the GPU the level is counter / 3 itself, the shade's two tables
 * around it mixed: a step every tick. Its two buffers (+0, +4) are made anew
 * for each fade: not kept.
 */
constexpr DWORD rva_fade_thunk = 0x7509, rva_fade = 0xA6770;

using Fade = int(TC*)(BYTE* self, BYTE* dst);
Fade g_fade;

int TC fade(BYTE* self, BYTE* dst)
{
    int& counter = *reinterpret_cast<int*>(self + 0x08);
    int mode = *reinterpret_cast<int*>(self + 0x14), was = counter;

    remade(*reinterpret_cast<BYTE**>(self));
    remade(*reinterpret_cast<BYTE**>(self + 4));

    if (mode < 1 || mode > 3 || counter < 0)
        return g_fade(self, dst);

    g_fade_level = mode == 2 ? 7 - counter / 3.0f : counter / 3.0f;

    /* the two ticks before black, a Clear in the game: painted at the level before, mixed on to black */
    if (mode == 2 && counter > 0 && counter < 3)
        counter = 3;

    int r = g_fade(self, dst);

    counter = was;
    g_fade_level = -1;
    return r;
}

/* a table between two, f of the way */
void table_mix(u16 id, u16 a, u16 b, float f)
{
    if (auto* op = put<OpTable>(Kind::table, 0))
    {
        op->id = id;

        for (int k = 0; k < 12; k++)
            op->m[k] = g_table[a].m[k] + (g_table[b].m[k] - g_table[a].m[k]) * f;
    }
}

bool fade_tables(BYTE* shade, int n, Mode* m)
{
    float l = std::clamp(g_fade_level, 0.0f, static_cast<float>(n));
    int lo = std::min(static_cast<int>(l), n), hi = std::min(lo + 1, n);
    auto level = [&](int k) { return table_of(*reinterpret_cast<u16**>(shade + 0x14 + 4 * k)); };
    u16 a = level(lo), b = level(hi), na = level(n - lo), nb = level(n - hi);

    if (a == 0xFFFF || b == 0xFFFF || na == 0xFFFF || nb == 0xFFFF)
        return false;

    table_mix(table_fade, a, b, l - lo);
    table_mix(table_fade + 1, na, nb, l - lo);
    m->table = table_fade;
    m->c0 = table_fade + 1;
    return true;
}

/* ---- the effects' glow (POQ.exe) ---- */

/*
 * The effects (spells, projectiles: CNormalEffect, CFlyCycleObj, CGhostMan,
 * CMethodUnit, all drawn by 0x3D500) take their blend from their data. The
 * glowing ones (fire, lightning, magic) the engine could only make 50%
 * translucent, grey and washed out over bright ground. With effect_glow their
 * 50% paints, scaled or not, blend by brightness (Blend::glow): a bright pixel
 * lightens what is there as light does (screen), a dark one (smoke) stays a
 * 50% mix, smoothly between.
 */
constexpr DWORD rva_effect_thunk = 0x435E, rva_effect = 0x3D500;

using EffectDraw = int(TC*)(BYTE* self, BYTE* dst);
EffectDraw g_effect_draw;

int TC effect_draw(BYTE* self, BYTE* dst)
{
    g_in_effect = g_poqhd.effect_glow != 0;

    int r = g_effect_draw(self, dst);

    g_in_effect = false;
    return r;
}

/* ---- the hooks on Gfx3D ---- */

using PaintLong = int(TC*)(BYTE*, BYTE*, int, int, int, int, int, int, DWORD, const int*);
using PaintShort = int(TC*)(BYTE*, BYTE*, int, int, DWORD, const int*);
using PaintNoClip = int(TC*)(BYTE*, BYTE*, int, int, DWORD);
using PaintInverse = int(TC*)(BYTE*, BYTE*, int, int, int, int, int, int, DWORD, int, const int*);
using PaintStretch = int(TC*)(BYTE*, BYTE*, int, int, int, int, int, int, DWORD, int, int, const int*);
using PaintRotate = int(TC*)(BYTE*, BYTE*, int, int, float, float, const int*);
using Clear5 = void(TC*)(BYTE*, int, int, int, int, int);
using SetPixel3 = void(TC*)(BYTE*, int, int, int);
using Line6 = void(TC*)(BYTE*, int, int, int, int, int, const int*);
using Decline5 = void(TC*)(BYTE*, int, int, int, int, int);
using Decline4 = void(TC*)(BYTE*, int, int, int, int);
using Flat3 = void(TC*)(BYTE*, int, int, u8*);
using Flat8 = void(TC*)(BYTE*, int, int, int, int, int, int, u8*, const int*);
using Build = int(TC*)(BYTE*, void*);
using Dtor = void(TC*)(BYTE*);
using Prepare = void*(TC*)(BYTE*, void*);
using Plain = int(TC*)(BYTE*);
using GetPixel = int(TC*)(BYTE*, int, int);
using SaveX = long(TC*)(BYTE*, const char*);
using CreateSbmpF = BYTE*(__cdecl*)(int, int);

PaintLong g_dbuf_paint, g_sbmp_paint_long, g_rtbmp_paint_long, g_cdd_paint;
PaintShort g_sbmp_paint, g_rtbmp_paint;
PaintNoClip g_sbmp_noclip, g_rtbmp_noclip;
PaintInverse g_rtbmp_inverse;
PaintStretch g_dbuf_stretch, g_rtbmp_stretch;
PaintRotate g_rtbmp_rotate;
Clear5 g_clear, g_fast_clear;
SetPixel3 g_set_pixel;
Line6 g_line;
Decline5 g_decline;
Decline4 g_decline_fast, g_decline_shade;
Flat3 g_flat3232;
Flat8 g_flat;
Build g_sbmp_build, g_dbuf_build;
Dtor g_sbmp_dtor, g_rtbmp_dtor;
#ifdef POQHD_DEV
Prepare g_cdd_prepare, g_sbmp_prepare;
#endif
Plain g_to555, g_to565;
GetPixel g_get_pixel;
SaveX g_save_dbuf, g_save_sbmp;
CreateSbmpF g_create_sbmp;

/*
 * Each paint: followed if it is the outermost call, the game's own carried out
 * where the game draws; its result, 1 if it draws anything, either way.
 */
#define RESULT(...) result(drawn, [&] { return __VA_ARGS__; }, __builtin_return_address(0))

int TC dbuf_paint(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, sx, sy, flags, clip, 0, in.outermost());

    return RESULT(g_dbuf_paint(self, dst, x, y, w, h, sx, sy, flags, clip));
}

int TC sbmp_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, sx, sy, flags, clip, 0, in.outermost());

    return RESULT(g_sbmp_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip));
}

int TC rtbmp_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, sx, sy, flags, clip, 0, in.outermost());

    return RESULT(g_rtbmp_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip));
}

int TC cdd_paint(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, sx, sy, flags, clip, 0, in.outermost());

    return RESULT(g_cdd_paint(self, dst, x, y, w, h, sx, sy, flags, clip));
}

int TC sbmp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, gfx3d::width(self), gfx3d::height(self), 0, 0, flags, clip, 0, in.outermost());

    return RESULT(g_sbmp_paint(self, dst, x, y, flags, clip));
}

int TC rtbmp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, gfx3d::width(self), gfx3d::height(self), 0, 0, flags, clip, 0, in.outermost());

    return RESULT(g_rtbmp_paint(self, dst, x, y, flags, clip));
}

int TC sbmp_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, gfx3d::width(self), gfx3d::height(self), 0, 0, flags, nullptr, 0, in.outermost());

    return RESULT(g_sbmp_noclip(self, dst, x, y, flags));
}

int TC rtbmp_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, gfx3d::width(self), gfx3d::height(self), 0, 0, flags, nullptr, 0, in.outermost());

    return RESULT(g_rtbmp_noclip(self, dst, x, y, flags));
}

/* direction 1: mirrored left to right, 2: top to bottom (the mirrored axis' source offset unused) */
int TC rtbmp_inverse(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, int dir, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, dir == 1 ? 0 : sx, dir == 2 ? 0 : sy, flags, clip,
        dir == 1 ? flip_x : dir == 2 ? flip_y : 0, in.outermost());

    return RESULT(g_rtbmp_inverse(self, dst, x, y, w, h, sx, sy, flags, dir, clip));
}

int TC dbuf_stretch(BYTE* self, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy, DWORD flags, int sw, int sh, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = stretch(self, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip, in.outermost());

    return RESULT(g_dbuf_stretch(self, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip));
}

int TC rtbmp_stretch(BYTE* self, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy, DWORD flags, int sw, int sh, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = stretch(self, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip, in.outermost());

    return RESULT(g_rtbmp_stretch(self, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip));
}

/* not reached (analysis/paint_modes_used.md): logged, nothing drawn */
int TC rtbmp_rotate(BYTE* self, BYTE* dst, int x, int y, float a, float b, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = false;

    if (in.outermost())
        not_yet("RTBMP rotate", 0, self);

    return RESULT(g_rtbmp_rotate(self, dst, x, y, a, b, clip));
}

#undef RESULT

void TC clear(BYTE* self, int c, int x, int y, int w, int h)
{
    gfx3d::Inside in;

    if (in.outermost())
        fill(dst_of(self), meet(clip_of(self, nullptr), x, y, w, h), static_cast<u16>(c));

    reference([&] { g_clear(self, c, x, y, w, h); });
}

/* the colour stored as a pair of pixels, low word first: the low word (a caller passing one colour gets it everywhere) */
void TC fast_clear(BYTE* self, int c, int x, int y, int w, int h)
{
    gfx3d::Inside in;

    if (in.outermost())
        fill(dst_of(self), meet(clip_of(self, nullptr), x, y, w, h), static_cast<u16>(c));

    reference([&] { g_fast_clear(self, c, x, y, w, h); });
}

void TC set_pixel(BYTE* self, int c, int x, int y)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        Runs r;

        r.d = dst_of(self);
        r.colour = static_cast<u16>(c);
        r.clip = clip_of(self, nullptr);
        r.add(x, y, 1);
        r.flush();
    }

    reference([&] { g_set_pixel(self, c, x, y); });
}

void TC line(BYTE* self, int c, int x1, int y1, int x2, int y2, const int* clip)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        Runs r;

        r.d = dst_of(self);
        r.colour = static_cast<u16>(c);
        r.clip = clip_of(self, clip);

        /* Bresenham, the pixels of a row as one run */
        int dx = std::abs(x2 - x1), dy = -std::abs(y2 - y1);
        int ix = x1 < x2 ? 1 : -1, iy = y1 < y2 ? 1 : -1;
        int e = dx + dy, x = x1, y = y1;

        for (int guard = 0; guard < 8192; guard++)
        {
            r.add(x, y, 1);

            if (x == x2 && y == y2)
                break;

            int e2 = 2 * e;

            if (e2 >= dy)
            {
                e += dy;
                x += ix;
            }

            if (e2 <= dx)
            {
                e += dx;
                y += iy;
            }
        }

        r.flush();
    }

    reference([&] { g_line(self, c, x1, y1, x2, y2, clip); });
}

/* level 1..4: each channel >> level, 5: black */
void decline_op(BYTE* self, int x, int y, int w, int h, int level)
{
    Buf d = dst_of(self);
    Rect16 r = meet(clip_of(self, nullptr), x, y, w, h);

    if (level >= 1 && level <= 4)
        dim(d, r, DimKind::shift, static_cast<u8>(level), 0);
    else if (level == 5)
        fill(d, r, 0);
}

void TC decline(BYTE* self, int x, int y, int w, int h, int level)
{
    gfx3d::Inside in;

    if (in.outermost())
        decline_op(self, x, y, w, h, level);

    reference([&] { g_decline(self, x, y, w, h, level); });
}

/* its width 0x400 before clipping */
void TC decline_fast(BYTE* self, int x, int y, int h, int level)
{
    gfx3d::Inside in;

    if (in.outermost())
        decline_op(self, x, y, 0x400, h, level);

    reference([&] { g_decline_fast(self, x, y, h, level); });
}

/* through the table at +0x18 / +0x38: -3 nothing, -2 black, no shade object nothing */
void TC decline_shade(BYTE* self, int x, int y, int w, int h)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        Buf d = dst_of(self);
        Rect16 r = meet(clip_of(self, nullptr), x, y, w, h);
        int i = field(self, gfx3d::rt_level);

        if (i == -2)
            fill(d, r, 0);
        else if (i != -3 && *reinterpret_cast<BYTE**>(self + gfx3d::shade_obj))
        {
            u16 t = shade_table(self, gfx3d::rt_level);

            if (t != 0xFFFF)
                dim(d, r, DimKind::table, 0, t);
        }
    }

    reference([&] { g_decline_shade(self, x, y, w, h); });
}

void TC flat3232(BYTE* self, int x, int y, u8* map)
{
    gfx3d::Inside in;

    if (in.outermost() && map)
    {
        Buf d = dst_of(self);
        Rect16 r = meet(clip_of(self, nullptr), x, y, 32, 32);

        if (d && !r.empty())
            dim_map(d, r, map, x, y, 32);
    }

    reference([&] { g_flat3232(self, x, y, map); });
}

/* dst pixel x', y' by map[(y' - y + sy) * mw + x' - x + sx], within (x, y, mw, mh) and clip */
void TC flat(BYTE* self, int x, int y, int sx, int sy, int mw, int mh, u8* map, const int* clip)
{
    gfx3d::Inside in;

    if (in.outermost() && map)
    {
        Buf d = dst_of(self);
        Rect16 r = meet(clip_of(self, clip), x, y, mw, mh);

        if (d && !r.empty())
            dim_map(d, r, map + sy * mw + sx, x, y, mw);
    }

    reference([&] { g_flat(self, x, y, sx, sy, mw, mh, map, clip); });
}

/* an SBMP made again from data: what it shows now */
int TC sbmp_build(BYTE* self, void* data)
{
    gfx3d::Inside in;
    int r = g_sbmp_build(self, data);

    if (in.outermost())
    {
        pictures::forget(self);

        if (Obj* o = obj_find(self))
        {
            o->blank = false;
            buf_free(o->buf);
            o->buf = 0;
        }
    }

    return r;
}

int TC dbuf_build(BYTE* self, void* data)
{
    gfx3d::Inside in;

    if (in.outermost())
        unfollowed("DBUF::Build", self, __builtin_return_address(0));

    return g_dbuf_build(self, data);
}

void TC sbmp_dtor(BYTE* self)
{
    pictures::forget(self);
    obj_remove(self);
    g_sbmp_dtor(self);
}

void TC rtbmp_dtor(BYTE* self)
{
    pictures::forget(self);
    g_rtbmp_dtor(self);
}

BYTE* __cdecl create_sbmp(int w, int h)
{
    BYTE* p = g_create_sbmp(w, h);

    if (p)
    {
        pictures::forget(p);

        if (Obj* o = obj_add(p))
        {
            buf_free(o->buf);
            o->buf = 0;
            o->blank = true;
        }
    }

    return p;
}

/* reads: the buffer's pixels as the GPU drew them first */
int TC get_pixel(BYTE* self, int x, int y)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        reads("GetPixel", self, __builtin_return_address(0));
        pull(self);
    }

    return g_get_pixel(self, x, y);
}

long TC save_dbuf(BYTE* self, const char* name)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        reads("DBUF::SaveToXBmpFile", self, __builtin_return_address(0));
        pull(self);
    }

    return g_save_dbuf(self, name);
}

long TC save_sbmp(BYTE* self, const char* name)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        reads("SBMP::SaveToXBmpFile", self, __builtin_return_address(0));
        pull(self);
    }

    return g_save_sbmp(self, name);
}

int TC to555(BYTE* self)
{
    gfx3d::Inside in;

    if (in.outermost())
        unfollowed("Convet565To555", self, __builtin_return_address(0));

    return g_to555(self);
}

int TC to565(BYTE* self)
{
    gfx3d::Inside in;

    if (in.outermost())
        unfollowed("Convet555To565", self, __builtin_return_address(0));

    return g_to565(self);
}

#ifdef POQHD_DEV
/* development: a buffer's pixels reached outside every call followed */
void* TC cdd_prepare(BYTE* self, void* rect)
{
    if (!gfx3d::inside())
        unfollowed("CDD::Prepare", self, __builtin_return_address(0));

    return g_cdd_prepare(self, rect);
}

void* TC sbmp_prepare(BYTE* self, void* rect)
{
    if (!gfx3d::inside())
        unfollowed("SBMP::Prepare", self, __builtin_return_address(0));

    return g_sbmp_prepare(self, rect);
}
#endif

}

/* ---- the interface ---- */

void draw(BYTE* src, BYTE* dst, int x, int y, int w, int h, int dx, int dy, const int* clip, Mode m)
{
    Buf d = dst_of(dst);

    if (!d)
        return;

    Rect16 c = meet(clip_of(dst, clip), x, y, w, h);
    Source s;

    if (c.empty() || !source_of(src, &s))
        return;

    c = meet(c, dx, dy, s.w, s.h);

    if (c.empty())
        return;

    /* with its alpha channel: the entry of the alpha this paint shows */
    if (m.cover == Cover::alpha)
    {
        if (m.flip)
            not_yet("RTBMP mirrored", 0x100, src);

        s.pic = s.buf ? no_pic : pictures::of_alpha(s.pic, src, c.x0 - dx, c.y0 - dy, c.x1 - c.x0, c.y1 - c.y0);

        if (s.pic == no_pic)
        {
            not_yet("RTBMP", 0x100 | 0x4000000, src);
            return;
        }
    }

    auto* op = put<OpDraw>(Kind::draw, d);

    if (!op)
        return;

    op->src = s.buf;
    op->pic = s.buf ? no_pic : s.pic;
    op->cover = m.cover;
    op->colour = m.colour;
    op->blend = m.blend;
    op->light = m.light;
    op->flip = m.flip;
    op->level = m.level;
    op->c0 = m.c0;
    op->c1 = m.c1;
    op->dx = static_cast<i16>(dx);
    op->dy = static_cast<i16>(dy);
    op->clip = c;
    op->lv = m.lv;
    op->table = m.table;
    op->grid = m.grid;

    if (!s.buf)
        uses(s.pic);
}

bool covers(BYTE* dst, int x, int y, int w, int h, int dx, int dy, int sw, int sh, const int* clip)
{
    return !meet(meet(clip_of(dst, clip), x, y, w, h), dx, dy, sw, sh).empty();
}

/* ---- pixels the game reads (docs/architecture.md, 9) ---- */

void pull(BYTE* dbuf)
{
    if constexpr (gfx3d::game_draws)
        return;

    Buf b = 0;
    BYTE* px = nullptr;
    int pitch = 0;

    if (!dbuf || IsBadReadPtr(dbuf, 0x78))
        return;

    switch (cls_of(dbuf))
    {
    case Cls::cdd:
        if (SURFACE* s = surface_of(dbuf); s && s->bpp == 16)
        {
            b = of_surface(s);
            px = s->surface;
            pitch = s->pitch;
        }

        break;

    case Cls::sbmp:
        if (Obj* o = obj_find(dbuf); o && dbuf[gfx3d::bpp] == 16)
        {
            b = o->buf;
            px = *reinterpret_cast<BYTE**>(dbuf + gfx3d::pixels);
            pitch = *reinterpret_cast<int*>(dbuf + gfx3d::pitch);
        }

        break;

    default:
        break;
    }

    Info& f = g_buf[b];

    if (!b || !f.live || !px || f.pulled == changes(b))
        return;

    Blob blob = 0;
    auto* pixels = static_cast<u16*>(blob_new(size_t(f.w) * f.h * 2, &blob));
    auto* op = pixels ? put<OpPull>(Kind::pull, b) : nullptr;

    if (!op)
    {
        blob_free(blob);
        return;
    }

    op->w = static_cast<i16>(f.w);
    op->h_ = static_cast<i16>(f.h);
    op->key = static_cast<u16>(*reinterpret_cast<int*>(dbuf + gfx3d::trans));
    op->pixels = blob;

    u32 seq = seq_now();

    flush();

    /* executed within a frame or two: not waited for past that (its blob not freed: it may still be filled) */
    if (!wait_done(seq, 2000))
    {
        poqhd_log("draw: buffer %d (%dx%d) not read back in time\n", b, f.w, f.h);
        return;
    }

    for (int y = 0; y < f.h; y++)
        std::memcpy(px + size_t(y) * pitch, pixels + size_t(y) * f.w, size_t(f.w) * 2);

    blob_free(blob);
    f.pulled = changes(b);
}

Size size_of(Buf b)
{
    return b && g_buf[b].live ? Size{ g_buf[b].w, g_buf[b].h } : Size{ 0, 0 };
}

Buf of_surface(SURFACE* s)
{
    return s ? s->gpu : 0;
}

Buf dst_of(BYTE* dbuf)
{
    if (!dbuf || IsBadReadPtr(dbuf, 0x78))
        return 0;

    switch (cls_of(dbuf))
    {
    case Cls::cdd:
        return of_surface(surface_of(dbuf));

    case Cls::sbmp:
    {
        Obj* o = obj_add(dbuf);

        if (!o)
            return 0;

        if (!o->buf)
        {
            int w = gfx3d::width(dbuf), h = gfx3d::height(dbuf);
            Pic pic = o->blank || dbuf[gfx3d::bpp] != 16 ? no_pic : pictures::of_paper(dbuf);

            o->buf = buf_new(w, h, pic, dbuf);
        }

        return o->buf;
    }

    default:
        unfollowed("a paint into", dbuf, __builtin_return_address(0));
        return 0;
    }
}

bool source_of(BYTE* paper, Source* s)
{
    *s = { 0, no_pic, gfx3d::width(paper), gfx3d::height(paper) };

    switch (cls_of(paper))
    {
    case Cls::cdd:
        s->buf = of_surface(surface_of(paper));
        return s->buf != 0;

    case Cls::sbmp:
        if (Obj* o = obj_find(paper); o && (o->buf || o->blank))
        {
            s->buf = o->buf ? o->buf : dst_of(paper);
            return s->buf != 0;
        }

        [[fallthrough]];

    default:
        s->pic = pictures::of_paper(paper);
        return s->pic != no_pic;
    }
}

Rect16 meet(Rect16 r, int x, int y, int w, int h)
{
    r.x0 = static_cast<i16>(std::max<int>(r.x0, x));
    r.y0 = static_cast<i16>(std::max<int>(r.y0, y));
    r.x1 = static_cast<i16>(std::min<int>(r.x1, x + w));
    r.y1 = static_cast<i16>(std::min<int>(r.y1, y + h));
    return r;
}

Rect16 clip_of(BYTE* dbuf, const int* clip)
{
    Rect16 r = { 0, 0, 0, 0 };
    Buf b = 0;

    switch (cls_of(dbuf))
    {
    case Cls::cdd:
        b = of_surface(surface_of(dbuf));
        break;

    case Cls::sbmp:
        if (Obj* o = obj_find(dbuf))
            b = o->buf;

        break;

    default:
        break;
    }

    Size z = size_of(b);

    r.x1 = static_cast<i16>(z.w ? z.w : gfx3d::width(dbuf));
    r.y1 = static_cast<i16>(z.h ? z.h : gfx3d::height(dbuf));

    const int* area = reinterpret_cast<const int*>(dbuf + gfx3d::area_x);

    r = meet(r, area[0], area[1], area[2], area[3]);

    if (clip)
        r = meet(r, clip[0], clip[1], clip[2], clip[3]);

    return r;
}

u16 table_of(const u16* lut)
{
    if (!lut)
        return 0xFFFF;

    int i = 0;

    while (i < g_tables && g_table[i].lut != lut)
        i++;

    if (i == g_tables)
    {
        if (g_tables == table_fade)
            return 0xFFFF;

        g_table[g_tables++] = { lut, true };
    }

    if (g_table[i].dirty)
        table_send(static_cast<u16>(i));

    return static_cast<u16>(i);
}

void hold(Buf b)
{
    if (auto* op = put<OpHold>(Kind::hold, b))
    {
        op->ui = g_buf[b].scale;
        op->remade = g_buf[b].remade;
    }
}

bool scale(BYTE* dbuf, float ui)
{
    Buf b = dst_of(dbuf);

    if (!b || g_buf[b].scale == ui)
        return false;

    g_buf[b].scale = ui;
    hold(b);
    return true;
}

void remade(BYTE* dbuf)
{
    Buf b = dst_of(dbuf);

    if (!b || g_buf[b].remade)
        return;

    g_buf[b].remade = true;
    hold(b);
}

void uses(Pic p)
{
    pictures::drawn(p);
}

/* development: a call of the game's, logged once from each place (what it reaches, how) */
void noted(const char* what, BYTE* dbuf, void* caller, const char* how)
{
#ifdef POQHD_DEV
    static void* seen[128];
    static int n;

    for (int i = 0; i < n; i++)
        if (seen[i] == caller)
            return;

    if (n < 128)
        seen[n++] = caller;

    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCSTR>(caller), &m))
        GetModuleFileNameA(m, name, sizeof(name));

    const char* base = std::strrchr(name, '\\');

    poqhd_log("draw: %s %p (%dx%d) %s, from %s+%X\n", what, static_cast<void*>(dbuf), dbuf ? gfx3d::width(dbuf) : 0,
        dbuf ? gfx3d::height(dbuf) : 0, how, base ? base + 1 : name,
        static_cast<unsigned>(static_cast<BYTE*>(caller) - reinterpret_cast<BYTE*>(m)));
#else
    (void)what, (void)dbuf, (void)caller, (void)how;
#endif
}

void unfollowed(const char* what, BYTE* dbuf, void* caller)
{
    noted(what, dbuf, caller, "not followed");
}

void differs(void* caller, int game, bool drawn)
{
    noted("a drawing call's result", nullptr, caller, game ? "1 where nothing is drawn" : "0 where something is drawn");
}

/* development: the game reads a buffer's pixels (none without its drawing: section 9) or a picture's */
void reads(const char* what, BYTE* dbuf, void* caller)
{
    Obj* o = cls_of(dbuf) == Cls::sbmp ? obj_find(dbuf) : nullptr;
    bool drawn = cls_of(dbuf) == Cls::cdd || (o && o->buf);

    noted(what, dbuf, caller, drawn ? "read, a buffer drawn into" : "read, a picture");
}

void init()
{
    int n = 0;

    n += gfx3d::take("?Paint@DBUF@@UAEHPAV1@HHHHHHKPBVGRECT@@@Z", dbuf_paint, &g_dbuf_paint);
    n += gfx3d::take("?Paint@SBMP@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", sbmp_paint_long, &g_sbmp_paint_long);
    n += gfx3d::take("?Paint@SBMP@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z", sbmp_paint, &g_sbmp_paint);
    n += gfx3d::take("?PaintNoClip@SBMP@@UAEHPAVDBUF@@HHK@Z", sbmp_noclip, &g_sbmp_noclip);
    n += gfx3d::take("?Paint@RTBMP@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", rtbmp_paint_long, &g_rtbmp_paint_long);
    n += gfx3d::take("?Paint@RTBMP@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z", rtbmp_paint, &g_rtbmp_paint);
    n += gfx3d::take("?PaintNoClip@RTBMP@@UAEHPAVDBUF@@HHW4PAINT_TYPE@@@Z", rtbmp_noclip, &g_rtbmp_noclip);
    n += gfx3d::take("?InversePaint@RTBMP@@UAEHPAVDBUF@@HHHHHHKW4PAINT_DIRECTION@@PBVGRECT@@@Z", rtbmp_inverse, &g_rtbmp_inverse);
    n += gfx3d::take("?StretchPaint@DBUF@@UAEHPAV1@HHHHHHKHHPBVGRECT@@@Z", dbuf_stretch, &g_dbuf_stretch);
    n += gfx3d::take("?StretchPaint@RTBMP@@UAEHPAVDBUF@@HHHHHHKHHPBVGRECT@@@Z", rtbmp_stretch, &g_rtbmp_stretch);
    n += gfx3d::take("?RotatePaint@RTBMP@@UAEHPAVDBUF@@HHMMPBVGRECT@@@Z", rtbmp_rotate, &g_rtbmp_rotate);
    n += gfx3d::take("?Paint@CDD@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", cdd_paint, &g_cdd_paint);
    n += gfx3d::take("?Clear@DBUF@@UAEXHHHHH@Z", clear, &g_clear);
    n += gfx3d::take("?FastClear16@DBUF@@UAEXHHHHH@Z", fast_clear, &g_fast_clear);
    n += gfx3d::take("?SetPixel@DBUF@@UAEXHHH@Z", set_pixel, &g_set_pixel);
    n += gfx3d::take("?Line@DBUF@@UAEXHHHHHPBVGRECT@@@Z", line, &g_line);
    n += gfx3d::take("?Decline@DBUF@@UAEXHHHHH@Z", decline, &g_decline);
    n += gfx3d::take("?DeclineFast@DBUF@@UAEXHHHH@Z", decline_fast, &g_decline_fast);
    n += gfx3d::take("?DeclineByPixelShade@DBUF@@QAEXHHHH@Z", decline_shade, &g_decline_shade);
    n += gfx3d::take("?Flat3232@DBUF@@UAEXHHPAX@Z", flat3232, &g_flat3232);
    n += gfx3d::take("?Flat@DBUF@@UAEXHHHHHHPAXPBVGRECT@@@Z", flat, &g_flat);
    n += gfx3d::take("?Build@SBMP@@UAEHPAX@Z", sbmp_build, &g_sbmp_build);
    n += gfx3d::take("?Build@DBUF@@UAEHPAX@Z", dbuf_build, &g_dbuf_build);
    n += gfx3d::take("??1SBMP@@UAE@XZ", sbmp_dtor, &g_sbmp_dtor);
    n += gfx3d::take("??1RTBMP@@UAE@XZ", rtbmp_dtor, &g_rtbmp_dtor);
    n += gfx3d::take("?CreateSbmp@@YAPAVSBMP@@HH@Z", create_sbmp, &g_create_sbmp);
    n += gfx3d::take("?GetPixel@DBUF@@QAEHHH@Z", get_pixel, &g_get_pixel);
    n += gfx3d::take("?SaveToXBmpFile@DBUF@@UAEJPBD@Z", save_dbuf, &g_save_dbuf);
    n += gfx3d::take("?SaveToXBmpFile@SBMP@@UAEJPBD@Z", save_sbmp, &g_save_sbmp);
    n += gfx3d::take("?Convet565To555@DBUF@@UAEXXZ", to555, &g_to555);
    n += gfx3d::take("?Convet555To565@DBUF@@UAEXXZ", to565, &g_to565);
    n += gfx3d::take("?CreateTableLinear565@CPixelShade@@AAEXHPAG@Z", make_565, &g_make_565);
    n += gfx3d::take("?CreateTableLinear555@CPixelShade@@AAEXHPAG@Z", make_555, &g_make_555);
#ifdef POQHD_DEV
    n += gfx3d::take("?Prepare@CDD@@UAEPAXPAVGRECT@@@Z", cdd_prepare, &g_cdd_prepare);
    n += gfx3d::take("?Prepare@SBMP@@UAEPAXPAVGRECT@@@Z", sbmp_prepare, &g_sbmp_prepare);
#endif
    poqhd_log("draw: %d of Gfx3D's functions followed\n", n);

    BYTE* exe = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));

    if (poqhd_jump_target(exe + rva_fade_thunk) == exe + rva_fade)
        g_fade = reinterpret_cast<Fade>(poqhd_patch_rel32(exe + rva_fade_thunk, reinterpret_cast<void*>(fade)));
    else
        poqhd_log("draw: the scene fade not where expected: it steps as the game's\n");

    if (poqhd_jump_target(exe + rva_effect_thunk) == exe + rva_effect)
        g_effect_draw = reinterpret_cast<EffectDraw>(poqhd_patch_rel32(exe + rva_effect_thunk, reinterpret_cast<void*>(effect_draw)));
    else
        poqhd_log("draw: the effects' paint not where expected: no glow\n");
}

#ifdef POQHD_DEV
/*
 * development: every GPU buffer compared with its game buffer (check.cpp), when
 * the file <game>\check appears; anything in it: every buffer saved as well
 */
void check_all()
{
    char path[MAX_PATH];

    std::snprintf(path, sizeof(path), "%scheck", g_config.game_path);

    WIN32_FILE_ATTRIBUTE_DATA file;

    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &file))
        return;

    DeleteFileA(path);

    bool keep = file.nFileSizeLow > 0;

    int n = 0;

    for (int b = 1; b < g_next; b++)
    {
        Info& f = g_buf[b];
        const BYTE* px = nullptr;
        int pitch = 0;

        if (!f.live)
            continue;

        if (f.surface)
        {
            px = f.surface->surface;
            pitch = f.surface->pitch;
        }
        else if (f.obj && f.obj[gfx3d::bpp] == 16)
        {
            px = *reinterpret_cast<BYTE**>(f.obj + gfx3d::pixels);
            pitch = *reinterpret_cast<int*>(f.obj + gfx3d::pitch);
        }

        Blob blob = 0;
        auto* copy = px ? static_cast<u16*>(blob_new(size_t(f.w) * f.h * 2, &blob)) : nullptr;

        if (!copy)
            continue;

        for (int y = 0; y < f.h; y++)
            std::memcpy(copy + y * f.w, px + y * pitch, size_t(f.w) * 2);

        if (auto* op = put<OpCheck>(Kind::check, static_cast<Buf>(b)))
        {
            op->w = static_cast<i16>(f.w);
            op->h_ = static_cast<i16>(f.h);
            op->pixels = blob;
            op->keep = keep;
            n++;
        }
        else
            blob_free(blob);
    }

    poqhd_log("check: %d buffers\n", n);
}
#endif
}

using namespace draw;
using namespace draw::follow;

/* ---- the game drawing again what the GPU buffers hold (docs/architecture.md, 8) ---- */

namespace
{

std::atomic<bool> g_repaint;

constexpr DWORD rva_scene = 0x262C4C;                   /* the scene; its view at +0x34 while +0x5C */
constexpr DWORD rva_view_invalidate_thunk = 0x1BB8;     /* CViewPort::Invalidate(const GRECT*), ret 4 */
constexpr DWORD rva_view_invalidate = 0x5AE10;
constexpr int view_buffers[] = { 0xC8, 0xD0, 0xD4, 0xD8 };   /* the view's world buffers and its scratch */

/* the scene's view (CViewPort), none between scenes */
BYTE* view_now()
{
    BYTE* scn = *reinterpret_cast<BYTE**>(reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr)) + rva_scene);

    return scn && *reinterpret_cast<int*>(scn + 0x5C) ? *reinterpret_cast<BYTE**>(scn + 0x34) : nullptr;
}

/* the world's whole view (its next paint draws every cell) and every window (game thread, between frames) */
void repaint_now()
{
    BYTE* exe = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));
    BYTE* view = view_now();

    if (view && poqhd_jump_target(exe + rva_view_invalidate_thunk) == exe + rva_view_invalidate)
        reinterpret_cast<void(TC*)(BYTE*, const void*)>(exe + rva_view_invalidate_thunk)(view, nullptr);

    ui::repaint();
    poqhd_log("draw: the world%s and the windows drawn again\n", view ? "" : " (none)");
}

}
void draw::repaint()
{
    g_repaint.store(true);
}
/* ---- DirectDraw ---- */

extern "C" void draw_surface_made(SURFACE* s)
{
    s->gpu = buf_new(s->width, s->height, no_pic, nullptr);

    if (s->gpu)
        g_buf[s->gpu].surface = s;
}

extern "C" void draw_surface_gone(SURFACE* s)
{
    buf_free(s->gpu);
    s->gpu = 0;
}

static Rect16 rect16(const RECT* r)
{
    return { static_cast<i16>(r->left), static_cast<i16>(r->top), static_cast<i16>(r->right), static_cast<i16>(r->bottom) };
}

extern "C" void draw_blt(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s, BOOL keyed)
{
    if (gfx3d::inside() || !dst->gpu || !src || !src->gpu)
        return;

    Rect16 c = meet(Rect16{ 0, 0, static_cast<i16>(dst->width), static_cast<i16>(dst->height) }, d->left, d->top,
        d->right - d->left, d->bottom - d->top);

    if (c.empty())
        return;

    int sw = s->right - s->left, sh = s->bottom - s->top;

    if (sw == d->right - d->left && sh == d->bottom - d->top)
    {
        auto* op = put<OpDraw>(Kind::draw, dst->gpu);

        if (!op)
            return;

        op->src = src->gpu;
        op->pic = no_pic;
        op->cover = keyed ? Cover::key : Cover::all;
        op->dx = static_cast<i16>(d->left - s->left);
        op->dy = static_cast<i16>(d->top - s->top);
        op->clip = meet(c, op->dx + s->left, op->dy + s->top, sw, sh);
        op->table = 0xFFFF;
        return;
    }

    auto* op = put<OpStretch>(Kind::stretch, dst->gpu);

    if (!op)
        return;

    op->src = src->gpu;
    op->pic = no_pic;
    op->cover = keyed ? Cover::key : Cover::all;
    op->colour = Colour::source;
    op->blend = Blend::replace;
    op->light = Light::none;
    op->table = 0xFFFF;
    op->from = rect16(s);
    op->to = rect16(d);
    op->clip = c;
}

extern "C" void draw_fill(SURFACE* dst, const RECT* d, DWORD colour)
{
    if (gfx3d::inside() || !dst->gpu)
        return;

    /* a 32-bit surface's colour as 565 */
    u16 c = dst->bpp == 16 ? static_cast<u16>(colour)
                           : static_cast<u16>(((colour >> 19) & 31) << 11 | ((colour >> 10) & 63) << 5 | ((colour >> 3) & 31));

    if (auto* op = put<OpFill>(Kind::fill, dst->gpu))
    {
        op->colour = c;
        op->r = meet(Rect16{ 0, 0, static_cast<i16>(dst->width), static_cast<i16>(dst->height) }, d->left, d->top,
            d->right - d->left, d->bottom - d->top);
    }
}

extern "C" void draw_frame(SURFACE* src, const RECT* s)
{
    if (!src->gpu)
        return;

    if (g_repaint.exchange(false))
        repaint_now();

    /* the world's buffers the game draws again when asked */
    if (BYTE* view = view_now())
        for (int at : view_buffers)
            remade(*reinterpret_cast<BYTE**>(view + at));

    if (auto* op = put<OpPresent>(Kind::present, src->gpu))
    {
        op->r = meet(Rect16{ 0, 0, static_cast<i16>(src->width), static_cast<i16>(src->height) }, s->left, s->top, s->right - s->left,
            s->bottom - s->top);
        op->over = ui::frame();

        static POQHD_PARTICLE parts[POQHD_MAX_PARTICLES];
        int n = poqhd_weather_frame(parts, POQHD_MAX_PARTICLES);

        if (void* p = n > 0 ? blob_new(n * sizeof(POQHD_PARTICLE), &op->weather) : nullptr)
        {
            std::memcpy(p, parts, n * sizeof(POQHD_PARTICLE));
            op->weather_n = n;
        }
    }

#ifdef POQHD_DEV
    check_all();
#endif
    pictures::collect();
    flush();
}

extern "C" void draw_shot(BYTE* dbuf, const RECT* r, DWORD hash, int scale, const char* png)
{
    Buf b = dst_of(dbuf);
    Blob path = 0;
    size_t n = std::strlen(png) + 1;

    if (!b)
        return;

    if (void* p = blob_new(n, &path))
        std::memcpy(p, png, n);
    else
        return;

    if (auto* op = put<OpShot>(Kind::shot, b))
    {
        op->r = rect16(r);
        op->hash = hash;
        op->scale = static_cast<u8>(scale);
        op->path = path;
        flush();
    }
    else
        blob_free(path);
}

extern "C" void draw_pull(BYTE* dbuf)
{
    pull(dbuf);
}

/* ---- the drawing core started ---- */

extern "C" BOOL draw_init()
{
    if (!gfx3d::init())
    {
        poqhd_log("draw: Gfx3D.dll not as expected, the drawing is not followed\n");
        return FALSE;
    }

    pictures::init();
    follow::init();
    light::init();
    text::init();
    ui::init();
    return TRUE;
}
