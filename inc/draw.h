/*
 * The drawing core (src/draw, docs/architecture.md): what the C side calls.
 */
#ifndef DRAW_H
#define DRAW_H

#include "core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* at startup (poqhd.c); FALSE: Gfx3D is not as expected, nothing followed */
BOOL draw_init();

/* DirectDraw (ddraw_obj.c): a surface made and let go, a copy, a fill; the frame: src's s shown */
void draw_surface_made(SURFACE* s);
void draw_surface_gone(SURFACE* s);
void draw_blt(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s, BOOL keyed);
void draw_fill(SURFACE* dst, const RECT* d, DWORD colour);
void draw_frame(SURFACE* src, const RECT* s);

/*
 * A save's thumbnail: r of the buffer dbuf (a Gfx3D drawing buffer), as the GPU
 * drew it, given to poqhd_thumb_taken on the render thread with these.
 */
void draw_shot(BYTE* dbuf, const RECT* r, DWORD hash, int scale, const char* png);
void poqhd_thumb_taken(BYTE* rgba, int w, int h, DWORD hash, int scale, const char* png);  /* rgba: theirs to free */

/* dbuf's pixels (a Gfx3D drawing buffer, 16 bits) as the GPU drew them, *pitch their row's bytes; NULL: none */
const BYTE* draw_pixels(BYTE* dbuf, int* pitch);

/* the render thread woken without a frame of the game's: a video's frame to show, or to stop */
void draw_wake();

/* the GPU (gpu.cpp): the device for the window (made again for another, fitted to its size), let go */
BOOL gpu_create();
BOOL gpu_release();
void gpu_screenshot();                  /* the next frame saved */
DWORD WINAPI gpu_main(LPVOID unused);   /* the render thread, while g_ddraw.render.run */

#ifdef __cplusplus
}
#endif

#endif