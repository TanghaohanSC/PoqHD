/*
 * PoqHD frame rate counter (fps=1), drawn by the Direct3D 11 renderer in the
 * top left corner. The settings are in the game's own settings panel
 * (poqhd_settings.c).
 */
#include <windows.h>
#include <stdio.h>
#include "render_d3d11.h"
#include "core.h"
#include "poqhd.h"

static POQHD_IMAGE g_fps_img;

static DWORD g_fps_tick;
static int g_fps_frames;
static int g_fps_shown = -1;

static BOOL poqhd_image_alloc(POQHD_IMAGE* img, int w, int h)
{
    if (img->w != w || img->h != h || !img->pixels)
    {
        free(img->pixels);
        img->pixels = calloc((size_t)w * h, 4);
        img->w = img->pixels ? w : 0;
        img->h = img->pixels ? h : 0;
    }

    return img->pixels != NULL;
}

typedef struct
{
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old_bmp;
    DWORD* bits;
    int w, h;
} TEXTCANVAS;

/* white on black, grayscale antialiased: the coverage ends up in every channel */
static BOOL poqhd_canvas_begin(TEXTCANVAS* c, int w, int h)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;

    c->w = w;
    c->h = h;
    c->dc = CreateCompatibleDC(NULL);
    c->bmp = c->dc ? CreateDIBSection(c->dc, &bi, DIB_RGB_COLORS, (void**)&c->bits, NULL, 0) : NULL;

    if (!c->bmp)
    {
        if (c->dc)
            DeleteDC(c->dc);

        return FALSE;
    }

    c->old_bmp = SelectObject(c->dc, c->bmp);
    memset(c->bits, 0, (size_t)w * h * 4);
    SetBkMode(c->dc, TRANSPARENT);
    SetTextColor(c->dc, RGB(255, 255, 255));
    return TRUE;
}

static void poqhd_canvas_end(TEXTCANVAS* c)
{
    SelectObject(c->dc, c->old_bmp);
    DeleteObject(c->bmp);
    DeleteDC(c->dc);
}

static HFONT poqhd_font(int px, int weight)
{
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, g_poqhd.text_font);
}

/* composes coverage in rows [y0, y1) of the canvas over img in the given colour */
static void poqhd_canvas_blend(TEXTCANVAS* c, POQHD_IMAGE* img, int y0, int y1, DWORD rgb)
{
    DWORD r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;

    for (int y = max(y0, 0); y < min(y1, c->h); y++)
    {
        for (int x = 0; x < c->w; x++)
        {
            DWORD a = c->bits[y * c->w + x] & 0xFF;

            if (!a)
                continue;

            DWORD* d = &img->pixels[y * img->w + x];
            DWORD ia = 255 - a;
            DWORD da = (*d >> 24) & 0xFF, dr = (*d >> 16) & 0xFF, dg = (*d >> 8) & 0xFF, db = *d & 0xFF;

            *d = ((a + da * ia / 255) << 24) | ((r * a / 255 + dr * ia / 255) << 16) |
                ((g * a / 255 + dg * ia / 255) << 8) | (b * a / 255 + db * ia / 255);
        }
    }
}

/* a small filled triangle pointing left (dir -1) or right (dir 1), antialiased by 4x4 supersampling */

/* called once per presented frame; game_frame = the game delivered a new frame */
POQHD_IMAGE* poqhd_fps_image(BOOL game_frame, float scale)
{
    if (game_frame)
        g_fps_frames++;

    DWORD now = GetTickCount();

    if (now - g_fps_tick >= 1000)
    {
        int fps = (int)(g_fps_frames * 1000 / (now - g_fps_tick ? now - g_fps_tick : 1));

        g_fps_tick = now;
        g_fps_frames = 0;

        if (g_poqhd.fps && (fps != g_fps_shown || g_fps_img.scale != scale))
        {
            int font_px = (int)(22 * scale);
            int w = font_px * 5, h = (int)(font_px * 1.5f);
            TEXTCANVAS c;

            g_fps_shown = fps;
            g_fps_img.scale = scale;

            if (poqhd_image_alloc(&g_fps_img, w, h) && poqhd_canvas_begin(&c, w, h))
            {
                for (int i = 0; i < w * h; i++)
                    g_fps_img.pixels[i] = 0xA0000000;

                HFONT font = poqhd_font(font_px, FW_BOLD);
                HGDIOBJ old_font = SelectObject(c.dc, font);
                WCHAR text[16];
                RECT rc = { 0, 0, w, h };

                _snwprintf(text, 16, L"%d fps", fps);
                DrawTextW(c.dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                poqhd_canvas_blend(&c, &g_fps_img, 0, h, 0x80FF80);

                SelectObject(c.dc, old_font);
                DeleteObject(font);
                poqhd_canvas_end(&c);
                g_fps_img.serial++;
            }
        }
    }

    return g_poqhd.fps && g_fps_img.pixels ? &g_fps_img : NULL;
}
