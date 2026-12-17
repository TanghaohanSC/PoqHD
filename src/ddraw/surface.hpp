/*
 * What the drawing core knows of a DirectDraw surface: a drawing buffer of
 * the game's, in system memory.
 */
#pragma once

#include <windows.h>

namespace ddraw
{

struct Surface
{
    BYTE* pixels;
    int pitch;
    int w, h;
    int depth;          /* bits a pixel: 16, but for the primary */
    WORD gpu;           /* its GPU buffer (src/draw), 0: none (the primary) */
};

/* the surface of an IDirectDrawSurface7 pointer of the game's; null: it is none, or let go */
Surface* surface_of(const void* com);

}
