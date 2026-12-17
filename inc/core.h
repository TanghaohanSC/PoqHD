/*
 * PoqHD DirectDraw layer: shared state.
 *
 * Implements only the part of DirectDraw that 秦殇 (Gfx3D.dll CDD) uses, on
 * system memory surfaces; the game's drawing is followed and shown on the GPU
 * (src/draw) in a borderless window covering the monitor or in a normal window.
 * The display mode is never changed.
 */
#ifndef CORE_H
#define CORE_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ddraw.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FILTER_NEAREST 0
#define FILTER_LINEAR 1
#define FILTER_CUBIC 2
#define FILTER_LANCZOS 3

typedef struct CLIPPER CLIPPER;

/* IDirectDrawSurface7 */
typedef struct SURFACE
{
    void* lpVtbl;
    LONG ref;
    BYTE* surface;              /* pixels */
    int pitch;
    int width;
    int height;
    int bpp;
    DWORD caps;
    BOOL primary;
    BOOL has_colorkey;
    DWORD colorkey;
    CLIPPER* clipper;
    void* dc;                   /* GetDC state */
    WORD gpu;                   /* its GPU buffer (src/draw), 0: none (the primary) */
} SURFACE;

typedef struct
{
    int x, y, width, height;
} VIEWPORT;

typedef struct
{
    HWND hwnd;                  /* the game window */
    WNDPROC wndproc;            /* its own window procedure */
    BOOL exclusive;

    int width;                  /* game display mode */
    int height;
    int bpp;

    CRITICAL_SECTION cs;        /* guards primary and the mode */
    SURFACE* primary;

    struct
    {
        int width;              /* window / backbuffer size, physical pixels */
        int height;
        VIEWPORT viewport;      /* where the game picture goes */
        BOOL run;
        HANDLE thread;          /* the render thread (src/draw/gpu.cpp) */
    } render;
} DDSTATE;

typedef struct
{
    char game_path[MAX_PATH];
    char ini_path[MAX_PATH];
    char process_file_name[MAX_PATH];
    char screenshot_dir[MAX_PATH];
    int filter;                 /* upscaling filter, FILTER_* */
    BOOL vsync;
    int screenshot_key;
    BOOL windowed;              /* 0 = borderless full screen, 1 = a normal resizable window */
    RECT window;                /* windowed: outer position (left, top) and client size (right, bottom) */
    BOOL window_max;
} CONFIG;

extern DDSTATE g_ddraw;
extern CONFIG g_config;

void core_init();
void core_set_window(HWND hwnd, BOOL exclusive);
void core_set_mode(int width, int height, int bpp);

/* switches between borderless full screen and a window; call on the window's thread */
void core_set_windowed(BOOL windowed);
BOOL dd_is_surface(void* p);    /* one of our IDirectDrawSurface7 objects */

/* the coordinate and window hooks into the game's modules loaded so far */
void core_hook_all();

/* a setting written to ddraw.ini */
void core_ini_int(const char* key, int value);

/* game (logical) coordinates of the mouse */
BOOL WINAPI fake_GetCursorPos(LPPOINT pt);

#ifdef __cplusplus
}
#endif

#endif
