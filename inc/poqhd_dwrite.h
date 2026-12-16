/*
 * PoqHD text by DirectWrite (poqhd_dwrite.cpp): lays the game's lines of
 * text out in a real font and rasterises its glyphs, at the screen's size.
 * Render thread.
 */
#ifndef POQHD_DWRITE_H
#define POQHD_DWRITE_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
    int face;               /* the font it is in (fallback fonts are faces too) */
    int gid;                /* its glyph in that font */
    int ch;                 /* the character of the text it draws */
    float x, y;             /* its pen position from the text's start, y up from the baseline (pixels) */
} POQHD_DW_GLYPH;

/* the font (family, weight) the text is drawn in (any thread, once) */
BOOL poqhd_dw_init(const WCHAR* family, int weight);

/* the font's ascent and descent, per em (its line: ascent above the baseline, descent below) */
BOOL poqhd_dw_line(float* ascent, float* descent);

/* a character's advance in the font at em pixels, < 0: the font has none (any thread) */
float poqhd_dw_advance(int ch, float em);

/*
 * text laid out on one line at em pixels: its glyphs (at most max) and where
 * each character starts (char_x, n + 1: the last is the end); the number of
 * glyphs, -1 if it could not be laid out
 */
int poqhd_dw_layout(const WCHAR* text, int n, float em, POQHD_DW_GLYPH* out, int max, float* char_x);

/*
 * a glyph's coverage at em pixels, its pen at phase (0..1) of a pixel right of
 * a pixel's left edge on the baseline: w x h into buf (size bytes), its top
 * left pixel at left, top from that pixel
 */
BOOL poqhd_dw_raster(int face, int gid, float em, float phase, BYTE* buf, int size, int* w, int* h, int* left, int* top);

/* the ink of the CJK characters of body together in the font, per em: its height, its middle above the baseline (any thread) */
BOOL poqhd_dw_ref(const WCHAR* body, float* ink_h, float* ink_mid);

#ifdef __cplusplus
}
#endif

#endif
