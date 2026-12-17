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

/* "n fps" in light green on a dark box; the text drawn by GDI white on black, its coverage then in every channel */
static BOOL fps_draw(int fps, float scale)
{
    int font_px = (int)(22 * scale);
    int w = font_px * 5, h = (int)(font_px * 1.5f);
    BITMAPINFO bi = { { sizeof(bi.bmiHeader), w, -h, 1, 32 } };
    DWORD* cov = NULL;

    if (g_fps_img.w != w || g_fps_img.h != h || !g_fps_img.pixels)
    {
        free(g_fps_img.pixels);
        g_fps_img.pixels = calloc((size_t)w * h, 4);
        g_fps_img.w = g_fps_img.pixels ? w : 0;
        g_fps_img.h = g_fps_img.pixels ? h : 0;
    }

    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&cov, NULL, 0) : NULL;

    if (!bmp || !g_fps_img.pixels)
    {
        if (dc)
            DeleteDC(dc);

        return FALSE;
    }

    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    HFONT font = CreateFontW(-font_px, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, g_poqhd.text_font);
    HGDIOBJ old_font = SelectObject(dc, font);
    RECT rc = { 0, 0, w, h };
    WCHAR text[16];

    memset(cov, 0, (size_t)w * h * 4);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    _snwprintf(text, 16, L"%d fps", fps);
    DrawTextW(dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();

    /* 80FF80 by the coverage over black at A0 */
    for (int i = 0; i < w * h; i++)
    {
        DWORD a = cov[i] & 0xFF;

        g_fps_img.pixels[i] = ((a + 0xA0 * (255 - a) / 255) << 24) | ((0x80 * a / 255) << 16) | ((0xFF * a / 255) << 8) |
            (0x80 * a / 255);
    }

    SelectObject(dc, old_font);
    DeleteObject(font);
    SelectObject(dc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    return TRUE;
}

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

        if (g_poqhd.fps && (fps != g_fps_shown || g_fps_img.scale != scale) && fps_draw(fps, scale))
        {
            g_fps_shown = fps;
            g_fps_img.scale = scale;
            g_fps_img.serial++;
        }
    }

    return g_poqhd.fps && g_fps_img.pixels ? &g_fps_img : NULL;
}
