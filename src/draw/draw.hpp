/*
 * The drawing core (docs/architecture.md): the game's drawing followed as
 * operations (follow, light, text, ui) and executed on the GPU (gpu).
 */
#pragma once

#include "ops.hpp"

#include "draw.h"

namespace draw
{

namespace light
{
void init();
}

namespace text
{
void init();
float em_of(int cell);      /* the font's size for the game font's cell height, 0: none */
}

namespace ui
{
void init();
Blob frame();               /* the frame's routes (an Over), a new frame begun */
void repaint();             /* every window drawn again into its buffer at its next paint, a hidden one when shown (game thread) */
}

/* everything the GPU buffers hold drawn again by the game, between its next frames: K changed, the device was lost (any thread) */
void repaint();

#ifdef POQHD_DEV
namespace check
{
/* a GPU buffer (straight RGBA, reduced to the game's size from s texels a pixel) and its game buffer (565) compared (render thread) */
void compare(Buf b, const u8* gpu, const u16* game, int w, int h, int s, bool keep);
}
#endif

}
