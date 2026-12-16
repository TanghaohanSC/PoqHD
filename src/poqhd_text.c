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
 * The game's fonts (font\*.fnt): a 0xB4 byte head (height at 0x66, a row's
 * bytes at 0x68, a character's bytes at 0x69), then a bitmap per UTF-16 code
 * (rows of bits, 0 where there is ink), the last 0x20000 bytes two per code,
 * the first its advance.
 */
/* the rows a character's ink is on in a font file (top, bottom: past the last) */
static BOOL poqhd_font_rows(HANDLE h, int row, int bytes, int ch, int* top, int* bottom)
{
    BYTE bits[256];
    DWORD got = 0;
    int rows = bytes / row, ink = 0, all = 0;

    if (SetFilePointer(h, 0xB4 + ch * bytes, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER ||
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

BOOL poqhd_text_font_ref(int cell, POQHD_FONT_REF* out)
{
    static POQHD_FONT_REF refs[64];
    static BYTE tried[64];

    if (cell <= 0 || cell >= 64)
        return FALSE;

    if (!tried[cell])
    {
        static const char* const names[] = { "13Point.fnt", "16Point.fnt", "24Point.fnt" };
        char path[MAX_PATH];

        tried[cell] = 1;

        for (int i = 0; i < 3 && !refs[cell].ink_bottom; i++)
        {
            DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
            char* slash = n && n < MAX_PATH ? strrchr(path, '\\') : NULL;

            if (!slash || (size_t)(slash - path) + 6 + strlen(names[i]) >= MAX_PATH)
                continue;

            sprintf(slash + 1, "font\\%s", names[i]);

            HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            BYTE head[0xB4];
            DWORD got = 0, size = h != INVALID_HANDLE_VALUE ? GetFileSize(h, NULL) : 0;

            if (h == INVALID_HANDLE_VALUE)
                continue;

            if (ReadFile(h, head, sizeof(head), &got, NULL) && got == sizeof(head) && *(WORD*)(head + 0x66) == cell &&
                head[0x68] && head[0x69] && size > 0xB4 + 0x10000u * head[0x69])
            {
                POQHD_FONT_REF r = { 255, -1 };
                const WCHAR* body = POQHD_CJK_BODY;

                /* the CJK characters' ink together */
                for (int k = 0; body[k]; k++)
                {
                    int t, b;

                    if (poqhd_font_rows(h, head[0x68], head[0x69], body[k], &t, &b))
                    {
                        r.ink_top = min(r.ink_top, t);
                        r.ink_bottom = max(r.ink_bottom, b);
                    }
                }

                if (r.ink_bottom > r.ink_top)
                {
                    refs[cell] = r;
                    poqhd_log("text: font %s: %d high, CJK on rows %d-%d\n", names[i], cell, r.ink_top, r.ink_bottom - 1);
                }
            }

            CloseHandle(h);
        }
    }

    *out = refs[cell];
    return out->ink_bottom > 0;
}


/* CFontBuffer::GetCxFont(ch, font index) - __thiscall, ret 8: a character's advance, what the game lays its text out by */
typedef int(__fastcall* FONTCXPROC)(void* self, void* edx, int ch, int font);
static FONTCXPROC g_font_cx_orig;

float poqhd_text_em(int cell)
{
    static float em[64];
    static BYTE tried[64];
    POQHD_FONT_REF ref;
    float ink_h, ink_mid;

    if (cell <= 0 || cell >= 64)
        return 0;

    if (!tried[cell])
    {
        tried[cell] = 1;

        if (poqhd_text_font_ref(cell, &ref) && poqhd_dw_init(g_poqhd.text_font, g_poqhd.text_weight) &&
            poqhd_dw_ref(POQHD_CJK_BODY, &ink_h, &ink_mid))
            em[cell] = (ref.ink_bottom - ref.ink_top) / ink_h * g_poqhd.text_scale;
    }

    return em[cell];
}

/*
 * GPU drawing: the game lays its text out for the font it is drawn in (the
 * advances of its characters in it, to whole pixels), so its lines, their
 * alignment and the boxes made for them are those of that text.
 */
static int __fastcall poqhd_font_cx(void* self, void* edx, int ch, int font)
{
    static BYTE* adv[64];    /* by cell height: advance + 1, 0 not known yet */
    int fi = font == -1 ? *(int*)((BYTE*)self + 0x870) : font;
    int cell = fi >= 0 && fi < 4 ? *(WORD*)((BYTE*)self + fi * 0xB4 + 0x8A) : 0;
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

    int fi = font == -1 ? *(int*)((BYTE*)self + 0x870) : font;

    poqhd_hdart_text_begin();
    poqhd_hdart_text_char_start();

    int r = g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);
    int adv = g_font_cx_orig ? poqhd_font_cx(self, edx, ch & 0xFFFF, font) : r;

    poqhd_hdart_text_char(dst, x, y, ch & 0xFFFF, fg, adv, *(WORD*)((BYTE*)self + fi * 0xB4 + 0x8A));
    poqhd_hdart_text_end();
    return r;
}

/* Redirect an incremental-link thunk (E9 rel32) to hook, returns the original target */
static void* poqhd_redirect_thunk(BYTE* thunk, void* hook)
{
    if (!thunk || thunk[0] != 0xE9)
        return NULL;

    void* orig = thunk + 5 + *(int*)(thunk + 1);
    DWORD old_protect;

    VirtualProtect(thunk + 1, 4, PAGE_EXECUTE_READWRITE, &old_protect);
    *(int*)(thunk + 1) = (int)((BYTE*)hook - (thunk + 5));
    VirtualProtect(thunk + 1, 4, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), thunk, 5);

    return orig;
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

    /* the game's two fonts, before either thread asks */
    poqhd_text_em(13);
    poqhd_text_em(16);
    poqhd_log("text: the game's text laid out %s\n", g_font_cx_orig ? "for the font it is drawn in" : "by its own font (GetCxFont not found)");

    poqhd_log("text: hook %s, font '%ls' scale %.2f weight %d\n",
        g_font_paint_orig ? "installed" : "FAILED", g_poqhd.text_font, g_poqhd.text_scale, g_poqhd.text_weight);
}
