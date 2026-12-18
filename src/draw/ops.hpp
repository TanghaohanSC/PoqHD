/*
 * The operation stream: what the game draws, as the render thread draws it.
 *
 * The game thread turns every drawing call into an operation and appends it
 * to one stream, in the order of the calls; the render thread executes the
 * stream in that order on the GPU buffers (one per game buffer). Operations
 * are small records in chunks; a chunk is handed over when it is full or the
 * game presents a frame. One stream for all buffers: an operation that reads
 * a buffer reads it as it was when the call was made.
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace draw
{

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i16 = std::int16_t;
using i32 = std::int32_t;

/* a GPU buffer: 1..max_buffers - 1, 0: none */
using Buf = u16;
inline constexpr int max_buffers = 2048;
inline constexpr int max_side = 8192;     /* a buffer's width and height: a texture's at feature level 10 */

/* a picture: an entry of the picture table (pictures.hpp) */
using Pic = u16;
inline constexpr int max_pictures = 16384;
inline constexpr Pic no_pic = 0xFFFF;

inline constexpr u16 key565 = 0xF81F;

/* a 565 colour's channels, 0..255 */
struct Rgb8
{
    u8 r, g, b;
};

constexpr Rgb8 rgb8(u16 c)
{
    return { static_cast<u8>((c >> 11) * 255 / 31), static_cast<u8>((c >> 5 & 63) * 255 / 63), static_cast<u8>((c & 31) * 255 / 31) };
}

enum class Kind : u8
{
    create,         /* a GPU buffer for a w x h game buffer, black or a picture */
    release,        /* its game buffer is gone */
    hold,           /* how a buffer is held: larger than the world (a window's, at the UI size), drawn again by the game when asked */
    draw,           /* a picture or a buffer drawn into a buffer */
    stretch,        /* the same, scaled */
    fill,           /* a rectangle of one colour */
    pixels,         /* single pixels or runs of one colour (SetPixel, Line) */
    dim,            /* what is there darkened (Decline*, Flat) */
    text,           /* a line of the game's text */
    particles,      /* rain and snow */
    table,          /* a colour table (pixel shade): its matrix */
    grid,           /* the light grid and the light levels' factors */
    present,        /* a buffer shown */
    shot,           /* a part of a buffer read back (a save's thumbnail) */
    pull,           /* a buffer read back at the game's size: the game reads it */
    check,          /* development: the game's buffer, to compare with */
};

/* it draws into its buffer (draw .. particles): what a route sends elsewhere */
constexpr bool draws(Kind k) { return k >= Kind::draw && k <= Kind::particles; }

/*
 * Where an operation into the screen goes while a piece of the UI is painted
 * (ui.cpp): 0 its buffer; else the piece's route, executed at present onto the
 * frame as the frame's list of routes has it (OpPresent), not at all if the
 * list has no such route. The check executes every operation as the game did.
 */
using Route = u8;
inline constexpr int max_routes = 256;

/* ---- how a source is drawn: Gfx3D's paint flags are each one combination (follow.cpp) ---- */

/* which of its pixels cover */
enum class Cover : u8
{
    key,            /* where the source is not the key colour */
    alpha,          /* by the picture's alpha channel (RTBMP 0x100) */
    all,            /* every pixel (opaque copy) */
};

/* with which colour */
enum class Colour : u8
{
    source,         /* the source's */
    solid,          /* c1 (silhouette, SBMP 0x10) */
    two,            /* key: c0, else c1 (SBMP 0x11) */
    grey,           /* the source's, grey (RTBMP 0x20) */
    mask,           /* the source's AND c1 (RTBMP 0x40) */
    scale,          /* the source's x level / 16, saturated (RTBMP 8) */
    table,          /* through a lookup table (pixel shade): table, index */
};

/* mixed how with what is there */
enum class Blend : u8
{
    replace,
    half,           /* (src + dst) / 2 */
    level,          /* level / 16 of src over dst */
    shade,          /* pixel-shade cross-fade: T[n - i][dst] + T[i][src] */
    glow,           /* the effects' glow (effect_glow): screen where bright, half where dark */
};

/* lit how */
enum class Light : u8
{
    none,
    scene,          /* the scene: the frame's grid at each pixel */
    grid,           /* a sprite lit per pixel by the grid */
    row,            /* by the grid on one row (lv: the object's base) */
    fixed,          /* one level (lv) */
};

inline constexpr u8 flip_x = 1;
inline constexpr u8 flip_y = 2;
inline constexpr u16 no_table = 0xFFFF;

