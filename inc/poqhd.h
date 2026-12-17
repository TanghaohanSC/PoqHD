#ifndef POQHD_H
#define POQHD_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* in-game picture shape */
#define POQHD_MAX_WIDTH 3200          /* widest in-game picture the game handles (by hand in ddraw.ini) */
#define POQHD_MENU_MAX_WIDTH 1920     /* the settings panel and automatic: up to 1920x1080 / 1920x1200 */
#define POQHD_MENU_MAX_HEIGHT 1200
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
    int height_auto;        /* size from the monitor (poqhd_auto_size) */
    int ui_size;            /* UI size in percent of the screen it covers, 100 = default, 120 = like the 800x600 original */
    int menu;               /* the menus are shown (the game is in its menu display mode, poqhd_menus.c) */
    int hdtext;             /* GPU drawing: the game's text drawn from a font (0: its bitmap font); switched at once */
    int hdart;              /* redrawn menu pictures (PoqHD\hdart) */
    int gpu_draw;           /* the GPU draws the frame from the recorded drawing (test) */
    WCHAR text_font[64];
    float text_scale;       /* vector glyph size relative to the bitmap cell */
    int text_weight;
    float ui_scale;         /* UI windows relative to the world, <= 1 disables the UI layer */
    int deband;             /* D3D11: deband radius in 1080p source pixels, 0 = off */
    int music_stream;       /* stream music instead of caching whole tracks */
    int music_loop;         /* loop tracks seamlessly instead of the original replay after a pause */
    int skip_intro;         /* skip the logo videos at start */
    int fps;                /* frame rate counter */
    int filter_stretch;     /* filtered StretchPaint (minimap, enlarged monsters, scaled effects) */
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
void poqhd_menus_size(int* w, int* h);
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
void* poqhd_patch_import(HMODULE mod, const char* dll, const char* func, void* hook);

/* Gfx3D.dll, the engine's 2D graphics library */
HMODULE poqhd_gfx_module();
void poqhd_log(const char* fmt, ...);

void poqhd_text_init();

/*
 * The game's font of a cell height, from its file: the rows the ink of its
 * CJK characters is on (the common ones of POQHD_CJK_BODY together: the body
 * of the script in the font) (top, bottom: past the last). The text drawn in
 * its place has its CJK characters as large, where they are in the cell.
 */
#define POQHD_CJK_BODY L"国经验的一是了我人有在中大不这上们来到说时要就出会可也你对生能而子那得于着下自之年过发后作里用道行所然家种事成方多经么去法学如都同现当没动面起看定天分还进好小部其些主样理心她本前开但因只从想实"
typedef struct
{
    int ink_top, ink_bottom;
} POQHD_FONT_REF;

BOOL poqhd_text_font_ref(int cell, POQHD_FONT_REF* out);
/* the size of the font text is drawn in for the game's font of a cell height (game pixels), 0: none */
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

void poqhd_weather_init();
void poqhd_glow_init();
void poqhd_memlog_init();
void poqhd_hang_init();
void poqhd_exit_watch();            /* the window is gone: where every thread is if the process is still there 5 s later */
/* development build only */
void poqhd_dev_init();
void poqhd_dev_frame();


/* development build: one frame's drawing operations, see poqhd_dev.c */
#ifdef POQHD_DEV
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
    BYTE* alpha;                /* its own alpha (paint mode 0x100), w x h, or NULL */
    BYTE opaque;                /* no transparent pixel */
    volatile LONG state;
    BYTE* hd;                   /* RGBA, hd_w x hd_h */
    int hd_w, hd_h;
    float u0, us;               /* the original's part of the redrawn one: u0 .. u0 + us */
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
#define POQHD_REC_OTHER 6           /* a paint mode not drawn on the GPU (yet) */
#define POQHD_REC_TEXT 7            /* a line of the game's text (art: its head in the list's text) */
#define POQHD_REC_LIT 0x80          /* flag: lit by the scene's light (keyed, opaque, fill) */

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
    short art, shadow_art;      /* the bitmaps the game painted (the dev check), -1: none */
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
    BOOL overflow;              /* records were lost: the list is not the whole picture */
    DWORD grid;                 /* the light grid its lit records use (poqhd_light_grid) */
    int prune_wait;             /* records to add before pruning a full list is tried again */
    int text_n;                 /* text used (its records' lines), before the records: copied with them */
    POQHD_TEXT_CELL text[POQHD_TEXT_POOL];
    POQHD_ART_REC r[POQHD_MAX_ART_REC];
} POQHD_ART_LIST;
void poqhd_hdart_init();
BOOL poqhd_hdart_on();
POQHD_ART* poqhd_art(int i);
DWORD poqhd_art_hash(const WORD* px, int w, int h);
int poqhd_art_used(size_t* bytes, int* papers, int* tombs);
/* the renderer, before each frame: the entries let go (to forget), then handed back */
int poqhd_art_dying(int* arts, int max);
void poqhd_art_release(const int* arts, int n);
void poqhd_hdart_add(struct SURFACE* s, int art, int dx, int dy, RECT r, int mode, int param, WORD color);
void poqhd_hdart_list_other(POQHD_ART_LIST* l, int w, int h, RECT r);
BOOL poqhd_gpu_draw();              /* every picture recorded, the frame drawn by the GPU */
void* poqhd_hdart_xbmp_hook();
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
const POQHD_LIGHTMAP* poqhd_light_grid(DWORD id);
int poqhd_light_grid_level(const POQHD_LIGHTMAP* g, int x, int y);     /* level * 256 */
WORD poqhd_light_pixel(WORD c, int level, int x, int y);                 /* as the game lights it */
WORD poqhd_light_blend(WORD c, WORD under, int level, int x, int y);     /* lit, 50% over under */
void poqhd_hdart_blt(struct SURFACE* dst, const RECT* d, struct SURFACE* src, const RECT* s, BOOL keyed);
void poqhd_hdart_fill(struct SURFACE* dst, const RECT* d, DWORD color);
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
BOOL poqhd_ui_layered();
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
