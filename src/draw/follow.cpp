/*
 * Following the game's drawing (follow.hpp).
 *
 * Every Gfx3D function that writes pixels is taken over at its thunk; the
 * outermost call is the one followed (Rectangle's Clears, CDD::Paint's
 * BltFast are inside theirs). DirectDraw's blits and fills come from
 * src/ddraw when they are not inside one. The light painters and text are
 * followed in light.cpp and text.cpp.
 */
#include "draw/follow.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "dev/dev.hpp"
#include "draw/draw.hpp"
#include "draw/pictures.hpp"
#include "game/weather.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <set>
#include <unordered_map>
#include <vector>

namespace draw::follow
{

namespace
{

/* ---- the GPU buffers (game thread) ---- */

struct Info
{
    BYTE* obj = nullptr;                    /* an SBMP's */
    ddraw::Surface* surface = nullptr;      /* or a DirectDraw surface's */
    int w = 0, h = 0;
    bool live = false;
    float scale = 1;                        /* relative to the world's (OpHold, as the next two) */
    Density density = Density::whole;
    bool remade = false;                    /* what it holds the game makes again */
    u32 pulled = 0;                         /* changes(b) when its pixels were last read back (pull) */
};

std::array<Info, max_buffers> g_buf;

/* a game buffer's pixels (16 bits) */
struct Pixels
{
    BYTE* px = nullptr;         /* nullptr: none */
    int pitch = 0;