struct Mode
{
    Cover cover = Cover::key;
    Colour colour = Colour::source;
    Blend blend = Blend::replace;
    Light light = Light::none;
    u8 flip = 0;                /* mirrored (not a scaled one) */
    u8 level = 0;               /* Blend::level, Colour::scale (0..28) */
    u16 c0 = 0, c1 = 0;         /* colours (565); c1 a mask; c0 Blend::shade's table for what is there */
    u16 table = no_table;       /* Colour::table, Blend::shade: the source's table (OpTable) */
    i16 lv = 0;                 /* Light::row: the base row; Light::fixed: the level */
};

/* every operation begins with this; size: the whole record's, 8-byte aligned */
struct Head
{
    Kind kind;
    Route route;
    u16 size;
    Buf dst;
    u16 pad2;
};

struct Rect16
{
    i16 x0, y0, x1, y1;

    bool empty() const { return x1 <= x0 || y1 <= y0; }
    bool holds(const Rect16& r) const { return r.empty() || (x0 <= r.x0 && y0 <= r.y0 && x1 >= r.x1 && y1 >= r.y1); }
};

/* the least that holds both */
inline Rect16 unite(Rect16 a, Rect16 b)
{
    if (a.empty())
        return b;

    if (b.empty())
        return a;

    return { std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
}

/* what is in both */
inline Rect16 meet(Rect16 a, Rect16 b)
{
    return { std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1) };
}

struct OpCreate
{
    Head h;
    i16 w, h_;
    Pic pic;                    /* what it starts as, no_pic: black (its memory is zeroed) */
    u16 pad;
};

struct OpRelease
{
    Head h;
};

/* how many texels a buffer has for a pixel of the game's */
enum class Density : u8
{
    whole,          /* a whole number, at least as many as it is shown with at ui x the world's scale */
    art,            /* the same, but no more than the redrawn pictures have: the world, made of nothing else */
    screen,         /* as many as the frame: the game's screen, and copies of it */
};

inline constexpr int art_scale = 2;         /* a redrawn picture's */

/* from now on dst so dense (what it shows resampled); remade: what it holds the game makes again (not kept) */
struct OpHold
{
    Head h;
    float ui;
    Density density;
    bool remade;
};

struct OpDraw
{
    Head h;
    Buf src;                    /* a GPU buffer, 0: the picture pic */
    Pic pic;
    Mode mode;
    i16 dx, dy;                 /* where the source's top left is, in dst */
    Rect16 clip;                /* the part drawn, in dst */
};

struct OpStretch
{
    Head h;
    Buf src;
    Pic pic;
    Mode mode;                  /* unlit, not mirrored */
    Rect16 from;                /* in the source */
    Rect16 to;                  /* in dst, scaled into */
    Rect16 clip;
};

struct OpFill
{
    Head h;
    u16 colour;                 /* 565; the key colour: transparent */
    u16 pad;
    Rect16 r;
};

/* runs follow: n of them */
struct Run
{
    i16 x, y, n;
};

struct OpPixels
{
    Head h;
    u16 colour;
    u16 n;
    Rect16 clip;
    /* Run runs[n] */
};

enum class DimKind : u8
{
    shift,          /* each channel >> level (Decline 1..4; 5, black, is a fill) */
    table,          /* through a lookup table (DeclineByPixelShade) */
    map,            /* a light map, 0..8 eighths a pixel (Flat): bytes follow, w x h */
};

struct OpDim
{
    Head h;
    DimKind dim;
    u8 level;
    u16 table;
    Rect16 r;
    i16 mx, my;                 /* DimKind::map: where the map's top left is */
    i16 mw, mh;                 /* its size */
    /* u8 map[mw * mh] */
};

/* a line of text: its characters follow, at most max_characters */
inline constexpr int max_characters = 512;

struct Glyph
{
    u16 ch;                     /* UTF-16 */
    u16 fg;                     /* 565 */
    i16 x;                      /* from the line's x */
    u8 adv;                     /* the game's advance */
    u8 painted;                 /* painted (1), its shadow painted (2) */
    Pic pic, shadow_pic;        /* the game's bitmaps (the check), no_pic: none */
};

struct OpText
{
    Head h;
    i16 x, y;                   /* the line's top left */
    u16 n;
    u8 cell;                    /* the game font's cell height */
    u8 alpha;                   /* 16ths over what is below */
    u16 shadow;                 /* its colour (565), one pixel right and down */
    u8 has_shadow;
    u8 pad;
    Rect16 clip;
    /* Glyph glyphs[n] */
};

/*
 * Rain and snow (weather.cpp): a streak from tail to head (kind 0) or a soft
 * flake at head, width its radius (kind 1), in the buffer's game pixels, over
 * what is there; as gpu.hlsl reads it. They follow their operation, at most
 * most_particles.
 */
struct Particle
{
    float tail[2];
    float head[2];
    float width;
    float kind;
    float pad[2];
    float rgba[4];              /* not premultiplied */
};

inline constexpr int most_particles = 1024;

