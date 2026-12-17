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
    int hdtext;             /* GPU drawing: the game's text drawn from a font (0: its bitmap font); switched at once */
    int hdart;              /* the redrawn pictures (PoqHD\hdart): menus, world, sprites, UI */
    int gpu_draw;           /* the GPU draws the frame from the recorded drawing (0: the game's own frame, for comparison) */
    WCHAR text_font[64];
    float text_scale;       /* vector glyph size relative to the bitmap cell */
    int text_weight;
    float ui_scale;         /* UI windows relative to the world, <= 1 disables the UI layer */
    int deband;             /* D3D11: deband radius in 1080p source pixels, 0 = off */
    int music_stream;       /* stream music instead of caching whole tracks */
    int music_loop;         /* loop tracks seamlessly instead of the original replay after a pause */
    int skip_intro;         /* skip the logo videos at start */
    int fps;                /* frame rate counter */
    int light_smooth;       /* night lighting: 0 original, 1 per pixel on the CPU, 2 finished on the GPU */
    int video_mp4;          /* play movie_hd\*.mp4 with Media Foundation instead of the AVIs with libvlc */
    int frame_pacing;       /* 0 standard, 1 variable refresh, 2 game clock locked to the display */
    int weather_hd;         /* rain and snow drawn by the renderer at display resolution */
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

/* 4x4 ordered dither thresholds, 0..255: the Bayer matrix's n * 16 + 8 */
extern const BYTE g_poqhd_bayer[4][4];

/* Gfx3D.dll, the engine's 2D graphics library */
HMODULE poqhd_gfx_module();
void poqhd_log(const char* fmt, ...);

/* a line in the log of the development build only */
#ifdef POQHD_DEV
#define POQHD_DEV_LOG(...) poqhd_log(__VA_ARGS__)
#else
#define POQHD_DEV_LOG(...) ((void)0)
#endif

void poqhd_text_init();
/* the size of the font text is drawn in for the game's font of a cell height (game pixels), 0: none; any thread */
float poqhd_text_em(int cell);

#define POQHD_MAX_UI_LAYERS 32

/* a UI window composited by the renderer, coordinates in logical (game) pixels */
typedef struct
{
    void* key;              /* CDialogBox* */
    int x, y, rw, rh;       /* window rectangle (animates while opening/closing) */
    int w, h;               /* pixel size (the window's full buffer)*/
    int tx, ty;             /* resting position (windows slide in/out), anchors are picked from it */
    float ax, ay;           /* scale anchor */
    float dx, dy, dw, dh;   /* displayed rectangle */
    float k;                /* its scale: the UI size, less where the window would not fit */
    WORD* pixels;           /* RGB565, w*h, 0xF81F = transparent */
    struct POQHD_ART_LIST* recs;    /* the window buffer's records (GPU drawing), NULL: none */
    BOOL interactive;       /* receives mouse input (windows, not tooltips) */
    DWORD serial;           /* changes whenever pixels or text change */
    int dim_count;          /* translucent backgrounds: the screen under these rects (layer pixels) is darkened */
    RECT dims[8];
    float dim_rgb[3];       /* per channel factor */
} POQHD_UI_LAYER;

void poqhd_ui_init();
void poqhd_video_init();
void poqhd_video_early();
void poqhd_audio_init();
void poqhd_light_init();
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
void poqhd_glow_init();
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

/*
 * Pictures and drawing records (poqhd_hdart.c). With gpu_draw every picture
 * painted is recorded (art = the picture, by its pixels); otherwise only the
 * pictures that have a redrawn version.
 */
#define POQHD_MAX_ART 16384
#define POQHD_ART_LOADING 1         /* the redrawn version is being read */
#define POQHD_ART_DECODED 2         /* the redrawn version is there */
#define POQHD_ART_FAILED 3
#define POQHD_ART_ORIG 4            /* no redrawn version: the original only */
#define POQHD_ART_STREAM 5          /* a redrawn version in the pack, not read (or uploaded and let go) */