    u16* row(int y) const { return reinterpret_cast<u16*>(px + static_cast<std::ptrdiff_t>(y) * pitch); }
};

Pixels pixels_of(const ddraw::Surface* s)
{
    return s && s->depth == 16 ? Pixels{ s->pixels, s->pitch } : Pixels{};
}

Pixels pixels_of(const BYTE* sbmp)
{
    return sbmp && sbmp[gfx3d::bpp] == 16 ? Pixels{ at<BYTE*>(sbmp, gfx3d::pixels), at<int>(sbmp, gfx3d::pitch) } : Pixels{};
}

Pixels pixels_of(const Info& f)
{
    return f.surface ? pixels_of(f.surface) : pixels_of(f.obj);
}

std::vector<Buf> g_free;
int g_next = 1;

Buf buf_new(int w, int h, Pic pic, BYTE* obj)
{
    if (w <= 0 || h <= 0)
        return 0;

    if (w > max_side || h > max_side)
    {
        log_line("draw: a buffer of {}x{} is too large: not drawn", w, h);
        return 0;
    }

    if (g_free.empty())
    {
        if (g_next == max_buffers)
        {
            log_line("draw: more than {} buffers", max_buffers - 1);
            return 0;
        }

        g_free.push_back(static_cast<Buf>(g_next++));
    }

    Buf b = g_free.back();

    g_free.pop_back();
    g_buf[b] = { .obj = obj, .w = w, .h = h, .live = true };

    auto* op = put<OpCreate>(Kind::create, b);

    op->w = static_cast<i16>(w);
    op->h_ = static_cast<i16>(h);
    op->pic = pic;

    if (pic != no_pic)
        uses(pic);

    return b;
}

void buf_free(Buf b)
{
    if (!b || !g_buf[b].live)
        return;

    put<OpRelease>(Kind::release, b);
    route(b, 0);
    g_buf[b].live = false;
    g_free.push_back(b);
}

/* ---- the game's SBMPs drawn into, or made blank (CreateSbmp) ---- */

struct Obj
{
    Buf buf = 0;
    bool blank = false;     /* made without pixels (CreateSbmp): black, as its memory is */
};

std::unordered_map<BYTE*, Obj> g_obj;

Obj* obj_find(BYTE* p)
{
    auto found = g_obj.find(p);

    return found == g_obj.end() ? nullptr : &found->second;
}

/* what it shows is made anew */
void obj_reset(Obj& o, bool blank)
{
    buf_free(o.buf);
    o = { .blank = blank };
}
/* ---- the classes ---- */

enum class Cls : u8
{
    other,
    cdd,
    sbmp,
    rtbmp,
};

/* by its vtable; the game's subclasses (its own CDD) by DBUF::WhoAmI: CDD 0, SBMP 4 */
Cls cls_of(BYTE* o)
{
    constexpr int who_am_i = 0x34 / 4;
    static std::unordered_map<void*, Cls> seen;
    void* v = gfx3d::vtbl(o);

    if (v == gfx3d::g_class.rtbmp)
        return Cls::rtbmp;

    if (v == gfx3d::g_class.sbmp)
        return Cls::sbmp;

    if (v == gfx3d::g_class.cdd)
        return Cls::cdd;

    if (auto known = seen.find(v); known != seen.end())
        return known->second;

    int who = call_virtual<int>(o, who_am_i);
    Cls c = who == 0 ? Cls::cdd : who == 4 ? Cls::sbmp : Cls::other;

    log_line("draw: class with vtable {} is {}", v, c == Cls::cdd ? "a CDD" : c == Cls::sbmp ? "an SBMP" : "not known");
    seen[v] = c;
    return c;
}

ddraw::Surface* surface_of(BYTE* cdd)
{
    return ddraw::surface_of(at<void*>(cdd, gfx3d::cdd_surface));
}

/* a CDD's GPU buffer, or an SBMP's if it has one; 0: none */
Buf buf_of(BYTE* dbuf)
{
    if (cls_of(dbuf) == Cls::cdd)
    {
        ddraw::Surface* s = surface_of(dbuf);

        return s ? s->gpu : 0;
    }

    Obj* o = obj_find(dbuf);

    return o ? o->buf : 0;
}

/* what a paint reads: a GPU buffer, or a picture */
struct Source
{
    Buf buf;
    Pic pic;
    int w, h;
};

bool source_of(BYTE* paper, Source* s);

/* ---- development: what is not followed ---- */

/* a call of the game's, logged once from each place (what it reaches, how) */
void noted(const char* what, BYTE* dbuf, void* caller, const char* how)
{
    if constexpr (!dev_build)
        return;

    static std::set<void*> seen;

    if (seen.insert(caller).second)
        log_line("draw: {} {} ({}x{}) {}, from {}", what, static_cast<void*>(dbuf), dbuf ? gfx3d::width(dbuf) : 0,
            dbuf ? gfx3d::height(dbuf) : 0, how, dev::place_of(caller));
}

/* a write into a buffer that is not followed */
void unfollowed(const char* what, BYTE* dbuf, void* caller)
{
    noted(what, dbuf, caller, "not followed");
}

/* paint flags not followed, logged once */
void not_yet(const char* cls, DWORD flags, BYTE* src)
{
    if constexpr (!dev_build)
        return;

    static std::set<std::pair<std::string_view, DWORD>> seen;

    if (seen.emplace(cls, flags).second)
        log_line("draw: {} paint flags {:X} ({}x{}) not followed yet", cls, flags, gfx3d::width(src), gfx3d::height(src));
}

/* ---- pixels the game reads (docs/architecture.md, 9) ---- */

/*
 * dbuf's pixels as the GPU drew them, reduced to its size, put in the game's
 * buffer: before the game reads them (GetPixel, a thumbnail written, the
 * weather's colours). Nothing where the game draws itself, or for a buffer
 * not drawn into (a picture's pixels are its own); a buffer read again
 * unchanged is not read back again.
 */
void pull(BYTE* dbuf)
{
    Buf b = game_draws || !dbuf ? 0 : buf_of(dbuf);
    Info& f = g_buf[b];
    Pixels to = b && f.live ? pixels_of(f) : Pixels{};

    if (!to.px || f.pulled == changes(b))
        return;

    auto* op = put<OpPull>(Kind::pull, b);
    Blob blob = blob_new(static_cast<size_t>(f.w) * f.h * sizeof(u16));

    op->w = static_cast<i16>(f.w);
    op->h_ = static_cast<i16>(f.h);
    op->key = static_cast<u16>(at<int>(dbuf, gfx3d::trans));
    op->pixels = blob;

    u32 seq = seq_now();

    flush();

    /* executed within a frame or two: not waited for past that (its blob not freed: it may still be filled) */
    if (!wait_done(seq, std::chrono::seconds(2)))
    {
        log_line("draw: buffer {} ({}x{}) not read back in time", b, f.w, f.h);
        return;
    }

    auto* from = reinterpret_cast<const u16*>(blob);

    for (int y = 0; y < f.h; y++)
        std::copy_n(from + static_cast<size_t>(y) * f.w, f.w, to.row(y));

    blob_free(blob);
    f.pulled = changes(b);
}

/* the game reads a buffer's or a picture's pixels: they are put there first */
void reads(const char* what, BYTE* dbuf, void* caller)
{
    noted(what, dbuf, caller, buf_of(dbuf) ? "read, a buffer drawn into" : "read, a picture");
    pull(dbuf);
}

/* ---- colour tables ---- */

constexpr int max_tables = 1024;
constexpr u16 table_fade = max_tables - 2;     /* the fade's two tables (fade_tables) */

struct Table
{
    const u16* lut;
    bool dirty;
    std::array<float, 12> m;        /* its fit, as sent */
};

std::vector<Table> g_tables;

/*
 * out = m * (r, g, b, 1), the channels 0..1: least squares over the table.
 * It has every colour once, so its channels are independent: each slope is
 * the channel's covariance with out over its variance. *off: the largest
 * difference, in 565 steps of green.
 */
std::array<float, 12> table_fit(const u16* lut, double* off)
{
    using Colour3 = std::array<double, 3>;

    constexpr int colours = 65536;
    auto channels = [](int c) { return Colour3{ (c >> 11) / 31.0, (c >> 5 & 63) / 63.0, (c & 31) / 31.0 }; };
    Colour3 mean_out = {}, variance = {};
    std::array<Colour3, 3> covariance = {};
    std::array<float, 12> m;

    for (int c = 0; c < colours; c++)
    {
        Colour3 in = channels(c), out = channels(lut[c]);

        for (int i = 0; i < 3; i++)
        {
            double d = in[i] - 0.5;     /* (the mean of each channel) */

            variance[i] += d * d;
            mean_out[i] += out[i] / colours;

            for (int k = 0; k < 3; k++)
                covariance[k][i] += d * out[k];
        }
    }

    for (int k = 0; k < 3; k++)
    {
        double at_zero = mean_out[k];

        for (int i = 0; i < 3; i++)
        {
            double slope = covariance[k][i] / variance[i];

            m[k * 4 + i] = static_cast<float>(slope);
            at_zero -= slope * 0.5;
        }

        m[k * 4 + 3] = static_cast<float>(at_zero);
    }

    *off = 0;

    for (int c = 0; dev_build && c < colours; c++)
    {
        Colour3 in = channels(c);
        double g = m[4] * in[0] + m[5] * in[1] + m[6] * in[2] + m[7];

        *off = std::max(*off, std::fabs(std::clamp(g, 0.0, 1.0) - channels(lut[c])[1]) * 63);
    }

    return m;
}

void table_send(u16 id)
{
    Table& t = g_tables[id];
    auto* op = put<OpTable>(Kind::table, 0);
    double off;

    t.dirty = false;
    t.m = table_fit(t.lut, &off);
    op->id = id;
    std::ranges::copy(t.m, op->m);

    if (off > 2.5)
        log_line("draw: colour table {} is not a tint ({:.1f} steps off)", static_cast<const void*>(t.lut), off);
}

/* a colour table of the game (a CPixelShade's 64K table) as an OpTable's id; no_table: none */
u16 table_of(const u16* lut)
{
    if (!lut)
        return no_table;

    auto t = std::ranges::find(g_tables, lut, &Table::lut);

    if (t == g_tables.end())
    {
        if (g_tables.size() == table_fade)
            return no_table;

        t = g_tables.insert(t, { lut, true, {} });
    }

    auto id = static_cast<u16>(t - g_tables.begin());

    if (t->dirty)
        table_send(id);

    return id;
}

/* a CPixelShade's table i */
const u16* shade_lut(BYTE* shade, int i)
{
    return at<const u16*>(shade, 0x14 + 4 * i);
}

/* ---- how a paint draws: Gfx3D's flags (analysis/gfx3d_primitives.md) ---- */

/* a pixel shade table of the source: the CPixelShade at +0x18, its index in the field index_at */
u16 shade_table(BYTE* src, int index_at)
{
    BYTE* shade = at<BYTE*>(src, gfx3d::shade_obj);
    int i = at<int>(src, index_at);

    return shade && i >= 0 && i < 256 ? table_of(shade_lut(shade, i)) : no_table;
}

/* a paint at one of 16 levels */
u8 level16_of(BYTE* src)
{
    return static_cast<u8>(std::clamp(at<int>(src, gfx3d::level16), 0, 16));
}

Cover alpha_cover(BYTE* rtbmp)
{
    return at<void*>(rtbmp, gfx3d::alpha_data) ? Cover::alpha : Cover::key;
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
        m->c1 = static_cast<u16>(at<int>(src, gfx3d::fill_c1));
        return true;

    case 0x11:
        m->cover = Cover::all;
        m->colour = Colour::two;
        m->c0 = static_cast<u16>(at<int>(src, gfx3d::fill_c0));
        m->c1 = static_cast<u16>(at<int>(src, gfx3d::fill_c1));
        return true;

    case 0x12:
        /* the silhouette with its edge pixels softened: on the GPU the silhouette, smooth */
        m->colour = Colour::solid;
        m->c1 = static_cast<u16>(at<int>(src, gfx3d::fill_c1));
        return true;

    case 0x80:
        m->blend = Blend::half;
        return true;

    case 0x280:
        m->blend = Blend::level;
        m->level = level16_of(src);
        return true;

    case 0x500:
    {
        /* T[n - i][dst] + T[i][src] (n: the shade's +0xC): both tables' matrices, summed on the GPU */
        BYTE* shade = at<BYTE*>(src, gfx3d::shade_obj);
        int i = at<int>(src, gfx3d::shade_idx);

        if (!shade)
            return false;

        if (i == -3)
            return true;

        int n = at<int>(shade, 0xC);

        if (i < 0 || n - i < 0 || n >= 256)
            return false;

        m->blend = Blend::shade;

        if (g_fade_level >= 0)
            return fade_tables(shade, n, m);

        m->table = shade_table(src, gfx3d::shade_idx);
        m->c0 = table_of(shade_lut(shade, n - i));
        return m->table != no_table && m->c0 != no_table;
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
        m->level = static_cast<u8>(std::clamp(at<int>(src, gfx3d::rt_level), 0, 28));
        return true;

    case 0x20:
        m->colour = Colour::grey;
        return true;

    case 0x40:
        m->colour = Colour::mask;
        m->c1 = static_cast<u16>(at<int>(src, gfx3d::rt_mask));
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
        m->c1 = static_cast<u16>(at<int>(src, gfx3d::rt_mask));
        m->blend = Blend::half;
        return true;

    case 0x100:
        m->cover = alpha_cover(src);
        return true;

    case 0x140:
        /* an item dragged where it cannot go: the cursor's icon through the mask */
        m->cover = alpha_cover(src);
        m->colour = Colour::mask;
        m->c1 = static_cast<u16>(at<int>(src, gfx3d::rt_mask));
        return true;

    case 0x280:
        m->blend = Blend::level;
        m->level = level16_of(src);
        return true;

    case 0x300:
        m->cover = alpha_cover(src);
        m->blend = Blend::level;
        m->level = level16_of(src);
        return true;

    case 0x408:
    {
        int i = at<int>(src, gfx3d::rt_level);

        if (i == -3)
            return true;

        if (i == -2)
            return mode_rtbmp(src, 8, m);

        m->colour = Colour::table;
        m->table = shade_table(src, gfx3d::rt_level);
        return m->table != no_table;
    }

    case 0x488:
        m->colour = Colour::table;
        m->table = shade_table(src, gfx3d::rt_level);
        m->blend = Blend::half;
        return m->table != no_table;

    default:
        not_yet("RTBMP", flags, src);
        return false;
    }
}

/* ---- a paint ---- */

/* s (its top left at dx, dy) drawn into d within clip, as m has it */
void put_draw(Buf d, const Source& s, const Mode& m, int dx, int dy, Rect16 clip)
{
    auto* op = put<OpDraw>(Kind::draw, d);

    op->src = s.buf;
    op->pic = s.buf ? no_pic : s.pic;
    op->mode = m;
    op->dx = static_cast<i16>(dx);
    op->dy = static_cast<i16>(dy);
    op->clip = clip;

    if (!s.buf)
        uses(s.pic);
}

/* from of s drawn over to of d within clip, as m has it (unlit) */
void put_stretch(Buf d, const Source& s, const Mode& m, Rect16 from, Rect16 to, Rect16 clip)
{
    auto* op = put<OpStretch>(Kind::stretch, d);

    op->src = s.buf;
    op->pic = s.buf ? no_pic : s.pic;
    op->mode = m;
    op->from = from;
    op->to = to;
    op->clip = clip;

    if (!s.buf)
        uses(s.pic);
}

/* a paint, followed if follow (the outermost call); true: it draws anything */
bool paint(BYTE* src, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip, u8 flip, bool follow)
{
    if (!src || !dst)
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
    if (!src || !dst || dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0)
        return false;

    Rect16 c = meet(clip_of(dst, clip), x, y, dw, dh);

    if (c.empty() || sx + sw <= 0 || sy + sh <= 0 || sx >= gfx3d::width(src) || sy >= gfx3d::height(src))
        return false;

    Buf d = follow ? dst_of(dst) : 0;
    Source s;

    if (!d || !source_of(src, &s))
        return true;

    /*
     * A buffer's 0 keyed, 1 opaque, nothing for the others. An RTBMP's as its
     * Paint has them, 0 and 1 both keyed (its RLE copy): Gfx3D's StretchPaint
     * draws only 0x100 of the others, nothing for those the effects and the
     * text's icons ask for (drawn, a correction).
     */
    Mode m;
    bool rtbmp = cls_of(src) == Cls::rtbmp;

    if (rtbmp ? !mode_rtbmp(src, flags, &m) : flags > 1)
        return true;

    if (!rtbmp && flags == 1)
        m.cover = Cover::all;

    /* with its alpha channel: the entry of the part shown, with the alpha it has */
    if (m.cover == Cover::alpha)
    {
        int cx = std::max(sx, 0), cy = std::max(sy, 0);

        s.pic = pictures::of_alpha(s.pic, src, cx, cy, std::min(sx + sw, s.w) - cx, std::min(sy + sh, s.h) - cy);
        sx -= cx;
        sy -= cy;

        if (s.pic == no_pic)
        {
            not_yet("RTBMP", 0x100 | 0x4000000, src);
            return true;
        }
    }

    put_stretch(d, s, m, { static_cast<i16>(sx), static_cast<i16>(sy), static_cast<i16>(sx + sw), static_cast<i16>(sy + sh) },
        { static_cast<i16>(x), static_cast<i16>(y), static_cast<i16>(x + dw), static_cast<i16>(y + dh) }, c);
    return true;
}

void fill(Buf d, Rect16 r, u16 colour)
{
    if (!d || r.empty())
        return;

    /* beside the last one: one rectangle (what has not been seen of the map is black square by square, 2000 of them) */
    if (auto* was = reinterpret_cast<OpFill*>(last(Kind::fill, d)); was && was->colour == colour)
    {
        const Rect16& a = was->r;
        bool row = a.y0 == r.y0 && a.y1 == r.y1 && r.x0 <= a.x1 && a.x0 <= r.x1;
        bool column = a.x0 == r.x0 && a.x1 == r.x1 && r.y0 <= a.y1 && a.y0 <= r.y1;

        if (row || column)
        {
            was->r = unite(a, r);
            return;
        }
    }

    auto* op = put<OpFill>(Kind::fill, d);

    op->colour = colour;
    op->r = r;
}

void dim(Buf d, Rect16 r, DimKind kind, u8 level, u16 table)
{
    if (!d || r.empty())
        return;

    auto* op = put<OpDim>(Kind::dim, d);

    op->dim = kind;
    op->level = level;
    op->table = table;
    op->r = r;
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
    Buf d;
    u16 colour;
    Rect16 clip;
    std::vector<Run> run = {};

    void add(int x, int y, int len)
    {
        if (y < clip.y0 || y >= clip.y1)
            return;

        int x0 = std::max(x, static_cast<int>(clip.x0)), x1 = std::min(x + len, static_cast<int>(clip.x1));

        if (x1 <= x0)
            return;

        if (!run.empty() && run.back().y == y && run.back().x + run.back().n == x0)
            run.back().n = static_cast<i16>(run.back().n + x1 - x0);
        else
            run.push_back({ static_cast<i16>(x0), static_cast<i16>(y), static_cast<i16>(x1 - x0) });
    }

    void send() const
    {
        if (run.empty() || !d)
            return;

        auto* op = put<OpPixels>(Kind::pixels, d, sizeof(Run) * run.size());

        op->colour = colour;
        op->n = static_cast<u16>(run.size());
        op->clip = clip;
        std::ranges::copy(run, reinterpret_cast<Run*>(op + 1));
    }
};

/* ---- the game's colour tables made again ---- */

using MakeTable = void __thiscall(BYTE* self, int i, u16* table);
MakeTable* g_make_565;

void __thiscall make_565(BYTE* self, int i, u16* table)
{
    g_make_565(self, i, table);

    if (auto t = std::ranges::find(g_tables, table, &Table::lut); t != g_tables.end())
        t->dirty = true;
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
constexpr DWORD fade_thunk = 0x7509, fade_target = 0xA6770;

using Fade = int __thiscall(BYTE* self, BYTE* dst);
Fade* g_fade;

int __thiscall fade(BYTE* self, BYTE* dst)
{
    int& counter = at<int>(self, 0x08);
    int mode = at<int>(self, 0x14), was = counter;

    remade(at<BYTE*>(self));
    remade(at<BYTE*>(self, 4));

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
    auto* op = put<OpTable>(Kind::table, 0);

    op->id = id;

    for (size_t k = 0; k < std::size(op->m); k++)
        op->m[k] = std::lerp(g_tables[a].m[k], g_tables[b].m[k], f);
}

bool fade_tables(BYTE* shade, int n, Mode* m)
{
    float l = std::clamp(g_fade_level, 0.0f, static_cast<float>(n));
    int lo = std::min(static_cast<int>(l), n), hi = std::min(lo + 1, n);
    auto level = [&](int k) { return table_of(shade_lut(shade, k)); };
    u16 a = level(lo), b = level(hi), na = level(n - lo), nb = level(n - hi);

    if (a == no_table || b == no_table || na == no_table || nb == no_table)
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
constexpr DWORD effect_thunk = 0x435E, effect_target = 0x3D500;

using EffectDraw = int __thiscall(BYTE* self, BYTE* dst);
EffectDraw* g_effect_draw;

int __thiscall effect_draw(BYTE* self, BYTE* dst)
{
    g_in_effect = g_config.effect_glow;

    int r = g_effect_draw(self, dst);

    g_in_effect = false;
    return r;
}

/* ---- the hooks on Gfx3D ---- */

using PaintLong = int __thiscall(BYTE*, BYTE*, int, int, int, int, int, int, DWORD, const int*);
using PaintShort = int __thiscall(BYTE*, BYTE*, int, int, DWORD, const int*);
using PaintNoClip = int __thiscall(BYTE*, BYTE*, int, int, DWORD);
using PaintInverse = int __thiscall(BYTE*, BYTE*, int, int, int, int, int, int, DWORD, int, const int*);
using PaintStretch = int __thiscall(BYTE*, BYTE*, int, int, int, int, int, int, DWORD, int, int, const int*);
using PaintRotate = int __thiscall(BYTE*, BYTE*, int, int, float, float, const int*);
using Clear5 = void __thiscall(BYTE*, int, int, int, int, int);
using SetPixel3 = void __thiscall(BYTE*, int, int, int);
using Line6 = void __thiscall(BYTE*, int, int, int, int, int, const int*);
using Decline5 = void __thiscall(BYTE*, int, int, int, int, int);
using Decline4 = void __thiscall(BYTE*, int, int, int, int);
using Flat3 = void __thiscall(BYTE*, int, int, u8*);
using Flat8 = void __thiscall(BYTE*, int, int, int, int, int, int, u8*, const int*);
using Build = int __thiscall(BYTE*, void*);
using Dtor = void __thiscall(BYTE*);
using Prepare = void* __thiscall(BYTE*, void*);
using Plain = int __thiscall(BYTE*);
using GetPixel = int __thiscall(BYTE*, int, int);
using SaveX = long __thiscall(BYTE*, const char*);
using CreateSbmp = BYTE* __cdecl(int, int);

PaintLong* g_dbuf_paint;
PaintLong* g_sbmp_paint_long;
PaintLong* g_rtbmp_paint_long;
PaintLong* g_cdd_paint;
PaintShort* g_sbmp_paint;
PaintShort* g_rtbmp_paint;
PaintNoClip* g_sbmp_noclip;
PaintNoClip* g_rtbmp_noclip;
PaintInverse* g_rtbmp_inverse;
PaintStretch* g_dbuf_stretch;
PaintStretch* g_rtbmp_stretch;
PaintRotate* g_rtbmp_rotate;
Clear5* g_clear;
Clear5* g_fast_clear;
SetPixel3* g_set_pixel;
Line6* g_line;
Decline5* g_decline;
Decline4* g_decline_fast;
Decline4* g_decline_shade;
Flat3* g_flat3232;
Flat8* g_flat;
Build* g_sbmp_build;
Build* g_rtbmp_build;
Build* g_dbuf_build;
Dtor* g_sbmp_dtor;
Dtor* g_rtbmp_dtor;
gfx3d::Delete* g_sbmp_delete;
gfx3d::Delete* g_rtbmp_delete;
#ifdef POQHD_DEV
Prepare* g_cdd_prepare;
Prepare* g_sbmp_prepare;
#endif
Plain* g_to555;
Plain* g_to565;
GetPixel* g_get_pixel;
SaveX* g_save_dbuf;
SaveX* g_save_sbmp;
CreateSbmp* g_create_sbmp;

/*
 * Each paint: followed if it is the outermost call, the game's own carried out
 * where the game draws; its result, 1 if it draws anything, either way.
 */

/* a part of a buffer or picture: DBUF, SBMP, RTBMP, CDD */
template <PaintLong** original>
int __thiscall paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, sx, sy, flags, clip, 0, in.outermost());

    return result(drawn, [&] { return (*original)(self, dst, x, y, w, h, sx, sy, flags, clip); }, __builtin_return_address(0));
}

/* all of a picture: SBMP, RTBMP */
template <PaintShort** original>
int __thiscall paint_short(BYTE* self, BYTE* dst, int x, int y, DWORD flags, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, gfx3d::width(self), gfx3d::height(self), 0, 0, flags, clip, 0, in.outermost());

