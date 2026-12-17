/*
 * PoqHD DirectDraw layer: shared state.
 *
 * Implements only the part of DirectDraw that 秦殇 (Gfx3D.dll CDD) uses,
 * on system memory surfaces, and shows the primary surface through the
 * Direct3D 11 renderer in a borderless window covering the monitor or in a
 * normal window. The
 * display mode is never changed.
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
    WORD gpu;                   /* its GPU buffer (src/draw), 0: none */

    /*
     * Light records of a 16 bit surface the engine lights (poqhd_light.c):
     * per pixel the lit value written, the unlit colour and the light
     * (level * 256, LIGHT_NONE = not lit by us). lt_fresh: the scene was lit
     * since the frame was last shown.
     */
    WORD* lt_expect;
    WORD* lt_unlit;
    WORD* lt_level;
    BOOL lt_fresh;

    /*
     * Primary only: per pixel unlit colour | light << 16 for the renderer to
     * light on the GPU, LIGHT_NONE << 16 where the pixel is shown as is.
     */
    DWORD* gl;
    BOOL gl_valid;

    /*
     * Primary only, triple buffered frames: the game's frame copy fills a slot
     * nobody reads and makes it the latest (surface/gl then point at it), the
     * renderer uploads the latest one without holding g_ddraw.cs, so neither
     * waits for the other; only a direct write into the latest one (Lock,
     * GetDC) waits for its upload. slot_count 0 = not set up yet, -1 = could
     * not be (single buffer).
     */
    int slot_count;
    BYTE* slot_bits[3];
    DWORD* slot_gl[3];
    int slot_latest;
    int slot_reading;           /* -1 = none */

    /* redrawn pictures painted on it (poqhd_hdart.c); primary: per slot */
    struct POQHD_ART_LIST* hd;
    struct POQHD_ART_LIST* slot_hd[3];
} SURFACE;

#define LIGHT_NONE 0xFFFF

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
        HANDLE sem;
        HANDLE thread;
        LONG surface_updated;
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
void core_signal_frame();
BOOL dd_is_surface(void* p);    /* one of our IDirectDrawSurface7 objects */

/* the coordinate and window hooks into the game's modules loaded so far */
void core_hook_all();

/* a setting written to ddraw.ini */
void core_ini_int(const char* key, int value);

/* the surface whose pixel memory contains p, or NULL */
SURFACE* core_surface_from_bits(const void* p);
BOOL core_surface_light_alloc(SURFACE* s);

/* runs fn over [0, count) split across worker threads, returns when all are done */
typedef void (*PARALLELFN)(void* ctx, int begin, int end);

/* copies with non-temporal stores (data the CPU does not read again soon); call _mm_sfence after a batch */
void core_stream_copy(void* dst, const void* src, size_t bytes);

void core_parallel_for(int count, PARALLELFN fn, void* ctx);

/* game (logical) coordinates of the mouse */
BOOL WINAPI fake_GetCursorPos(LPPOINT pt);

/* an RGB565 colour as X8R8G8B8 (BGRA in memory), each channel's top bits repeated below it */
static inline DWORD rgb565_to_xrgb(DWORD c)
{
    DWORD r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;

    return (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
}

#ifdef __cplusplus
}
#endif

#endif
