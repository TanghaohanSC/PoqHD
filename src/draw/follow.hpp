/*
 * Following the game's drawing: Gfx3D's functions, DirectDraw's blits and
 * fills, made into operations (ops.hpp) on GPU buffers. The game's own drawing
 * runs as it always did (the check's reference; the release build will not
 * run it).
 */
#pragma once

#include "ops.hpp"

extern "C" {
#include "core.h"
}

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

/* src (its top left at dx, dy) drawn into dst within x, y, w, h and clip */
void draw(BYTE* src, BYTE* dst, int x, int y, int w, int h, int dx, int dy, const int* clip, Mode m);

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

}

extern "C" {
/* DirectDraw (ddraw_obj.c) */
void draw_surface_made(SURFACE* s);
void draw_surface_gone(SURFACE* s);
void draw_blt(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s, BOOL keyed);
void draw_fill(SURFACE* dst, const RECT* d, DWORD colour);
void draw_frame(SURFACE* primary);      /* the primary shown */
}