    return result(drawn, [&] { return (*original)(self, dst, x, y, flags, clip); }, __builtin_return_address(0));
}

template <PaintNoClip** original>
int __thiscall paint_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, gfx3d::width(self), gfx3d::height(self), 0, 0, flags, nullptr, 0, in.outermost());

    return result(drawn, [&] { return (*original)(self, dst, x, y, flags); }, __builtin_return_address(0));
}

/* direction 1: mirrored left to right, 2: top to bottom (the mirrored axis' source offset unused) */
int __thiscall rtbmp_inverse(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, int dir, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = paint(self, dst, x, y, w, h, dir == 1 ? 0 : sx, dir == 2 ? 0 : sy, flags, clip,
        dir == 1 ? flip_x : dir == 2 ? flip_y : 0, in.outermost());

    return result(drawn, [&] { return g_rtbmp_inverse(self, dst, x, y, w, h, sx, sy, flags, dir, clip); }, __builtin_return_address(0));
}

/* DBUF, RTBMP */
template <PaintStretch** original>
int __thiscall paint_stretch(BYTE* self, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy, DWORD flags, int sw, int sh, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = stretch(self, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip, in.outermost());

    return result(drawn, [&] { return (*original)(self, dst, x, y, dw, dh, sx, sy, flags, sw, sh, clip); }, __builtin_return_address(0));
}

