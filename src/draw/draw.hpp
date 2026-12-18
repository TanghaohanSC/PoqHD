/*
 * The drawing core (docs/architecture.md): the game's drawing followed as
 * operations (follow, light, text, ui) and executed on the GPU (gpu).
 */
#pragma once

#include "base/image.hpp"
#include "ddraw/surface.hpp"
#include "draw/font.hpp"
#include "draw/ops.hpp"

#include <windows.h>

#include <filesystem>
#include <span>

namespace draw
{

/* at the start; false: Gfx3D is not as expected, nothing followed */
bool init();

/* DirectDraw (src/ddraw): a surface made and let go, a copy, a fill; the frame: source's part shown */
void surface_made(ddraw::Surface& s);
void surface_gone(ddraw::Surface& s);
void copy(ddraw::Surface& target, const RECT& to, ddraw::Surface& source, const RECT& from, bool keyed);
void fill(ddraw::Surface& target, const RECT& area, WORD colour);
void frame(ddraw::Surface& source, const RECT& area);

/*
 * A save's thumbnail: r of the buffer dbuf (a Gfx3D drawing buffer), as the GPU
 * drew it, given to the thumbnails on the render thread (thumbs::taken): the
 * redrawn version of the picture hash, shown at most at scale screen pixels a
 * pixel, to be written to png.
 */
void shot(BYTE* dbuf, const RECT& r, u32 hash, int scale, const std::filesystem::path& png);

/* dbuf's pixels (a Gfx3D drawing buffer, 16 bits) as the GPU drew them, *pitch their row's bytes; nullptr: none */
const BYTE* pixels(BYTE* dbuf, int* pitch);

/* rain and snow drawn into dbuf within clip (a GRECT, as a paint's), over what it has: where the game paints its own */
void particles(BYTE* dbuf, const int* clip, std::span<const Particle> list);

/* everything the GPU buffers hold drawn again by the game, between its next frames: they were resampled, the device was lost (any thread) */
void repaint();

namespace light
{
void init();
}

namespace text
{
void init();
float em_of(int cell);      /* the font's size for the game font's cell height, 0: none */
font::Marks marks_of(int cell);     /* its marks' room: as the game font of that cell height sets its own */
}

namespace ui
{
void init();
Blob frame();               /* the frame's routes (an Over), a new frame begun */
void repaint();             /* every window drawn again into its buffer at its next paint, a hidden one when shown (game thread) */
float scale_now();          /* the UI windows relative to the game's picture */
POINT mouse_in_window(POINT p);     /* a point of the game's screen: over a scaled window, where it is in the window's own rectangle */
POINT point_shown(const BYTE* window, POINT p);     /* the other way: a point of a top-level window's own rectangle, where it is shown */
}

/* the GPU and its render thread (window thread) */
namespace gpu
{

struct Screen
{
    HWND hwnd;
    Size game;              /* the game's display mode */
    Size client;            /* the window's */
    Place picture;          /* where the game's picture goes in it */
};

/* the render thread runs for this screen: the device made, or what depends on the window made again; false: no device */
bool start(const Screen& screen);
void stop();
bool running();
void release();             /* stopped: the device and all made on it let go */

void screenshot();          /* the next frame saved (any thread) */

}

/* development: a GPU buffer, reduced to the game's size, and its game buffer (565) compared (render thread); keep: saved whatever the result */
namespace check
{
void compare(Buf b, const Image& gpu, const u16* game, bool keep);
}

}