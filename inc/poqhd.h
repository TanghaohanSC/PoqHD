#ifndef POQHD_H
#define POQHD_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* in-game picture shape */
#define POQHD_MAX_WIDTH 3200          /* widest in-game picture the game handles (by hand in ddraw.ini) */
#define POQHD_MENU_MAX_WIDTH 1920     /* the settings panel's sizes: up to 1920 wide */
#define POQHD_AUTO_HEIGHT 1080        /* automatic size: this high (POQHD_AUTO_HEIGHT_NARROW below 16:9), as wide as the shape */
#define POQHD_AUTO_HEIGHT_NARROW 1200
#define POQHD_ASPECT_CUSTOM     -1  /* width and height as written in ddraw.ini */
#define POQHD_ASPECT_DISPLAY    0   /* the monitor's */
#define POQHD_ASPECT_16_9       1
#define POQHD_ASPECT_16_10      2
#define POQHD_ASPECT_COUNT      3   /* the shapes above (common screens only) */

typedef struct
{
    int width;
    int height;
    int aspect;             /* POQHD_ASPECT_* */
    int ui_size;            /* UI size in percent of the screen it covers, 100 = default, 120 = like the 800x600 original */
    int menu;               /* the menus are shown (the game is in its menu display mode, poqhd_menus.c) */
    int hdtext;             /* the game's text drawn from a font (0: its bitmap font); switched at once */
    int hdart;              /* the redrawn pictures (PoqHD\hdart): menus, world, sprites, UI */
    WCHAR text_font[64];
    float text_scale;       /* vector glyph size relative to the bitmap cell */
    int text_weight;
    float ui_scale;         /* UI windows relative to the world */
    int deband;             /* the frame's deband radius in a 1080 line frame's pixels, 0 = off */
    int music_stream;       /* stream music instead of caching whole tracks */
    int music_loop;         /* loop tracks seamlessly instead of the original replay after a pause */
    int skip_intro;         /* skip the logo videos at start */
    int fps;                /* frame rate counter */
    int video_mp4;          /* play movie_hd\*.mp4 with Media Foundation instead of the AVIs with libvlc */
    int frame_pacing;       /* 0 standard, 1 variable refresh, 2 game clock locked to the display */
    int weather_hd;         /* rain and snow drawn on the GPU at display resolution */
    int effect_glow;        /* 50% translucent effects blend by brightness (glow) */
} POQHD_CONFIG;

extern POQHD_CONFIG g_poqhd;

void poqhd_init();
float poqhd_display_aspect();
int poqhd_aspect_width(int aspect, int height);
int poqhd_aspect_of(int aspect, int width, int height);
void poqhd_auto_size(int aspect, int* w, int* h);
void poqhd_limit_size(int* w, int* h);
void poqhd_set_size(int aspect, int height, int ui_size);
void poqhd_size_commit(int w, int h);
float poqhd_ui_scale_for(int percent, int height);

/* the menus (poqhd_menus.c): a 1280x720 page */
#define POQHD_MENU_WIDTH 1280
#define POQHD_MENU_HEIGHT 720

void poqhd_menus_init();
void poqhd_data_init();
BOOL poqhd_menus_laid_out();
BOOL poqhd_menus_creating_dialog();
#ifdef POQHD_DEV
void poqhd_dev_save_seen(DWORD hash, const WORD* px, int w, int h);
#endif

/* PoqHD's settings in the game's settings panel (poqhd_settings.c): a section added from row Y0 of the panel (568x373), ADD rows; hdart/settings_panel.py reads these */
#define POQHD_SETTINGS_Y0 338
#define POQHD_SETTINGS_ADD 286
void poqhd_settings_init();
int poqhd_settings_lines(const char* section, char* buf, int size);
const char* poqhd_settings_replace(const char* section, const char* key, int key_n);
/*
 * Patching the game's code and data: the page made writable, written, its
 * protection put back, the processor told of the new code.
 */
BOOL poqhd_patch(void* at, const void* bytes, int n);
void* poqhd_patch_ptr(void* slot, void* value);     /* a pointer (an import, a vtable's slot): its previous value */
void* poqhd_patch_rel32(BYTE* at, void* target);    /* the call or jump at at (E8/E9 rel32): where it went */
/*
 * fn, starting with the n bytes prologue (whole instructions, 5 to 11 bytes),
 * made to jump to hook: a trampoline that runs them and goes on in fn; NULL
 * if fn does not start so
 */
void* poqhd_patch_detour(BYTE* fn, const BYTE* prologue, int n, void* hook);
/* module's incremental link thunk at thunk_rva (jmp target_rva) sent to hook: its target, NULL if it is not that */
void* poqhd_patch_thunk(BYTE* module, DWORD thunk_rva, DWORD target_rva, void* hook);
/* where code at at goes: through its jump (E9 rel32, an incremental link thunk), else at itself */
BYTE* poqhd_jump_target(BYTE* at);
/* mod's import of dll!func (a name, or an ordinal as MAKEINTRESOURCEA): where its address is, NULL if it has none */
void** poqhd_import_slot(HMODULE mod, const char* dll, const char* func);
void* poqhd_patch_import(HMODULE mod, const char* dll, const char* func, void* hook);    /* its previous target */
/* the mode switch's mov dword ptr [ebx+228h|22Ch], imm32 (width, height) at the rvas, each old[i]: all made now[i], or none */
BOOL poqhd_patch_size_imms(const DWORD* rvas, const DWORD* old, const DWORD* now, int n);