/* not reached (analysis/paint_modes_used.md): logged, nothing drawn */
int __thiscall rtbmp_rotate(BYTE* self, BYTE* dst, int x, int y, float a, float b, const int* clip)
{
    gfx3d::Inside in;
    bool drawn = false;

    if (in.outermost())
        not_yet("RTBMP rotate", 0, self);

    return result(drawn, [&] { return g_rtbmp_rotate(self, dst, x, y, a, b, clip); }, __builtin_return_address(0));
}

void __thiscall clear(BYTE* self, int c, int x, int y, int w, int h)
{
    gfx3d::Inside in;

    if (in.outermost())
        fill(dst_of(self), meet(clip_of(self, nullptr), x, y, w, h), static_cast<u16>(c));

    reference([&] { g_clear(self, c, x, y, w, h); });
}

/* the colour stored as a pair of pixels, low word first: the low word (a caller passing one colour gets it everywhere) */
void __thiscall fast_clear(BYTE* self, int c, int x, int y, int w, int h)
{
    gfx3d::Inside in;

    if (in.outermost())
        fill(dst_of(self), meet(clip_of(self, nullptr), x, y, w, h), static_cast<u16>(c));

    reference([&] { g_fast_clear(self, c, x, y, w, h); });
}

void __thiscall set_pixel(BYTE* self, int c, int x, int y)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        Runs r = { dst_of(self), static_cast<u16>(c), clip_of(self, nullptr) };

        r.add(x, y, 1);
        r.send();
    }

    reference([&] { g_set_pixel(self, c, x, y); });
}

