/*
 * PoqHD text: the game's text drawn as text, from a font, at the screen's
 * resolution (GPU drawing).
 *
 * All of the game's text goes through Gfx3D's CFontBuffer: Paint draws a
 * character's bitmap, GetCxFont gives its advance. Here
 *  - Paint: each character painted is followed as part of the line being
 *    drawn (poqhd_hdart.c makes the line a record of the buffer it is drawn
 *    into, which the renderer draws with DirectWrite, poqhd_dwrite.cpp);
 *    the game still paints it into its own buffer, as before;
 *  - GetCxFont: the advances are those of the font the text is drawn in,
 *    so the game lays out, aligns and boxes the real text;
 *  - the size: the font's CJK characters as large as the game font's,
 *    measured from its files (font\*.fnt).
 * Without GPU drawing, or with hdtext off (it switches at once, from any
 * settings that change it), the game's text is its own bitmap font.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "core.h"
#include "poqhd.h"
#include "poqhd_dwrite.h"

/* CFontBuffer::Paint(DBUF* dst, x, y, WORD ch, fg, edge, mode, const GRECT* clip, font_index) - __thiscall, ret 24h */
typedef int(__fastcall* FONTPAINTPROC)(
    void* self, void* edx, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, int* clip, int font);

static FONTPAINTPROC g_font_paint_orig;

/*
 * The game's fonts (font\*.fnt): a 0xB4 byte head (cell height at 0x66, a
 * row's bytes at 0x68, a character's bytes at 0x69), then a bitmap per UTF-16
 * code (rows of bits, 0 where there is ink), the last 0x20000 bytes two per
 * code, the first its advance.
 */
#define FONT_HEAD 0xB4

/*
 * The text drawn in place of the game's font has its CJK characters as large,
 * where they are in the cell: the ink of the common ones together, the body of
 * the script.
 */
static const WCHAR g_cjk_body[] = L"国经验的一是了我人有在中大不这上们来到说时要就出会可也你对生能而子那得于着下自之年过发后作里用道行所然家种事成方多经么去法学如都同现当没动面起看定天分还进好小部其些主样理心她本前开但因只从想实";

/* by the game's font's cell height, made at init (read by any thread) */
static float g_em[64];

/* the rows a character's ink is on in a font file (top, bottom: past the last) */
static BOOL font_rows(HANDLE h, int row, int bytes, int ch, int* top, int* bottom)
{
    BYTE bits[256];
    DWORD got = 0;
    int rows = bytes / row, ink = 0, all = 0;

    if (SetFilePointer(h, FONT_HEAD + ch * bytes, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER ||
        !ReadFile(h, bits, bytes, &got, NULL) || got != (DWORD)bytes)
        return FALSE;

    /* the cell is mostly blank: what there is less of is ink */
    for (int j = 0; j < bytes; j++)
        for (int b = 0; b < 8; b++)
            all++, ink += !(bits[j] >> b & 1);

    BOOL zero_ink = ink * 2 < all;

    *top = *bottom = -1;

    for (int r = 0; r < rows; r++)
    {
        BOOL any = FALSE;

        for (int c = 0; c < row; c++)
            any |= zero_ink ? bits[r * row + c] != 0xFF : bits[r * row + c] != 0;

        if (any && *top < 0)
            *top = r;

        if (any)
            *bottom = r + 1;
    }

    return *top >= 0;
}

/* a font file's cell height (0: none) and the rows the ink of its CJK characters is on (top, bottom: past the last) */
static int font_file_ink(const char* name, int* top, int* bottom)
{
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    char* slash = n && n < MAX_PATH ? strrchr(path, '\\') : NULL;

    if (!slash || (size_t)(slash - path) + 6 + strlen(name) >= MAX_PATH)
        return 0;

    sprintf(slash + 1, "font\\%s", name);

    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);

    if (h == INVALID_HANDLE_VALUE)
        return 0;

    BYTE head[FONT_HEAD];
    DWORD got = 0, size = GetFileSize(h, NULL);
    int cell = 0;

    *top = 255;
    *bottom = -1;

    if (ReadFile(h, head, sizeof(head), &got, NULL) && got == sizeof(head) && head[0x68] && head[0x69] &&
        size > FONT_HEAD + 0x10000u * head[0x69])
    {
        for (const WCHAR* c = g_cjk_body; *c; c++)
        {
            int t, b;

            if (font_rows(h, head[0x68], head[0x69], *c, &t, &b))
            {
                *top = min(*top, t);
                *bottom = max(*bottom, b);
            }
        }

        if (*bottom > *top)
            cell = *(WORD*)(head + 0x66);
    }

    CloseHandle(h);
    return cell;
}

float poqhd_text_em(int cell)
{
    return cell > 0 && cell < 64 ? g_em[cell] : 0;
}