/*
 * Gfx3D's DBUF, under the game's pictures (SBMP, RTBMP, VPaper) and its
 * drawing buffers: its area (a GRECT x, y, w, h; a drawing buffer's clip),
 * colour depth and pixels.
 */
#define DBUF_X          0x04
#define DBUF_Y          0x08
#define DBUF_W          0x0C
#define DBUF_H          0x10
#define DBUF_BPP        0x40    /* BYTE */
#define DBUF_DIRECTION  0x5A    /* signed WORD row direction; VPaper: its RLE data pointer */
#define DBUF_PITCH      0x5C
#define DBUF_ROWS       0x60    /* of its pixels */
#define DBUF_PIXELS     0x68

/*
 * A drawing buffer's (DBUF, VPaper) pixels made ready to read and write (its
 * Prepare, vtable 0x44: a rectangle, NULL for all of it), and given back
 * (Unprepare, 0x48).
 */
static inline BYTE* poqhd_dbuf_lock(BYTE* buf)
{
    return ((BYTE* (__attribute__((thiscall))*)(BYTE*, void*))(*(void***)buf)[0x44 / 4])(buf, NULL);
}

static inline void poqhd_dbuf_unlock(BYTE* buf)
{
    ((int(__attribute__((thiscall))*)(BYTE*))(*(void***)buf)[0x48 / 4])(buf);
}

void poqhd_log(const char* fmt, ...);

/* a line in the log of the development build only */
#ifdef POQHD_DEV
#define POQHD_DEV_LOG(...) poqhd_log(__VA_ARGS__)
#else
#define POQHD_DEV_LOG(...) ((void)0)
#endif

/*
 * The game's own drawing (Gfx3D's pixel loops, the light painters, DirectDraw's
 * copies and fills) is carried out in the development build, the reference its
 * check compares the GPU's with; not in the release build, where the GPU's is
 * the only drawing (docs/architecture.md).
 */
#ifdef POQHD_DEV
#define POQHD_GAME_DRAWS 1
#else
#define POQHD_GAME_DRAWS 0
#endif

void poqhd_video_init();
void poqhd_video_early();
void poqhd_audio_init();
void poqhd_fix_init();
void poqhd_pacing_init();

/* a rain streak (kind 0, tail to head, full width) or snowflake (kind 1, at head, radius = width); logical pixels */
typedef struct
{
    float tail[2];
    float head[2];
    float width;
    float kind;
    float pad[2];
    float rgba[4];          /* colour and opacity, not premultiplied */
} POQHD_PARTICLE;

#define POQHD_MAX_PARTICLES 8192    /* of a frame */

void poqhd_weather_init();
void poqhd_memlog_init();

/* development build only: hang watch (poqhd_hang.c), art dump, census and frame trace (poqhd_dev.c) */
#ifdef POQHD_DEV
void poqhd_hang_init();
void poqhd_exit_watch();            /* the window is gone: where every thread is if the process is still there 5 s later */
void poqhd_dev_init();
void poqhd_dev_frame();
/* one frame's drawing operations */
void poqhd_trace(const char* op, const void* src, const void* dst, int x, int y, int w, int h, DWORD flags);
#define POQHD_TRACE(...) poqhd_trace(__VA_ARGS__)
#else
#define POQHD_TRACE(...) ((void)0)
#endif

/* the redrawn pictures (src/draw/pictures.cpp) */
WORD* poqhd_picture_pixels(BYTE* paper, int w, int h);   /* as Gfx3D paints it on the key colour (malloc), NULL: none */
DWORD poqhd_picture_hash(const WORD* px, int w, int h);  /* the hash a redrawn version is found by */
void poqhd_hdart_redrawn_file(DWORD hash, const char* png);    /* a picture's redrawn version in a file of its own (a save's thumbnail) */
DWORD poqhd_hdart_xbm_hash(void* data);     /* the hash of the picture an XBM file's data makes, 0: none */
BYTE* poqhd_rgba_reduce(const BYTE* src, int sw, int sh, int dw, int dh);    /* each pixel the area it covers, colour weighted by alpha (malloc) */
void poqhd_thumb_init();
void poqhd_laa_init();
int poqhd_weather_frame(POQHD_PARTICLE* out, int max_n);   /* the game shows a frame: its particles, the count */

/* GBK text independent of the system language (poqhd_locale.c), installed by core.c */
typedef struct
{
    const char* dll;
    const char* name;
    void* hook;
} POQHD_LOCALE_HOOK;

extern const POQHD_LOCALE_HOOK g_locale_hooks[];
BOOL poqhd_locale_active();
BOOL poqhd_pacing_locked();
BOOL poqhd_video_key(WPARAM key);

/* Media Foundation playback (poqhd_mfplay.c) */
BOOL poqhd_mf_available();
void* poqhd_mf_play(const char* path);
BOOL poqhd_mf_playing(void* h);
void poqhd_mf_stop(void* h);
void poqhd_mf_close(void* h);
BOOL poqhd_mf_frame(DWORD** pixels, int* w, int* h, DWORD* serial);
void poqhd_mf_frame_lock();
void poqhd_mf_frame_unlock();
/* the UI (src/draw/ui.cpp): its size now, a point of the screen mapped into the scaled window under it */
float poqhd_ui_scale_now();
void poqhd_ui_map_mouse(int* x, int* y);
/* an overlay image drawn by the renderer, premultiplied BGRA in display pixels */
typedef struct
{
    DWORD* pixels;
    int w, h;
    float scale;
    DWORD serial;
} POQHD_IMAGE;

POQHD_IMAGE* poqhd_fps_image(BOOL game_frame, float scale);

#ifdef __cplusplus
}
#endif

#endif