void __thiscall line(BYTE* self, int c, int x1, int y1, int x2, int y2, const int* clip)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        Runs r = { dst_of(self), static_cast<u16>(c), clip_of(self, clip) };

        /* Bresenham, the pixels of a row as one run; a line outside the clip draws nothing */
        int dx = std::abs(x2 - x1), dy = -std::abs(y2 - y1);
        int ix = x1 < x2 ? 1 : -1, iy = y1 < y2 ? 1 : -1;
        int e = dx + dy, x = x1, y = y1;
        Rect16 box = meet(r.clip, std::min(x1, x2), std::min(y1, y2), dx + 1, 1 - dy);

        for (int n = box.empty() ? 0 : std::max(dx, -dy) + 1; n > 0; n--)
        {
            r.add(x, y, 1);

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

        r.send();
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

void __thiscall decline(BYTE* self, int x, int y, int w, int h, int level)
{
    gfx3d::Inside in;

    if (in.outermost())
        decline_op(self, x, y, w, h, level);

    reference([&] { g_decline(self, x, y, w, h, level); });
}

/* its width 0x400 before clipping */
void __thiscall decline_fast(BYTE* self, int x, int y, int h, int level)
{
    gfx3d::Inside in;

    if (in.outermost())
        decline_op(self, x, y, 0x400, h, level);

    reference([&] { g_decline_fast(self, x, y, h, level); });
}

/* through the table at +0x18 / +0x38: -3 nothing, -2 black, no shade object nothing */
void __thiscall decline_shade(BYTE* self, int x, int y, int w, int h)
{
    gfx3d::Inside in;

    if (in.outermost())
    {
        Buf d = dst_of(self);
        Rect16 r = meet(clip_of(self, nullptr), x, y, w, h);
        int i = at<int>(self, gfx3d::rt_level);

        if (i == -2)
            fill(d, r, 0);
        else if (i != -3 && at<BYTE*>(self, gfx3d::shade_obj))
        {
            u16 t = shade_table(self, gfx3d::rt_level);

            if (t != no_table)
                dim(d, r, DimKind::table, 0, t);
        }
    }

    reference([&] { g_decline_shade(self, x, y, w, h); });
}

void __thiscall flat3232(BYTE* self, int x, int y, u8* map)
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
void __thiscall flat(BYTE* self, int x, int y, int sx, int sy, int mw, int mh, u8* map, const int* clip)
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

/* a picture object made, or made again, from data: what it showed before is gone */
int __thiscall sbmp_build(BYTE* self, void* data)
{
    gfx3d::Inside in;
    int r = g_sbmp_build(self, data);

    if (in.outermost())
    {
        pictures::forget(self);

        if (Obj* o = obj_find(self))
            obj_reset(*o, false);
    }

    return r;
}

int __thiscall rtbmp_build(BYTE* self, void* data)
{
    pictures::forget(self);
    return g_rtbmp_build(self, data);
}

int __thiscall dbuf_build(BYTE* self, void* data)
{
    gfx3d::Inside in;

    if (in.outermost())
        unfollowed("DBUF::Build", self, __builtin_return_address(0));

    return g_dbuf_build(self, data);
}

/* a picture object gone: its address is the next one's */
void gone(BYTE* self)
{
    pictures::forget(self);

    if (auto o = g_obj.find(self); o != g_obj.end())
    {
        buf_free(o->second.buf);
        g_obj.erase(o);
    }
}

template <Dtor** original>
void __thiscall destroyed(BYTE* self)
{
    gone(self);
    (*original)(self);
}

template <gfx3d::Delete** original>
void* __thiscall deleted(BYTE* self, unsigned flags)
{
    gone(self);
    return (*original)(self, flags);
}

BYTE* __cdecl create_sbmp(int w, int h)
{
    BYTE* p = g_create_sbmp(w, h);

    if (p)
    {
        pictures::forget(p);
        obj_reset(g_obj[p], true);
    }

    return p;
}

/* reads: the buffer's pixels as the GPU drew them first */
int __thiscall get_pixel(BYTE* self, int x, int y)
{
    gfx3d::Inside in;

    if (in.outermost())
        reads("GetPixel", self, __builtin_return_address(0));

    return g_get_pixel(self, x, y);
}

long __thiscall save_dbuf(BYTE* self, const char* name)
{
    gfx3d::Inside in;

    if (in.outermost())
        reads("DBUF::SaveToXBmpFile", self, __builtin_return_address(0));

    return g_save_dbuf(self, name);
}

long __thiscall save_sbmp(BYTE* self, const char* name)
{
    gfx3d::Inside in;

    if (in.outermost())
        reads("SBMP::SaveToXBmpFile", self, __builtin_return_address(0));

    return g_save_sbmp(self, name);
}

int __thiscall to555(BYTE* self)
{
    gfx3d::Inside in;

    if (in.outermost())
        unfollowed("Convet565To555", self, __builtin_return_address(0));

    return g_to555(self);
}

int __thiscall to565(BYTE* self)
{
    gfx3d::Inside in;

    if (in.outermost())
        unfollowed("Convet555To565", self, __builtin_return_address(0));

    return g_to565(self);
}

#ifdef POQHD_DEV
/* development: a buffer's pixels reached outside every call followed */
void* __thiscall cdd_prepare(BYTE* self, void* rect)
{
    if (!gfx3d::inside())
        unfollowed("CDD::Prepare", self, __builtin_return_address(0));

    return g_cdd_prepare(self, rect);
}

void* __thiscall sbmp_prepare(BYTE* self, void* rect)
{
    if (!gfx3d::inside())
        unfollowed("SBMP::Prepare", self, __builtin_return_address(0));

    return g_sbmp_prepare(self, rect);
}
#endif

}

