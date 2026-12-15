#ifndef POQHD_H
#define POQHD_H

#include <windows.h>

/* in-game picture shape */
#define POQHD_ASPECT_CUSTOM     -1  /* width and height as written in ddraw.ini */
#define POQHD_ASPECT_DISPLAY    0   /* the monitor's */
#define POQHD_ASPECT_16_9       1
#define POQHD_ASPECT_16_10      2
#define POQHD_ASPECT_21_9       3

typedef struct
{
    int width;
    int height;
    int aspect;             /* POQHD_ASPECT_* */
    int height_auto;        /* size from the monitor (poqhd_auto_size) */
    int ui_size;            /* UI size in percent of the screen it covers, 100 = default, 120 = like the 800x600 original */
    int ambient;            /* blurred fill behind letterbox bars */
    int hdtext;             /* re-render bitmap font text as vector text */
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
float poqhd_ui_scale_for(int percent, int height);

/* Gfx3D.dll, the engine's 2D graphics library */
HMODULE poqhd_gfx_module();
void poqhd_log(const char* fmt, ...);

/* a glyph to draw as vector text, logical coordinates */
typedef struct
{
    short x, y;
    WCHAR ch;
    WORD fg;
    WORD shadow;
    BYTE has_shadow;
    BYTE cell_h;
    short ink_cx2;          /* horizontal centre of the bitmap glyph's ink relative to x, in half pixels */
    BYTE has_ink;
    BYTE ink_w;             /* bitmap glyph ink width (main glyph, without shadow) */
} POQHD_GLYPH;

void poqhd_text_init();
BOOL poqhd_text_frame(void* tex_bits, int tex_pitch, void* primary_bits, int primary_pitch);
DWORD* poqhd_text_overlay(int width, int height);
DWORD poqhd_text_seq();
int poqhd_text_take(
    BYTE* owner, int ox, int oy, int w, int h, WORD* pixels, int pitch, DWORD min_seq, POQHD_GLYPH* out, int max);
void poqhd_text_retain(BYTE** owners, int n);
void poqhd_text_render(DWORD* buf, int bw, int bh, float ox, float oy, float scale, const POQHD_GLYPH* glyphs, int n);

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
    WORD* pixels;           /* RGB565, w*h, 0xF81F = transparent, bitmap text removed */
    POQHD_GLYPH* glyphs;    /* its text, layer coordinates */
    int glyph_count;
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
void poqhd_pacing_describe(WCHAR* value, int n);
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

BOOL poqhd_menu_key(WPARAM vk);
BOOL poqhd_menu_is_open();
void poqhd_menu_refresh();
POQHD_IMAGE* poqhd_menu_image(float scale);
POQHD_IMAGE* poqhd_fps_image(BOOL game_frame, float scale);

#endif
