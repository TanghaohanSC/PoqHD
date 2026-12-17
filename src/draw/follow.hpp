/*
 * Following the game's drawing: Gfx3D's functions, DirectDraw's blits and
 * fills, made into operations (ops.hpp) on GPU buffers. The game's own drawing
 * is carried out only in the development build (gfx3d::game_draws), the check's
 * reference; in the release build the game's buffers hold what the GPU drew
 * only when the game reads them (pull).
 */
#pragma once

#include "gfx3d.hpp"
#include "ops.hpp"

#include "draw.h"

namespace draw::follow
{

void init();

/* a buffer's size, 0 x 0: none */
struct Size
{
    int w, h;
};

Size size_of(Buf b);

/* the GPU buffer of a destination, made now if it has none (an SBMP: as its pixels are); 0: not one */
Buf dst_of(BYTE* dbuf);

/* the GPU buffer of a DirectDraw surface; 0: none */
Buf of_surface(SURFACE* s);

/* what a paint reads: a GPU buffer, or a picture */
struct Source
{
    Buf buf;
    Pic pic;
    int w, h;
};

bool source_of(BYTE* paper, Source* s);

/* how a source is drawn (ops.hpp's OpDraw) */
struct Mode
{
    Cover cover = Cover::key;
    Colour colour = Colour::source;
    Blend blend = Blend::replace;
    u8 level = 0;
    u16 c0 = 0, c1 = 0;
    u16 table = 0xFFFF;
    Light light = Light::none;
    i16 lv = 0;
    u32 grid = 0;
    u8 flip = 0;
};

/* dbuf's GPU buffer kept at ui x the world's scale (a window's, shown at the UI size); true: ui changed */
bool scale(BYTE* dbuf, float ui);

/* what dbuf holds the game makes again (drawn again when asked, or made anew each time it is used): its GPU buffer not kept in memory */
void remade(BYTE* dbuf);

/* src (its top left at dx, dy) drawn into dst within x, y, w, h and clip */
void draw(BYTE* src, BYTE* dst, int x, int y, int w, int h, int dx, int dy, const int* clip, Mode m);

/* whether a sw x sh source at dx, dy drawn into dst within x, y, w, h and clip draws anything (Gfx3D returns 1) */
bool covers(BYTE* dst, int x, int y, int w, int h, int dx, int dy, int sw, int sh, const int* clip);

/*
 * The game's own drawing in a call followed (game: the original): carried out
 * where the game draws (the development build) and for PoqHD's own calls.
 */
template <class F>
void reference(F game)
{
    if (gfx3d::game_draws || gfx3d::own())
        game();
}

/* development: a call whose result is not drawn (Gfx3D's: 1 drawn, 0 not) */
void differs(void* caller, int game, bool drawn);

/*
 * The same for a call that returns whether it drew anything (Gfx3D's paints,
 * the light painters): drawn where the game does not draw; where it does, its
 * own result, compared.
 */
template <class F>
int result(bool drawn, F game, void* caller)
{
    if (!gfx3d::game_draws && !gfx3d::own())
        return drawn;

    int r = game();

    if (gfx3d::game_draws && !gfx3d::own() && (r != 0) != drawn)
        differs(caller, r, drawn);

    return r;
}

/*
 * dbuf's pixels as the GPU drew them, reduced to its size, put in the game's
 * buffer: before the game reads them (GetPixel, a thumbnail written, the
 * weather's colours). Nothing where the game draws itself, or for a buffer
 * not drawn into (a picture's pixels are its own); a buffer read again
 * unchanged is not read back again.
 */
void pull(BYTE* dbuf);

/* where a paint into dbuf may draw: the clip given (a GRECT: x, y, w, h), its area, its size */
Rect16 clip_of(BYTE* dbuf, const int* clip);

/* a rectangle and r, the part of both */
Rect16 meet(Rect16 r, int x, int y, int w, int h);

/* a colour table of the game (a CPixelShade's 64K table) as an OpTable's id; 0xFFFF: none */
u16 table_of(const u16* lut);

/* the operation's picture is drawn: kept until it is executed */
void uses(Pic p);

/* development: a write into a buffer that is not followed */
void unfollowed(const char* what, BYTE* dbuf, void* caller);

/* development: the game reads a buffer's or a picture's pixels (logged once from each place) */
void reads(const char* what, BYTE* dbuf, void* caller);

}