/* ---- the interface ---- */

void draw(BYTE* src, BYTE* dst, int x, int y, int w, int h, int dx, int dy, const int* clip, const Mode& m)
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

    /* with its alpha channel: the entry of the part asked for, with the alpha this paint shows */
    if (m.cover == Cover::alpha)
    {
        if (m.flip)
            not_yet("RTBMP mirrored", 0x100, src);

        const Rect16 part = meet({ 0, 0, static_cast<i16>(s.w), static_cast<i16>(s.h) }, x - dx, y - dy, w, h);

        s.pic = s.buf ? no_pic : pictures::of_alpha(s.pic, src, part.x0, part.y0, part.x1 - part.x0, part.y1 - part.y0);
        dx += part.x0;
        dy += part.y0;

        if (s.pic == no_pic)
        {
            not_yet("RTBMP", 0x100 | 0x4000000, src);
            return;
        }
    }

    put_draw(d, s, m, dx, dy, c);
}

bool covers(BYTE* dst, int x, int y, int w, int h, int dx, int dy, int sw, int sh, const int* clip)
{
    return !meet(meet(clip_of(dst, clip), x, y, w, h), dx, dy, sw, sh).empty();
}

Buf dst_of(BYTE* dbuf)
{
    if (!dbuf)
        return 0;

    switch (cls_of(dbuf))
    {
    case Cls::cdd:
        return buf_of(dbuf);

    case Cls::sbmp:
    {
        Obj& o = g_obj[dbuf];

        if (!o.buf)
        {
            Pic pic = o.blank || dbuf[gfx3d::bpp] != 16 ? no_pic : pictures::of_paper(dbuf);

            o.buf = buf_new(gfx3d::width(dbuf), gfx3d::height(dbuf), pic, dbuf);
        }

        return o.buf;
    }

    default:
        unfollowed("a paint into", dbuf, __builtin_return_address(0));
        return 0;
    }
}

namespace
{

bool source_of(BYTE* paper, Source* s)
{
    *s = { 0, no_pic, gfx3d::width(paper), gfx3d::height(paper) };

    Cls c = cls_of(paper);
    Obj* o = c == Cls::sbmp ? obj_find(paper) : nullptr;

    if (c == Cls::cdd || (o && (o->buf || o->blank)))
    {
        s->buf = dst_of(paper);
        return s->buf != 0;
    }

    s->pic = pictures::of_paper(paper);
    return s->pic != no_pic;
}

}
Rect16 meet(Rect16 r, int x, int y, int w, int h)
{
    int x0 = std::max<int>(r.x0, x), y0 = std::max<int>(r.y0, y);
    int x1 = std::min<int>(r.x1, x + w), y1 = std::min<int>(r.y1, y + h);

    /* within r when not empty */
    if (x0 >= x1 || y0 >= y1)
        return {};

    return { static_cast<i16>(x0), static_cast<i16>(y0), static_cast<i16>(x1), static_cast<i16>(y1) };
}