struct OpParticles
{
    Head h;
    u16 n;
    u16 pad;
    Rect16 clip;
    /* Particle particles[n] */
};

/*
 * Data too large for a chunk (a check's pixels, a frame's layers), nullptr:
 * none. Made on the game thread, freed by the render thread once the operation
 * that has it is executed.
 */
using Blob = std::byte*;

inline Blob blob_new(size_t bytes) { return new std::byte[bytes]; }
inline void blob_free(Blob b) { delete[] b; }

/*
 * A colour table of the game (CPixelShade: a tint towards a colour, scaled):
 * out = m * (r, g, b, 1), the channels 0..1; fitted to the table.
 */
struct OpTable
{
    Head h;
    u16 id;
    u16 pad;
    float m[12];                /* rows r, g, b: 4 each */
};

/*
 * The light: a level per cell of the grid (cell x cell pixels; row R centred
 * on y = cell R - 1.5, column C on x = cell C + 1.5, as the game's scene
 * pass has it), each level's factors for red, green and blue.
 */
inline constexpr int light_levels = 18;

struct OpGrid
{
    Head h;
    i16 cols, rows;
    i16 cell;
    u16 pad;
    Blob levels;                /* cols x rows bytes */
    float k[light_levels][3];
};

/*
 * What is drawn over the buffer shown: the frame's routes in order, each with
 * where its operations land, a point p of their buffer at p x k + (ox, oy) of
 * the buffer shown.
 */
struct Layer
{
    Route route;
    u8 pad[3];
    float k, ox, oy;
};

inline constexpr int max_layers = 64;

struct Over
{
    int n;
    Layer layer[max_layers];
};

struct OpPresent
{
    Head h;                     /* dst: the buffer shown */
    Rect16 r;                   /* the part of it shown */
    Blob over;                  /* an Over */
};

/* r of the buffer read back, at its scale, and handed to the thumbnails (src/game/thumbs.cpp) with the rest */
struct OpShot
{
    Head h;
    Rect16 r;
    u32 hash;                   /* the picture whose redrawn version it is */
    u8 scale;                   /* the most screen pixels a picture pixel it is shown at */
    u8 pad[3];
    Blob path;                  /* the PNG to write, a wide string */
};

/* the buffer read back, reduced to its game buffer's size, into pixels as 565 (key where nothing covers): filled, not freed */
struct OpPull
{
    Head h;
    i16 w, h_;
    Blob pixels;                /* w x h */
    u16 key;
    u16 pad;
};

struct OpCheck
{
    Head h;
    i16 w, h_;
    Blob pixels;                /* the game's buffer, w x h, 565 */
    int keep;                   /* saved whatever the result */
};

/*
 * The stream. put() on the game thread only; take() and done() on the
 * render thread only.
 */
inline constexpr size_t chunk_bytes = 256 << 10;

struct Chunk
{
    u32 seq;                    /* its number, from 1 */
    u32 used;
    Kind last;                  /* its last operation's */
    alignas(8) std::byte data[chunk_bytes];
};

/* an operation of type T with extra bytes after it, filled by the caller; nullptr: too large for one */
void* put(Kind kind, Buf dst, size_t bytes);

/* the operation put last, if it is of this kind into dst and still here: one that continues it can be made part of it (game thread) */
Head* last(Kind kind, Buf dst);

/* operations into dst go to route r from now on, 0: into dst (game thread) */
void route(Buf dst, Route r);

/* what the operations put with route r since routes_clear() cover in their buffer, together (game thread) */
Rect16 route_extent(Route r);
void routes_clear();

/* what an operation covers in its buffer: nothing for those that draw nothing */
Rect16 extent(const Head* h);

/* an operation, its fields 0 but its head's (what follows it, extra bytes, its maker fills) */
template <class T>
T* put(Kind kind, Buf dst, size_t extra = 0)
{
    auto* op = static_cast<T*>(put(kind, dst, sizeof(T) + extra));

    if (op)
        std::memset(reinterpret_cast<char*>(op) + sizeof(Head), 0, sizeof(T) - sizeof(Head));

    return op;
}

void flush();                   /* the chunk being filled handed over (game thread) */
u32 seq_now();                  /* the chunk being filled (game thread) */
u32 seq_done();                 /* the last chunk the render thread has finished (any thread) */
bool wait_done(u32 seq, std::chrono::milliseconds most);    /* until chunk seq is finished; false: it is not (game thread) */
u32 changes(Buf b);             /* operations put into b so far (game thread) */

std::unique_ptr<Chunk> take(std::chrono::milliseconds most);    /* the next chunk, nullptr: none came, or woken (render thread) */
void done(std::unique_ptr<Chunk> c);    /* executed: given back */
void wake();                    /* take() returns now (any thread): a video's frame is there, the render thread is to end */
bool more_waiting();            /* more chunks after the one taken (render thread) */

}
