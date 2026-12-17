/*
 * Following the game's drawing: Gfx3D's functions, DirectDraw's blits and
 * fills, made into operations (ops.hpp) on GPU buffers. The game's own drawing
 * is carried out only in the development build (game_draws), the check's
 * reference; in the release build the game's buffers hold what the GPU drew
 * only when the game reads them (pull).
 */
#pragma once

#include "base/build.hpp"
#include "draw/gfx3d.hpp"
#include "draw/ops.hpp"

namespace draw::follow
{

void init();

/* the GPU buffer of a destination, made now if it has none (an SBMP: as its pixels are); 0: not one */
Buf dst_of(BYTE* dbuf);

/* dbuf's GPU buffer kept at ui x the world's scale (a window's, shown at the UI size); true: ui changed */
bool scale(BYTE* dbuf, float ui);

/* what dbuf holds the game makes again (drawn again when asked, or made anew each time it is used): its GPU buffer not kept in memory */
void remade(BYTE* dbuf);

/* src (its top left at dx, dy) drawn into dst within x, y, w, h and clip */
void draw(BYTE* src, BYTE* dst, int x, int y, int w, int h, int dx, int dy, const int* clip, const Mode& m);

/* whether a sw x sh source at dx, dy drawn into dst within x, y, w, h and clip draws anything (Gfx3D returns 1) */
bool covers(BYTE* dst, int x, int y, int w, int h, int dx, int dy, int sw, int sh, const int* clip);

/*
 * The game's own drawing in a call followed (game: the original): carried out
 * where the game draws (the development build) and for PoqHD's own calls.
 */
template <class F>
void reference(F game)
{
    if (game_draws || gfx3d::own())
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
    if (!game_draws && !gfx3d::own())
        return drawn;

    int r = game();

    if (!gfx3d::own() && (r != 0) != drawn)
        differs(caller, r, drawn);

    return r;
}

/* where a paint into dbuf may draw: the clip given (a GRECT: x, y, w, h), its area, its size */
Rect16 clip_of(BYTE* dbuf, const int* clip);

/* a rectangle and r, the part of both */
Rect16 meet(Rect16 r, int x, int y, int w, int h);

/* the operation's picture is drawn: kept until it is executed */
void uses(Pic p);

}