/* CFontBuffer::GetCxFont(ch, font index) - __thiscall, ret 8: a character's advance, what the game lays its text out by */
typedef int(__fastcall* FONTCXPROC)(void* self, void* edx, int ch, int font);
static FONTCXPROC g_font_cx_orig;

/* the cell height of a CFontBuffer's font (-1: its current one), 0: none */
static int font_cell(void* self, int font)
{
    int fi = font == -1 ? *(int*)((BYTE*)self + 0x870) : font;

    return fi >= 0 && fi < 4 ? *(WORD*)((BYTE*)self + fi * 0xB4 + 0x8A) : 0;
}
/*
 * GPU drawing: the game lays its text out for the font it is drawn in (the
 * advances of its characters in it, to whole pixels), so its lines, their
 * alignment and the boxes made for them are those of that text.
 */
static int __fastcall poqhd_font_cx(void* self, void* edx, int ch, int font)
{
    static BYTE* adv[64];    /* by cell height: advance + 1, 0 not known yet */
    int cell = font_cell(self, font);
    float em = poqhd_gpu_draw() && g_poqhd.hdtext && ch > 0 && ch < 0x10000 ? poqhd_text_em(cell) : 0;

    if (em <= 0)
        return g_font_cx_orig(self, edx, ch, font);

    if (!adv[cell] && !(adv[cell] = calloc(0x10000, 1)))
        return g_font_cx_orig(self, edx, ch, font);

    BYTE* a = &adv[cell][ch];

    if (!*a)
    {
        float w = poqhd_dw_advance(ch, em);

        *a = w < 0 ? 255 : (BYTE)(min((int)(w + 0.5f), 253) + 1);
    }

    return *a == 255 ? g_font_cx_orig(self, edx, ch, font) : *a - 1;
}

/*
 * GPU drawing: the character is part of the line of text being drawn (a
 * record of the buffer it is painted into, drawn by the renderer as text of
 * its own). The game paints it as it does (its buffer is the game's).
 */
static int __fastcall poqhd_font_paint(
    void* self, void* edx, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, int* clip, int font)
{
    if (!poqhd_gpu_draw() || !g_poqhd.hdtext)
        return g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);

    poqhd_hdart_text_begin();
    poqhd_hdart_text_char_start();

    int r = g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);
    int adv = g_font_cx_orig ? poqhd_font_cx(self, edx, ch & 0xFFFF, font) : r;

    poqhd_hdart_text_char(dst, x, y, ch & 0xFFFF, fg, adv, font_cell(self, font));
    poqhd_hdart_text_end();
    return r;
}

/* an export's incremental link thunk (E9 rel32) sent to hook: where it went, NULL if it is not one */
static void* poqhd_redirect_thunk(BYTE* thunk, void* hook)
{
    return thunk && thunk[0] == 0xE9 ? poqhd_patch_rel32(thunk, hook) : NULL;
}

void poqhd_text_init()
{
    HMODULE gfx = poqhd_gfx_module();
    BYTE* paint = gfx ? (BYTE*)GetProcAddress(gfx, "?Paint@CFontBuffer@@QAEHPAVDBUF@@HHHHHKPBVGRECT@@H@Z") : NULL;

    if (!paint)
    {
        poqhd_log("text: CFontBuffer::Paint not found\n");
        return;
    }

    g_font_paint_orig = (FONTPAINTPROC)poqhd_redirect_thunk(paint, (void*)poqhd_font_paint);

    /* the advances the game lays its text out by (every call goes through the export's thunk) */
    BYTE* cx = (BYTE*)GetProcAddress(gfx, "?GetCxFont@CFontBuffer@@UAEHHH@Z");

    g_font_cx_orig = cx ? (FONTCXPROC)poqhd_redirect_thunk(cx, (void*)poqhd_font_cx) : NULL;

    /* the game's fonts' sizes, before either thread asks */
    static const char* const files[] = { "13Point.fnt", "16Point.fnt", "24Point.fnt" };
    float ink_h;

    if (poqhd_dw_init(g_poqhd.text_font, g_poqhd.text_weight) && poqhd_dw_ref(g_cjk_body, &ink_h))
    {
        for (int i = 0; i < 3; i++)
        {
            int top, bottom, cell = font_file_ink(files[i], &top, &bottom);

            /* the first file of a height */
            if (cell > 0 && cell < 64 && !g_em[cell])
            {
                g_em[cell] = (bottom - top) / ink_h * g_poqhd.text_scale;
                poqhd_log("text: font %s: %d high, CJK on rows %d-%d\n", files[i], cell, top, bottom - 1);
            }
        }
    }

    poqhd_log("text: the game's text laid out %s\n", g_font_cx_orig ? "for the font it is drawn in" : "by its own font (GetCxFont not found)");

    poqhd_log("text: hook %s, font '%ls' scale %.2f weight %d\n",
        g_font_paint_orig ? "installed" : "FAILED", g_poqhd.text_font, g_poqhd.text_scale, g_poqhd.text_weight);
}