Rect16 clip_of(BYTE* dbuf, const int* clip)
{
    const Info& f = g_buf[buf_of(dbuf)];
    Rect16 r = { 0, 0, static_cast<i16>(f.live ? f.w : gfx3d::width(dbuf)), static_cast<i16>(f.live ? f.h : gfx3d::height(dbuf)) };
    const int* area = &at<int>(dbuf, gfx3d::area_x);

    r = meet(r, area[0], area[1], area[2], area[3]);

    if (clip)
        r = meet(r, clip[0], clip[1], clip[2], clip[3]);

    return r;
}

namespace
{

void hold(Buf b)
{
    auto* op = put<OpHold>(Kind::hold, b);

    op->ui = g_buf[b].scale;
    op->density = g_buf[b].density;
    op->remade = g_buf[b].remade;
}

void dense(Buf b, Density density)
{
    if (b && std::exchange(g_buf[b].density, density) != density)
        hold(b);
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

void differs(void* caller, int game, bool drawn)
{
    noted("a drawing call's result", nullptr, caller, game ? "1 where nothing is drawn" : "0 where something is drawn");
}
void init()
{
    g_dbuf_paint = gfx3d::take("?Paint@DBUF@@UAEHPAV1@HHHHHHKPBVGRECT@@@Z", paint_long<&g_dbuf_paint>);
    g_sbmp_paint_long = gfx3d::take("?Paint@SBMP@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", paint_long<&g_sbmp_paint_long>);
    g_sbmp_paint = gfx3d::take("?Paint@SBMP@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z", paint_short<&g_sbmp_paint>);
    g_sbmp_noclip = gfx3d::take("?PaintNoClip@SBMP@@UAEHPAVDBUF@@HHK@Z", paint_noclip<&g_sbmp_noclip>);
    g_rtbmp_paint_long = gfx3d::take("?Paint@RTBMP@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", paint_long<&g_rtbmp_paint_long>);
    g_rtbmp_paint = gfx3d::take("?Paint@RTBMP@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z", paint_short<&g_rtbmp_paint>);
    g_rtbmp_noclip = gfx3d::take("?PaintNoClip@RTBMP@@UAEHPAVDBUF@@HHW4PAINT_TYPE@@@Z", paint_noclip<&g_rtbmp_noclip>);
    g_rtbmp_inverse = gfx3d::take("?InversePaint@RTBMP@@UAEHPAVDBUF@@HHHHHHKW4PAINT_DIRECTION@@PBVGRECT@@@Z", rtbmp_inverse);
    g_dbuf_stretch = gfx3d::take("?StretchPaint@DBUF@@UAEHPAV1@HHHHHHKHHPBVGRECT@@@Z", paint_stretch<&g_dbuf_stretch>);
    g_rtbmp_stretch = gfx3d::take("?StretchPaint@RTBMP@@UAEHPAVDBUF@@HHHHHHKHHPBVGRECT@@@Z", paint_stretch<&g_rtbmp_stretch>);
    g_rtbmp_rotate = gfx3d::take("?RotatePaint@RTBMP@@UAEHPAVDBUF@@HHMMPBVGRECT@@@Z", rtbmp_rotate);
    g_cdd_paint = gfx3d::take("?Paint@CDD@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", paint_long<&g_cdd_paint>);
    g_clear = gfx3d::take("?Clear@DBUF@@UAEXHHHHH@Z", clear);
    g_fast_clear = gfx3d::take("?FastClear16@DBUF@@UAEXHHHHH@Z", fast_clear);
    g_set_pixel = gfx3d::take("?SetPixel@DBUF@@UAEXHHH@Z", set_pixel);
    g_line = gfx3d::take("?Line@DBUF@@UAEXHHHHHPBVGRECT@@@Z", line);
    g_decline = gfx3d::take("?Decline@DBUF@@UAEXHHHHH@Z", decline);
    g_decline_fast = gfx3d::take("?DeclineFast@DBUF@@UAEXHHHH@Z", decline_fast);
    g_decline_shade = gfx3d::take("?DeclineByPixelShade@DBUF@@QAEXHHHH@Z", decline_shade);
    g_flat3232 = gfx3d::take("?Flat3232@DBUF@@UAEXHHPAX@Z", flat3232);
    g_flat = gfx3d::take("?Flat@DBUF@@UAEXHHHHHHPAXPBVGRECT@@@Z", flat);
    g_sbmp_build = gfx3d::take("?Build@SBMP@@UAEHPAX@Z", sbmp_build);
    g_rtbmp_build = gfx3d::take("?Build@RTBMP@@UAEHPAX@Z", rtbmp_build);
    g_dbuf_build = gfx3d::take("?Build@DBUF@@UAEHPAX@Z", dbuf_build);
    g_sbmp_dtor = gfx3d::take("??1SBMP@@UAE@XZ", destroyed<&g_sbmp_dtor>);
    g_rtbmp_dtor = gfx3d::take("??1RTBMP@@UAE@XZ", destroyed<&g_rtbmp_dtor>);
    g_sbmp_delete = gfx3d::take_delete(gfx3d::g_class.sbmp, deleted<&g_sbmp_delete>);
    g_rtbmp_delete = gfx3d::take_delete(gfx3d::g_class.rtbmp, deleted<&g_rtbmp_delete>);
    g_create_sbmp = gfx3d::take("?CreateSbmp@@YAPAVSBMP@@HH@Z", create_sbmp);
    g_get_pixel = gfx3d::take("?GetPixel@DBUF@@QAEHHH@Z", get_pixel);
    g_save_dbuf = gfx3d::take("?SaveToXBmpFile@DBUF@@UAEJPBD@Z", save_dbuf);
    g_save_sbmp = gfx3d::take("?SaveToXBmpFile@SBMP@@UAEJPBD@Z", save_sbmp);
    g_to555 = gfx3d::take("?Convet565To555@DBUF@@UAEXXZ", to555);
    g_to565 = gfx3d::take("?Convet555To565@DBUF@@UAEXXZ", to565);
    g_make_565 = gfx3d::take("?CreateTableLinear565@CPixelShade@@AAEXHPAG@Z", make_565);
#ifdef POQHD_DEV
    g_cdd_prepare = gfx3d::take("?Prepare@CDD@@UAEPAXPAVGRECT@@@Z", cdd_prepare);
    g_sbmp_prepare = gfx3d::take("?Prepare@SBMP@@UAEPAXPAVGRECT@@@Z", sbmp_prepare);
#endif

    g_fade = patch::thunk(exe, fade_thunk, fade_target, fade);
    g_effect_draw = patch::thunk(exe, effect_thunk, effect_target, effect_draw);

    if (!g_fade)
        log_line("draw: the scene fade not where expected: it steps as the game's");

    if (!g_effect_draw)
        log_line("draw: the effects' paint not where expected: no glow");
}

namespace
{

/*
 * development: every GPU buffer compared with its game buffer (check.cpp), when
 * the file <game>\check appears; anything in it: every buffer saved as well
 */
[[maybe_unused]] void check_all()
{
    auto asked = take_request(g_config.game / L"check");

    if (!asked)
        return;

    int n = 0;

    for (int b = 1; b < g_next; b++)
    {
        const Info& f = g_buf[b];
        Pixels from = f.live ? pixels_of(f) : Pixels{};

        if (!from.px)
            continue;

        auto* op = put<OpCheck>(Kind::check, static_cast<Buf>(b));

        op->w = static_cast<i16>(f.w);
        op->h_ = static_cast<i16>(f.h);
        op->keep = *asked > 0;
        op->pixels = blob_new(static_cast<size_t>(f.w) * f.h * sizeof(u16));

        for (int y = 0; y < f.h; y++)
            std::copy_n(from.row(y), f.w, reinterpret_cast<u16*>(op->pixels) + static_cast<size_t>(y) * f.w);

        n++;
    }

    log_line("check: {} buffers", n);
}

/* ---- the game drawing again what the GPU buffers hold (docs/architecture.md, 8) ---- */

std::atomic<bool> g_repaint;

constexpr DWORD scene_at = 0x262C4C;                    /* the scene; its view at +0x34 while +0x5C */
constexpr DWORD view_invalidate_thunk = 0x1BB8;         /* CViewPort::Invalidate(const GRECT*) */
constexpr DWORD view_invalidate = 0x5AE10;
constexpr int view_buffers[] = { 0xC8, 0xD0, 0xD4, 0xD8 };   /* the view's world buffers and its scratch */

/* the scene's view (CViewPort), none between scenes */
BYTE* view_now()
{
    BYTE* scene = at<BYTE*>(exe, scene_at);

    return scene && at<int>(scene, 0x5C) ? at<BYTE*>(scene, 0x34) : nullptr;
}

/* the world's whole view (its next paint draws every cell) and every window (game thread, between frames) */
void repaint_now()
{
    BYTE* view = view_now();

    if (view && patch::jump_target(exe + view_invalidate_thunk) == exe + view_invalidate)
        exe_function<void __thiscall(BYTE*, const void*)>(view_invalidate)(view, nullptr);

    ui::repaint();
    log_line("draw: the world{} and the windows drawn again", view ? "" : " (none)");
}

Rect16 rect16(const RECT& r)
{
    return { static_cast<i16>(r.left), static_cast<i16>(r.top), static_cast<i16>(r.right), static_cast<i16>(r.bottom) };
}

/* the part of r within a surface */
Rect16 within(const ddraw::Surface& s, const RECT& r)
{
    return meet({ 0, 0, static_cast<i16>(s.w), static_cast<i16>(s.h) }, r.left, r.top, r.right - r.left, r.bottom - r.top);
}

}

}

namespace draw
{

using namespace follow;

void repaint()
{
    g_repaint = true;
}

/* ---- DirectDraw ---- */

void surface_made(ddraw::Surface& s)
{
    s.gpu = buf_new(s.w, s.h, no_pic, nullptr);

    if (s.gpu)
        g_buf[s.gpu].surface = &s;
}

void surface_gone(ddraw::Surface& s)
{
    buf_free(s.gpu);
    s.gpu = 0;
}

void copy(ddraw::Surface& target, const RECT& to_rect, ddraw::Surface& source, const RECT& from_rect, bool keyed)
{
    if (gfx3d::inside() || !target.gpu || !source.gpu)
        return;

    Rect16 to = rect16(to_rect), from = rect16(from_rect), clip = within(target, to_rect);
    Source s = { source.gpu, no_pic, source.w, source.h };
    Mode m = { .cover = keyed ? Cover::key : Cover::all };
    int w = from.x1 - from.x0, h = from.y1 - from.y0, dx = to.x0 - from.x0, dy = to.y0 - from.y0;

    if (clip.empty())
        return;

    if (w == to.x1 - to.x0 && h == to.y1 - to.y0)
        put_draw(target.gpu, s, m, dx, dy, clip);
    else
        put_stretch(target.gpu, s, m, from, to, clip);
}

void fill(ddraw::Surface& target, const RECT& area, WORD colour)
{
    if (!gfx3d::inside())
        follow::fill(target.gpu, within(target, area), colour);
}

void frame(ddraw::Surface& source, const RECT& area)
{
    if (!source.gpu)
        return;

    if (g_repaint.exchange(false))
        repaint_now();

    /* the world's buffers the game draws again when asked */
    if (BYTE* view = view_now())
        for (int buffer : view_buffers)
        {
            BYTE* world = at<BYTE*>(view, buffer);

            remade(world);
            dense(dst_of(world), Density::art);
        }

    dense(source.gpu, Density::screen);

    auto* op = put<OpPresent>(Kind::present, source.gpu);

    op->r = within(source, area);
    op->over = ui::frame();

    if (std::span<const weather::Particle> particles = weather::frame(); !particles.empty())
    {
        op->weather = blob_new(particles.size_bytes());
        op->weather_n = static_cast<int>(particles.size());
        std::memcpy(op->weather, particles.data(), particles.size_bytes());
    }

    if constexpr (dev_build)
        check_all();

    pictures::collect();
    flush();
}

void shot(BYTE* dbuf, const RECT& r, u32 hash, int scale, const std::filesystem::path& png)
{
    Buf b = dst_of(dbuf);

    if (!b)
        return;

    auto* op = put<OpShot>(Kind::shot, b);
    size_t bytes = (png.native().size() + 1) * sizeof(wchar_t);

    op->r = rect16(r);
    op->hash = hash;
    op->scale = static_cast<u8>(scale);
    op->path = blob_new(bytes);
    std::memcpy(op->path, png.c_str(), bytes);
    flush();
}

const BYTE* pixels(BYTE* dbuf, int* pitch)
{
    pull(dbuf);

    Cls c = cls_of(dbuf);
    Pixels p = c == Cls::cdd ? follow::pixels_of(surface_of(dbuf)) : c == Cls::sbmp ? follow::pixels_of(dbuf) : Pixels{};

    *pitch = p.pitch;
    return p.px;
}

/* ---- the drawing core started ---- */

bool init()
{
    if (!gfx3d::init())
    {
        log_line("draw: Gfx3D.dll not as expected, the drawing is not followed");
        return false;
    }

    pictures::init();
    follow::init();
    light::init();
    text::init();
    ui::init();
    return true;
}

}