typedef struct
{
    DWORD hash;
    int w, h;                   /* the original picture */
    WORD* orig;                 /* its 565 pixels, 0xF81F = transparent */
    BYTE* alpha;                /* its alpha levels, w x h (painted with its alpha channel, RTBMP 0x100; a Flat's shade), or NULL */
    BYTE opaque;                /* no transparent pixel */
    volatile LONG state;
    BYTE* hd;                   /* RGBA, hd_w x hd_h */
    int hd_w, hd_h;
    int pak;                    /* its redrawn version's entry in the packs + 1, 0 = none */
    BYTE pak_opaque;            /* that entry also where the picture is drawn whole (the UI's pack) */
    BYTE pak_outline;           /* that entry with its own outline (the sprites' pack: they stand alone) */
    volatile LONG version;      /* a picture the game changes: its pixels (orig) replaced, counted */
    WORD serial;                /* the entry given to another picture: counted (a record says whose it is) */
    volatile LONG used;         /* the frame it was last drawn or painted (poqhd_art_dying counts them) */
    DWORD bytes;                /* its pixels' share of the table's */
} POQHD_ART;

/* how a record is drawn */
#define POQHD_REC_KEYED 0           /* transparent where the original has the colour key */
#define POQHD_REC_OPAQUE 1          /* the key colour drawn as a colour */
#define POQHD_REC_HALF 2            /* keyed, 50% over what is below */
#define POQHD_REC_ALPHA 3           /* the picture's own alpha (art.alpha) */
#define POQHD_REC_LEVEL 4           /* keyed, param / 16 over what is below */
#define POQHD_REC_FILL 5            /* solid colour (color, 565), art = -1 */
#define POQHD_REC_OTHER 6           /* drawn in a way not followed: the game's pixels are shown there */
#define POQHD_REC_TEXT 7            /* a line of the game's text (art: its head in the list's text) */
#define POQHD_REC_TWIN 8            /* the world's twin (below) as the list's twin stroke left it, its top left at dx, dy */
#define POQHD_REC_LIT 0x80          /* flag: lit by the scene's light (keyed, half: sprites; twin: the scene) */

/* how a lit record is lit (POQHD_ART_REC.light) */
#define POQHD_LIGHT_SCENE 1         /* drawn into the scene, which is lit as a whole by the grid */
#define POQHD_LIGHT_GRID 2          /* a sprite lit per pixel by the grid */
#define POQHD_LIGHT_ROW 3           /* lit by the grid on row lv (the object's base) */
#define POQHD_LIGHT_FIXED 4         /* one level: lv = level * 256 */

#define POQHD_MAX_ART_REC 4096

#define POQHD_FLIP_X 1              /* left to right */
#define POQHD_FLIP_Y 2              /* top to bottom */

typedef struct
{
    short art;
    BYTE mode;                  /* POQHD_REC_*, | POQHD_REC_LIT */
    BYTE param;
    short dx, dy;               /* where the picture's top left is */
    short x0, y0, x1, y1;       /* the part painted */
    WORD color;                 /* a fill's colour, a glyph's (565) */
    BYTE light;                 /* POQHD_LIGHT_*, 0: lit as the frame's light records say (or not lit) */
    BYTE flip;                  /* POQHD_FLIP_*: the picture mirrored (within its own size) */
    short lv;
    WORD serial;                /* its picture's entry's serial when recorded: another picture's now if it differs */
} POQHD_ART_REC;

/*
 * A line of the game's text (POQHD_REC_TEXT): what the game drew it from,
 * kept in its list (the record's art is where), drawn by the renderer as
 * text of its own. Its head, then its characters.
 */
typedef struct
{
    WORD n;                     /* characters */
    BYTE cell;                  /* the font's cell height (13, 16) */
    BYTE alpha;                 /* over what is below, in 16ths (16: solid) */
    WORD shadow;                /* the shadow's colour (565), 1 pixel right and down, if has_shadow */
    BYTE has_shadow;
    BYTE pad[5];
} POQHD_TEXT_HEAD;

typedef struct
{
    WORD ch;                    /* UTF-16 */
    WORD fg;                    /* its colour (565) */
    short x;                    /* where the game put it, from the record's dx (its top at dy) */
    BYTE adv;                   /* the game's advance */
    BYTE pad;
    short art, shadow_art;      /* the bitmaps the game painted, -1: none */
    WORD serial, shadow_serial; /* their entries' serials then: another picture's (or none) now if they differ */
} POQHD_TEXT_GLYPH;

typedef union
{
    POQHD_TEXT_HEAD h;
    POQHD_TEXT_GLYPH g;
} POQHD_TEXT_CELL;

#define POQHD_TEXT_POOL 4096
#define POQHD_TEXT_PAINTED 1        /* POQHD_TEXT_GLYPH.pad: the character was painted (art: its bitmap, -1 unknown) */
#define POQHD_TEXT_SHADOW_PAINTED 2 /* its shadow was */

typedef struct POQHD_ART_LIST
{
    int n;
    DWORD grid;                 /* the light grid its lit records use (poqhd_light_grid) */
    int added;                  /* records added since it was last pruned */
    LONG twin;                  /* its twin records show the twin after this many strokes */
    int text_n;                 /* text used (its records' lines), before the records: copied with them */
    POQHD_TEXT_CELL text[POQHD_TEXT_POOL];
    POQHD_ART_REC r[POQHD_MAX_ART_REC];
} POQHD_ART_LIST;
void poqhd_hdart_init();
POQHD_ART* poqhd_art(int i);
DWORD poqhd_art_hash(const WORD* px, int w, int h);
/* a picture's (VPaper) pixels on a canvas of its size, colour key where it is transparent, not recorded; caller frees; NULL: none */
WORD* poqhd_hdart_pixels(BYTE* paper, int w, int h);
int poqhd_art_used(size_t* bytes, int* papers, int* tombs);
/* the renderer, before each frame: the entries let go (to forget), then handed back */
int poqhd_art_dying(int* arts, int max);
void poqhd_art_release(const int* arts, int n);
void poqhd_hdart_list_other(POQHD_ART_LIST* l, int w, int h, RECT r);
void poqhd_art_list_copy(POQHD_ART_LIST* to, const POQHD_ART_LIST* from);    /* its used part only */
BOOL poqhd_gpu_draw();              /* every picture recorded, the frame drawn by the GPU */
void poqhd_art_hd_want(int art);    /* a pack picture's redrawn version read in the background */
void poqhd_art_hd_drop(int art);    /* its pixels let go (uploaded) */
struct POQHD_ART_LIST* poqhd_hdart_buffer_records(BYTE* buf);    /* a copy of a buffer's records (malloc), NULL: none */
/* records the game adds to buf's list until poqhd_hdart_divert_end go to a list of their own (game thread) */
void poqhd_hdart_divert(BYTE* buf);
struct POQHD_ART_LIST* poqhd_hdart_divert_end();    /* that list (the caller frees it), NULL: none */
/* the records of l within (x, y, w, h), moved to start there (malloc), NULL: none */
struct POQHD_ART_LIST* poqhd_hdart_list_part(const struct POQHD_ART_LIST* l, int x, int y, int w, int h);
/* a line of text is drawn: the characters painted until the end are one record (game thread; nests) */
void poqhd_hdart_text_begin();
void poqhd_hdart_text_end();
/* a character of the game's font painted at x, y into dst (after the paint): colour, the game's advance, the cell height */
void poqhd_hdart_text_char_start();    /* a character's paint begins */
void poqhd_hdart_text_char(BYTE* dst, int x, int y, int ch, int fg, int adv, int cell);
POQHD_ART* poqhd_rec_art(const POQHD_ART_REC* r);    /* a record's picture, NULL: it draws none (fill, text, other) */
/* the k-th bitmap a text record's line was painted with (each character's shadow, then itself): FALSE: not painted */
BOOL poqhd_text_paint(const struct POQHD_ART_LIST* l, const POQHD_ART_REC* r, int k, int* art, int* x, int* y);
void poqhd_hdart_lit(BYTE* src, BYTE* dst, int x, int y, int w, int h, const int* clip, BOOL blend, int light, int lv);
/* a picture's redrawn version in a file of its own (a save's thumbnail), by the picture's hash */
void poqhd_hdart_redrawn_file(DWORD hash, const char* png);
DWORD poqhd_hdart_xbm_hash(void* data);     /* the hash of the picture an XBM file's data makes, 0: none */
BYTE* poqhd_rgba_reduce(const BYTE* src, int sw, int sh, int dw, int dh);    /* each pixel the average of the area it covers (malloc) */
void poqhd_thumb_init();

/* the scene's light grid of a frame (poqhd_light.c): level per 4x4 cell, kept for a few frames */
typedef struct
{
    DWORD id;
    int rows, cols;             /* packed: cols bytes a row */
    BYTE* levels;
} POQHD_LIGHTMAP;
DWORD poqhd_light_grid_now();
/* a kept grid held for reading (NULL: no longer kept), given back with poqhd_light_grid_done */
const POQHD_LIGHTMAP* poqhd_light_grid(DWORD id);
void poqhd_light_grid_done(const POQHD_LIGHTMAP* g);
#ifdef POQHD_DEV
/* the GPU check's CPU lighting */
int poqhd_light_grid_level(const POQHD_LIGHTMAP* g, int x, int y);     /* level * 256 */
WORD poqhd_light_pixel(WORD c, int level, int x, int y);                 /* as the game lights it */
WORD poqhd_light_blend(WORD c, WORD under, int level, int x, int y);     /* lit, 50% over under */
#endif
void poqhd_hdart_blt(struct SURFACE* dst, const RECT* d, struct SURFACE* src, const RECT* s, BOOL keyed);
void poqhd_hdart_fill(struct SURFACE* dst, const RECT* d, DWORD color);
void poqhd_hdart_surface_gone(struct SURFACE* s);

/*
 * The world's twin (GPU drawing): the buffer the scene is lit from (the
 * ground and the map's objects) has a twin on the GPU, at the redrawn
 * pictures' scale. It is made as the game paints the whole world into the
 * buffer again; what is drawn into the buffer is drawn into the twin as it
 * comes, in strokes (poqhd_hdart.c makes them on the game thread, the
 * renderer draws them in order); a frame shows it as one record
 * (POQHD_REC_TWIN), as it was after the strokes its list names.
 */
#define POQHD_STROKE_START 0        /* a twin of a w x h buffer, black (the whole world painted into it follows) */
#define POQHD_STROKE_RECORDS 1      /* recs drawn in order */
#define POQHD_STROKE_COPY 2         /* the twin's r moved by dx, dy (the map scrolled) */
#define POQHD_STROKE_PIXELS 3       /* the buffer's pixels px in r (drawn in a way not followed) */
#define POQHD_STROKE_CHECK 4        /* development build: the buffer's pixels px, all of them, to compare with */

typedef struct POQHD_TWIN_STROKE
{
    struct POQHD_TWIN_STROKE* next;
    int kind;                   /* POQHD_STROKE_* */
    LONG seq;                   /* its number: strokes up to it make the twin */
    int w, h;                   /* the buffer's size */
    RECT r;
    int dx, dy;
    struct POQHD_ART_LIST* recs;
    WORD* px;                   /* 565, r's width a row */
} POQHD_TWIN_STROKE;

/* the strokes made up to seq, in order (the renderer frees them with poqhd_twin_free); NULL: none */
POQHD_TWIN_STROKE* poqhd_twin_take(LONG seq);
void poqhd_twin_free(POQHD_TWIN_STROKE* k);
void poqhd_twin_anew();             /* the renderer asks for the twin made anew (it has none, another scale is wanted) */

void poqhd_laa_init();
void poqhd_weather_frame();
int poqhd_weather_particles(POQHD_PARTICLE* out, int max_n);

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
BOOL poqhd_light_factors(float k[18][4]);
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
float poqhd_ui_scale_now();
void poqhd_ui_lock();
void poqhd_ui_unlock();
int poqhd_ui_layers(POQHD_UI_LAYER** layers);
void poqhd_ui_map_mouse(int* x, int* y);

/* the game's cursor sprite, captured from XMOUSE::Paint */
typedef struct
{
    int w, h;
    int ox, oy;             /* sprite offset from the mouse position, logical pixels */
    DWORD* pixels;          /* ARGB, w*h */
    DWORD serial;
    struct POQHD_ART_LIST* recs;    /* its records, from its top left (GPU drawing), NULL: none */
} POQHD_UI_CURSOR;

POQHD_UI_CURSOR* poqhd_ui_cursor();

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
