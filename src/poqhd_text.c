/*
 * PoqHD text: re-renders the engine's bitmap font text as vector text at the
 * native screen resolution.
 *
 * Glyphs are drawn by Gfx3D.dll CFontBuffer::Paint into 16bpp DBUFs: the
 * screen sized composition buffer (world, full screen windows, tooltips) or a
 * UI window's own buffer. Every glyph painted is recorded together with the
 * pixels of its cell before and after painting (its shadow pass and duplicate
 * pass are merged into the same record). A record is shown while its buffer
 * still contains exactly its painted pixels; the bitmap glyph is then removed
 * (restoring the background pixels) and a vector glyph drawn instead. Records
 * that stop matching are dropped, which also handles windows drawn over text.
 *
 *  - screen buffer text is validated against the primary surface by the
 *    render thread and drawn into a screen sized overlay,
 *  - UI window and tooltip text is taken by the UI layer code (poqhd_ui.c)
 *    when it snapshots the window, and drawn with that window's scaling.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"
#include "poqhd_dwrite.h"

/* CFontBuffer::Paint(DBUF* dst, x, y, WORD ch, fg, edge, mode, const GRECT* clip, font_index) - __thiscall, ret 24h */
typedef int(__fastcall* FONTPAINTPROC)(
    void* self, void* edx, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, int* clip, int font);

/* DBUF virtuals: +44h Prepare(GRECT*) -> pixels, +48h Unprepare() */
typedef BYTE* (__fastcall* DBUFPREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef int(__fastcall* DBUFUNPREPAREPROC)(BYTE* self, void* edx);

#define BOX 20                  /* snapshot box edge, covers a 16px cell plus its 1px shadow */
#define MAX_RECORDS 4096
#define HASH_SIZE 16384
#define DROP_AFTER_FAILS 30
#define WINDOW_DROP_AFTER_FAILS 600   /* window text is kept through animations and overlaps */

/* a glyph counts as present if at most 1/8 of the pixels it painted were changed since (neighbours overlap) */
#define MATCH_TOLERANCE(painted) ((painted) / 8)

typedef struct
{
    BOOL used;
    BYTE* owner;                /* DBUF the glyph was painted into */
    WCHAR key_ch;               /* character and colour of the first pass, part of the key */
    WORD key_fg;
    BOOL screen;                /* owner is the screen composition buffer */
    DWORD claimed;              /* tooltip text: validated only when a tooltip shows it (tooltips cache their text) */
    DWORD seq;
    int x, y;                   /* main glyph position (owner coordinates) */
    int bx, by, bw, bh;         /* snapshot box (owner coordinates) */
    WCHAR ch;
    int cell_w, cell_h;
    WORD fg;                    /* main glyph colour (RGB565) */
    WORD shadow;                /* shadow colour, valid if has_shadow */
    BOOL has_shadow;
    short ink_cx2;              /* ink centre of the main glyph relative to x, half pixels */
    BOOL has_ink;
    int ink_w;
    int fails;
    BOOL visible;               /* matched the primary on the last check */
    WORD before[BOX * BOX];
    WORD after[BOX * BOX];
} GLYPHREC;

static FONTPAINTPROC g_font_paint_orig;
static CRITICAL_SECTION g_cs;
static GLYPHREC* g_recs;
static int g_last_rec = -1;     /* last record touched by the game thread, for merging */
static BOOL g_enabled;
static int g_screen_w, g_screen_h;
static LONG g_dirty;            /* overlay content must be rebuilt */
static DWORD g_seq;

static int g_hash[HASH_SIZE];   /* (owner, x, y) of the snapshot box -> record index + 1 */

/* ---------- glyph records (game thread) ---------- */

static unsigned poqhd_hash(BYTE* owner, int x, int y, WCHAR ch)
{
    return ((unsigned)x * 73856093u ^ (unsigned)y * 19349663u ^ (unsigned)(DWORD)owner * 83492791u ^ (unsigned)ch * 2654435761u) & (HASH_SIZE - 1);
}

static int poqhd_find(BYTE* owner, int bx, int by, WCHAR ch, WORD fg)
{
    unsigned h = poqhd_hash(owner, bx, by, ch);

    for (int i = 0; i < HASH_SIZE; i++)
    {
        int idx = g_hash[(h + i) & (HASH_SIZE - 1)];

        if (idx == 0)
            return -1;

        GLYPHREC* r = &g_recs[idx - 1];

        if (r->used && r->owner == owner && r->bx == bx && r->by == by && r->key_ch == ch && r->key_fg == fg)
            return idx - 1;
    }

    return -1;
}

static void poqhd_hash_rebuild()
{
    memset(g_hash, 0, sizeof(g_hash));

    for (int i = 0; i < MAX_RECORDS; i++)
    {
        if (!g_recs[i].used)
            continue;

        unsigned h = poqhd_hash(g_recs[i].owner, g_recs[i].bx, g_recs[i].by, g_recs[i].key_ch);

        while (g_hash[h])
            h = (h + 1) & (HASH_SIZE - 1);

        g_hash[h] = i + 1;
    }
}

/*
 * Records are keyed by position, character and colour: tooltips cache their
 * text and only repaint glyphs that changed, so every line shown at a place
 * keeps its own record. When the table is full the oldest tooltip record goes.
 */
static int poqhd_alloc(BYTE* owner, int bx, int by, WCHAR ch, WORD fg)
{
    int idx = poqhd_find(owner, bx, by, ch, fg);

    if (idx >= 0)
        return idx;

    int free_idx = -1, oldest = -1;

    for (int i = 0; i < MAX_RECORDS && free_idx < 0; i++)
    {
        if (!g_recs[i].used)
            free_idx = i;
        else if (g_recs[i].claimed && (oldest < 0 || g_recs[i].seq < g_recs[oldest].seq))
            oldest = i;
    }

    if (free_idx < 0 && oldest >= 0)
    {
        g_recs[oldest].used = FALSE;
        poqhd_hash_rebuild();
        g_last_rec = -1;
        free_idx = oldest;
    }

    for (int i = free_idx; i >= 0 && i < MAX_RECORDS; i = MAX_RECORDS)
    {
        if (!g_recs[i].used)
        {
            g_recs[i].used = TRUE;
            g_recs[i].owner = owner;
            g_recs[i].bx = bx;
            g_recs[i].by = by;
            g_recs[i].key_ch = ch;
            g_recs[i].key_fg = fg;

            unsigned h = poqhd_hash(owner, bx, by, ch);

            while (g_hash[h] > 0)
                h = (h + 1) & (HASH_SIZE - 1);

            g_hash[h] = i + 1;
            return i;
        }
    }

    return -1;
}

static void poqhd_snapshot(BYTE* pixels, int pitch, GLYPHREC* r, WORD* out)
{
    for (int j = 0; j < r->bh; j++)
        memcpy(out + j * BOX, pixels + (r->by + j) * pitch + r->bx * 2, r->bw * 2);
}

/* which buffers text is tracked in, and their size */
static BOOL poqhd_text_target(BYTE* dbuf, int* w, int* h, BOOL* screen)
{
    if (!dbuf || dbuf[0x40] != 16 || *(short*)(dbuf + 0x5A) != 1 || g_screen_w <= 0)
        return FALSE;

    int pitch = *(int*)(dbuf + 0x5C);

    /* composition buffer: one row per screen line */
    if (pitch == g_screen_w * 2)
    {
        *w = g_screen_w;
        *h = g_screen_h;
        *screen = TRUE;
        return TRUE;
    }

    /* a UI window's own buffer, only tracked while windows are drawn as layers */
    if (poqhd_ui_layered())
    {
        *w = pitch / 2;
        *h = *(int*)(dbuf + 0x60);

        /* the DirectDraw backed screen buffer (CDD) leaves its height field empty, use the clip rect */
        if (*h <= 0)
            *h = *(int*)(dbuf + 0x10);
        *screen = FALSE;
        return *w > 0 && *h > 0;
    }

    return FALSE;
}

static int __fastcall poqhd_font_track(
    void* self, void* edx, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, int* clip, int font);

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
    float em = poqhd_gpu_draw() && ch > 0 && ch < 0x10000 ? poqhd_text_em(cell) : 0;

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
    if (!poqhd_gpu_draw())
        return poqhd_font_track(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);

    int fi = font == -1 ? *(int*)((BYTE*)self + 0x870) : font;

    poqhd_hdart_text_begin();
    poqhd_hdart_text_char_start();

    int r = g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);
    int adv = g_font_cx_orig ? poqhd_font_cx(self, edx, ch & 0xFFFF, font) : r;

    poqhd_hdart_text_char(dst, x, y, ch & 0xFFFF, fg, adv, *(WORD*)((BYTE*)self + fi * 0xB4 + 0x8A));
    poqhd_hdart_text_end();
    return r;
}

/* the glyph tracked by its pixels: what it painted over, what it painted */
static int __fastcall poqhd_font_track(
    void* self, void* edx, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, int* clip, int font)
{
    int tw, th;
    BOOL screen;

    BOOL tracked = g_enabled && poqhd_text_target(dst, &tw, &th, &screen);

    if (!tracked)
        return g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);

    int fi = font == -1 ? *(int*)((BYTE*)self + 0x870) : font;
    BYTE* fdesc = (BYTE*)self + fi * 0xB4;
    int cell_w = *(BYTE*)(fdesc + 0x8C) * 8;
    int cell_h = *(WORD*)(fdesc + 0x8A);

    BYTE* pixels = ((DBUFPREPAREPROC)(*(void***)dst)[0x44 / 4])(dst, NULL, NULL);
    int pitch = *(int*)(dst + 0x5C);

    if (!pixels || cell_w > BOX - 3 || cell_h > BOX - 3)
    {
        if (pixels)
            ((DBUFUNPREPAREPROC)(*(void***)dst)[0x48 / 4])(dst, NULL);

        return g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);
    }

    EnterCriticalSection(&g_cs);

    /* the shadow is painted first at (x+1,y+1), then the glyph at (x,y); each pass is issued twice */
    GLYPHREC* r = g_last_rec >= 0 ? &g_recs[g_last_rec] : NULL;
    BOOL merge =
        r && r->used && r->owner == dst && r->ch == (WCHAR)ch &&
        ((r->x == x && r->y == y) || (r->x == x + 1 && r->y == y + 1));

    if (!merge)
    {
        int bx = x - 2, by = y - 2;

        if (bx < 0 || by < 0 || bx + BOX > tw || by + BOX > th)
        {
            g_last_rec = -1;
            LeaveCriticalSection(&g_cs);
            ((DBUFUNPREPAREPROC)(*(void***)dst)[0x48 / 4])(dst, NULL);
            return g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);
        }

        int idx = poqhd_alloc(dst, bx, by, (WCHAR)ch, (WORD)fg);
        g_last_rec = idx;

        if (idx >= 0)
        {
            r = &g_recs[idx];
            r->screen = screen;
            r->claimed = 0;
            r->bw = BOX;
            r->bh = BOX;
            r->x = x;
            r->y = y;
            r->ch = (WCHAR)ch;
            r->cell_w = cell_w;
            r->cell_h = cell_h;
            r->fg = (WORD)fg;
            r->has_shadow = FALSE;
            r->fails = 0;
            poqhd_snapshot(pixels, pitch, r, r->before);
        }
        else
        {
            r = NULL;
        }
    }
    else if (r->x == x + 1 && r->y == y + 1)
    {
        /* main glyph after its shadow */
        r->shadow = r->fg;
        r->has_shadow = TRUE;
        r->x = x;
        r->y = y;
        r->fg = (WORD)fg;
    }

    LeaveCriticalSection(&g_cs);

    int ret = g_font_paint_orig(self, edx, dst, x, y, ch, fg, edge, mode, clip, font);

    if (r)
    {
        EnterCriticalSection(&g_cs);

        if (r->used)
        {
            poqhd_snapshot(pixels, pitch, r, r->after);
            r->fails = 0;
            r->seq = ++g_seq;

            int minx = BOX, maxx = -1;

            for (int j = 0; j < r->bh; j++)
                for (int k = 0; k < r->bw; k++)
                    if (r->before[j * BOX + k] != r->after[j * BOX + k])
                    {
                        if (k < minx) minx = k;
                        if (k > maxx) maxx = k;
                    }

            /* the shadow adds one column on the right */
            if (r->has_shadow && maxx > minx)
                maxx--;

            r->has_ink = maxx >= 0;
            r->ink_w = r->has_ink ? maxx - minx + 1 : 0;
            r->ink_cx2 = (short)(r->has_ink ? (minx + maxx) + 2 * (r->bx - r->x) : 0);
            InterlockedExchange(&g_dirty, TRUE);
        }

        LeaveCriticalSection(&g_cs);
    }

    ((DBUFUNPREPAREPROC)(*(void***)dst)[0x48 / 4])(dst, NULL);

    return ret;
}

/*
 * Neighbouring glyphs overlap (a glyph's shadow paints over the previous
 * glyph's edge), so records are checked and undone newest first: undoing a
 * glyph restores the pixels the previous one left, making its check exact.
 */
static int g_order[MAX_RECORDS];

static int poqhd_cmp_seq_desc(const void* a, const void* b)
{
    DWORD sa = g_recs[*(const int*)a].seq, sb = g_recs[*(const int*)b].seq;
    return sa < sb ? 1 : sa > sb ? -1 : 0;
}

DWORD poqhd_text_seq()
{
    return g_seq;
}

/*
 * Takes the glyphs of owner inside the rect (ox, oy, w, h) that are intact in
 * pixels (a copy of that rect, pitch in pixels): their bitmap glyph is erased
 * from pixels and they are returned in rect coordinates. Glyphs that no longer
 * match are dropped. With min_seq only glyphs painted since then are taken and
 * all taken glyphs are removed (tooltips are repainted every frame).
 */
int poqhd_text_take(
    BYTE* owner, int ox, int oy, int w, int h, WORD* pixels, int pitch, DWORD min_seq, POQHD_GLYPH* out, int max)
{
    if (!g_enabled || !g_recs)
        return 0;

    int n = 0;
    BOOL removed = FALSE;

    EnterCriticalSection(&g_cs);

    int cand = 0;

    for (int i = 0; i < MAX_RECORDS; i++)
    {
        GLYPHREC* r = &g_recs[i];

        if (r->used && r->owner == owner)
            g_order[cand++] = i;
    }

    qsort(g_order, cand, sizeof(int), poqhd_cmp_seq_desc);

    for (int c = 0; c < cand; c++)
    {
        GLYPHREC* r = &g_recs[g_order[c]];

        if (r->bx < ox || r->by < oy || r->bx + r->bw > ox + w || r->by + r->bh > oy + h)
        {
            continue;
        }

        int painted = 0, bad = 0;

        for (int j = 0; j < r->bh; j++)
        {
            WORD* p = pixels + (r->by - oy + j) * pitch + (r->bx - ox);

            for (int k = 0; k < r->bw; k++)
            {
                int o = j * BOX + k;

                if (r->before[o] != r->after[o])
                {
                    painted++;
                    bad += p[k] != r->after[o];
                }
            }
        }

        BOOL match = painted > 0 && bad <= MATCH_TOLERANCE(painted);

        if (match && n < max)
        {
            r->fails = 0;

            /* erase the bitmap glyph where it is still there; changed pixels belong to whatever drew over it */
            for (int j = 0; j < r->bh; j++)
            {
                WORD* p = pixels + (r->by - oy + j) * pitch + (r->bx - ox);

                for (int k = 0; k < r->bw; k++)
                {
                    int o = j * BOX + k;

                    if (r->before[o] != r->after[o] && p[k] == r->after[o])
                        p[k] = r->before[o];
                }
            }

            POQHD_GLYPH* g = &out[n++];
            g->x = (short)(r->x - ox);
            g->y = (short)(r->y - oy);
            g->ch = r->ch;
            g->fg = r->fg;
            g->shadow = r->shadow;
            g->has_shadow = (BYTE)r->has_shadow;
            g->cell_h = (BYTE)r->cell_h;
            g->ink_cx2 = r->ink_cx2;
            g->has_ink = (BYTE)r->has_ink;
            g->ink_w = (BYTE)r->ink_w;

            /* tooltip text: kept, hidden from the screen overlay */
            if (min_seq)
                r->claimed = GetTickCount() | 1;
        }
        /*
         * Tooltip text (min_seq) that does not match is kept: it belongs to another
         * line shown at this place and may be shown again from the tooltip's cache.
         */
        else if (!min_seq && painted > 0 && ++r->fails <= WINDOW_DROP_AFTER_FAILS)
        {
            /*
             * Not shown this time (window animating, something over it). Window
             * buffers keep their text without repainting it, so the record is
             * kept and the glyph comes back as soon as it matches again.
             */
        }
        else if (!min_seq)
        {
            r->used = FALSE;
            removed = TRUE;
        }
    }

    if (removed)
    {
        poqhd_hash_rebuild();
        g_last_rec = -1;
    }

    LeaveCriticalSection(&g_cs);

    return n;
}

/* drops records of window buffers that are not drawn as layers anymore */
void poqhd_text_retain(BYTE** owners, int n)
{
    if (!g_enabled || !g_recs)
        return;

    BOOL removed = FALSE;

    EnterCriticalSection(&g_cs);

    for (int i = 0; i < MAX_RECORDS; i++)
    {
        GLYPHREC* r = &g_recs[i];

        if (!r->used || r->screen)
            continue;

        BOOL keep = FALSE;

        for (int j = 0; j < n && !keep; j++)
            keep = r->owner == owners[j];

        if (!keep)
        {
            r->used = FALSE;
            removed = TRUE;
        }
    }

    if (removed)
    {
        poqhd_hash_rebuild();
        g_last_rec = -1;
    }

    LeaveCriticalSection(&g_cs);
}

/* ---------- vector glyph rasterizer (render thread) ---------- */

typedef struct GLYPHBMP
{
    struct GLYPHBMP* next;
    WCHAR ch;
    int size;
    int w, h;                   /* coverage bitmap size */
    int ox, oy;                 /* offset of the bitmap relative to the cell origin */
    BYTE* cov;
} GLYPHBMP;

#define GLYPH_CACHE_BUCKETS 4096
#define RASTER 256
#define MAX_FONT_PX 200

static GLYPHBMP* g_glyph_cache[GLYPH_CACHE_BUCKETS];
static HDC g_raster_dc;
static DWORD* g_raster_bits;
static HFONT g_fonts[MAX_FONT_PX];
static HFONT g_fonts_narrow[MAX_FONT_PX];  /* same font condensed, for the engine's narrow latin glyphs */
static RECT g_font_ref[MAX_FONT_PX];    /* ink of a full-width reference glyph, relative to the TextOut origin */

/* full-width glyphs advance 14px in the engine's 16px cells */
#define CJK_ADVANCE 0.875f

static BOOL poqhd_raster_init()
{
    if (g_raster_dc)
        return TRUE;

    BITMAPINFO bmi = { 0 };
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = RASTER;
    bmi.bmiHeader.biHeight = -RASTER;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    g_raster_dc = CreateCompatibleDC(NULL);
    HBITMAP bmp = CreateDIBSection(g_raster_dc, &bmi, DIB_RGB_COLORS, (void**)&g_raster_bits, NULL, 0);

    if (!g_raster_dc || !bmp)
        return FALSE;

    SelectObject(g_raster_dc, bmp);
    SetBkMode(g_raster_dc, TRANSPARENT);
    SetTextColor(g_raster_dc, RGB(255, 255, 255));
    SetTextAlign(g_raster_dc, TA_TOP | TA_LEFT);
    return TRUE;
}

/* draws ch at (pad,pad) and returns the ink bounding box */
static BOOL poqhd_raster(WCHAR ch, RECT* ink)
{
    memset(g_raster_bits, 0, RASTER * RASTER * 4);
    TextOutW(g_raster_dc, RASTER / 4, RASTER / 4, &ch, 1);
    GdiFlush();

    ink->left = RASTER; ink->top = RASTER; ink->right = -1; ink->bottom = -1;

    for (int y = 0; y < RASTER; y++)
    {
        for (int x = 0; x < RASTER; x++)
        {
            if (g_raster_bits[y * RASTER + x] & 0xFF)
            {
                if (x < ink->left) ink->left = x;
                if (x > ink->right) ink->right = x;
                if (y < ink->top) ink->top = y;
                if (y > ink->bottom) ink->bottom = y;
            }
        }
    }

    return ink->right >= 0;
}

static HFONT poqhd_font(int size)
{
    if (size <= 0 || size >= MAX_FONT_PX)
        return NULL;

    if (g_fonts[size])
        return g_fonts[size];

    g_fonts[size] = CreateFontW(
        -size, 0, 0, 0, g_poqhd.text_weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, g_poqhd.text_font);

    SelectObject(g_raster_dc, g_fonts[size]);
    RECT ink;

    if (poqhd_raster(0x56FD /* 国 */, &ink))
        OffsetRect(&ink, -RASTER / 4, -RASTER / 4);
    else
        SetRect(&ink, 0, 0, size, size);

    g_font_ref[size] = ink;

    TEXTMETRICW tm;
    SelectObject(g_raster_dc, g_fonts[size]);

    if (GetTextMetricsW(g_raster_dc, &tm) && tm.tmAveCharWidth > 0)
    {
        g_fonts_narrow[size] = CreateFontW(
            -size, (int)(tm.tmAveCharWidth * 0.85f + 0.5f), 0, 0, g_poqhd.text_weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, g_poqhd.text_font);
    }

    return g_fonts[size];
}

static GLYPHBMP* poqhd_glyph(WCHAR ch, int size, int cell_px)
{
    unsigned b = ((unsigned)ch * 31u + (unsigned)size) & (GLYPH_CACHE_BUCKETS - 1);

    for (GLYPHBMP* g = g_glyph_cache[b]; g; g = g->next)
    {
        if (g->ch == ch && g->size == size)
            return g;
    }

    HFONT font = poqhd_font(size);

    if (!font)
        return NULL;

    SelectObject(g_raster_dc, ch < 0x2E80 && g_fonts_narrow[size] ? g_fonts_narrow[size] : font);

    GLYPHBMP* g = calloc(1, sizeof(GLYPHBMP));
    g->ch = ch;
    g->size = size;

    RECT ink;

    if (poqhd_raster(ch, &ink))
    {
        g->w = ink.right - ink.left + 1;
        g->h = ink.bottom - ink.top + 1;
        g->cov = malloc(g->w * g->h);

        for (int y = 0; y < g->h; y++)
            for (int x = 0; x < g->w; x++)
                g->cov[y * g->w + x] = (BYTE)(g_raster_bits[(ink.top + y) * RASTER + ink.left + x] & 0xFF);

        /*
         * All glyphs share the TextOut origin that centres the reference
         * glyph's ink in a full-width advance box (advance x cell height),
         * keeping each glyph's natural bearing relative to it.
         */
        RECT* ref = &g_font_ref[size];
        float box_w = cell_px * CJK_ADVANCE;
        int origin_x = (int)((box_w - (ref->right - ref->left + 1)) / 2) - ref->left;
        int origin_y = (cell_px - (ref->bottom - ref->top + 1)) / 2 - ref->top;

        g->ox = origin_x + (ink.left - RASTER / 4);
        g->oy = origin_y + (ink.top - RASTER / 4);
    }

    g->next = g_glyph_cache[b];
    g_glyph_cache[b] = g;
    return g;
}

static void poqhd_blend_px(DWORD* row, int px, DWORD a, DWORD r, DWORD gr, DWORD b)
{
    /* premultiplied "over" */
    DWORD d = row[px];
    DWORD ia = 255 - a;
    DWORD da = ((d >> 24) * ia + 127) / 255 + a;
    DWORD dr = (((d >> 16) & 0xFF) * ia + r * a + 127) / 255;
    DWORD dg = (((d >> 8) & 0xFF) * ia + gr * a + 127) / 255;
    DWORD db = ((d & 0xFF) * ia + b * a + 127) / 255;

    row[px] = (da << 24) | (dr << 16) | (dg << 8) | db;
}

/* draws the glyph squeezed horizontally to out_w pixels (area averaged), ink left at x */
static void poqhd_blend_squeezed(DWORD* buf, int bw, int bh, GLYPHBMP* g, int x, int y, int out_w, WORD c565)
{
    DWORD r = ((c565 >> 11) & 0x1F) * 255 / 31;
    DWORD gr = ((c565 >> 5) & 0x3F) * 255 / 63;
    DWORD b = (c565 & 0x1F) * 255 / 31;
    float f = (float)g->w / out_w;

    y += g->oy;

    for (int j = 0; j < g->h; j++)
    {
        int py = y + j;

        if (py < 0 || py >= bh)
            continue;

        DWORD* row = buf + py * bw;
        BYTE* cov = g->cov + j * g->w;

        for (int i = 0; i < out_w; i++)
        {
            int px = x + i;

            if (px < 0 || px >= bw)
                continue;

            float s0 = i * f, s1 = (i + 1) * f, sum = 0;

            for (int k = (int)s0; k < (int)ceilf(s1) && k < g->w; k++)
            {
                float lo = max(s0, (float)k), hi = min(s1, (float)(k + 1));
                sum += cov[k] * (hi - lo);
            }

            DWORD a = (DWORD)(sum / f + 0.5f);

            if (a)
                poqhd_blend_px(row, px, min(a, 255), r, gr, b);
        }
    }
}

static void poqhd_blend(DWORD* buf, int bw, int bh, GLYPHBMP* g, int x, int y, WORD c565)
{
    if (!g->cov)
        return;

    DWORD r = ((c565 >> 11) & 0x1F) * 255 / 31;
    DWORD gr = ((c565 >> 5) & 0x3F) * 255 / 63;
    DWORD b = (c565 & 0x1F) * 255 / 31;

    x += g->ox;
    y += g->oy;

    for (int j = 0; j < g->h; j++)
    {
        int py = y + j;

        if (py < 0 || py >= bh)
            continue;

        DWORD* row = buf + py * bw;

        for (int i = 0; i < g->w; i++)
        {
            int px = x + i;
            DWORD a = g->cov[j * g->w + i];

            if (!a || px < 0 || px >= bw)
                continue;

            /* premultiplied "over" */
            DWORD d = row[px];
            DWORD ia = 255 - a;
            DWORD da = ((d >> 24) * ia + 127) / 255 + a;
            DWORD dr = (((d >> 16) & 0xFF) * ia + r * a + 127) / 255;
            DWORD dg = (((d >> 8) & 0xFF) * ia + gr * a + 127) / 255;
            DWORD db = ((d & 0xFF) * ia + b * a + 127) / 255;

            row[px] = (da << 24) | (dr << 16) | (dg << 8) | db;
        }
    }
}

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

/* draws glyphs (logical coordinates) into a premultiplied BGRA buffer at scale, offset by (ox, oy) */
void poqhd_text_render(DWORD* buf, int bw, int bh, float ox, float oy, float scale, const POQHD_GLYPH* glyphs, int n)
{
    if (!poqhd_raster_init())
        return;

    int d = (int)(scale + 0.5f) > 0 ? (int)(scale + 0.5f) : 1;

    for (int i = 0; i < n; i++)
    {
        const POQHD_GLYPH* gl = &glyphs[i];
        int cell_px = (int)(gl->cell_h * scale + 0.5f);
        int size = (int)(cell_px * CJK_ADVANCE * g_poqhd.text_scale + 0.5f);
        GLYPHBMP* g = poqhd_glyph(gl->ch, size, cell_px);

        if (!g)
            continue;

        int x = (int)(ox + gl->x * scale + 0.5f);

        /* centre the vector ink on the bitmap glyph's ink */
        if (gl->has_ink && g->cov)
            x = (int)(ox + (gl->x + gl->ink_cx2 / 2.0f + 0.5f) * scale - g->w / 2.0f - g->ox + 0.5f);
        int y = (int)(oy + gl->y * scale + 0.5f);

        /* latin glyphs may not be wider than the bitmap glyph they replace */
        /* a bit narrower than the bitmap ink: the engine's small font leaves 0-1px between glyphs */
        int max_w = (int)(gl->ink_w * scale * 0.88f + 0.5f);

        if (gl->ch < 0x2E80 && gl->has_ink && g->cov && g->w > max_w && max_w > 0)
        {
            int left = (int)(ox + (gl->x + gl->ink_cx2 / 2.0f + 0.5f) * scale - max_w / 2.0f + 0.5f);

            if (gl->has_shadow)
                poqhd_blend_squeezed(buf, bw, bh, g, left + d, y + d, max_w, gl->shadow);

            poqhd_blend_squeezed(buf, bw, bh, g, left, y, max_w, gl->fg);
            continue;
        }

        if (gl->has_shadow)
            poqhd_blend(buf, bw, bh, g, x + d, y + d, gl->shadow);

        poqhd_blend(buf, bw, bh, g, x, y, gl->fg);
    }
}

/* ---------- screen text (render thread) ---------- */

static DWORD* g_overlay;
static int g_overlay_w, g_overlay_h;

/*
 * Called by the renderer after the primary was copied into the frame texture.
 * Returns TRUE if the overlay changed.
 */
static WORD poqhd_to565(DWORD c)
{
    return (WORD)(((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F));
}
 DWORD poqhd_to888(WORD c)
{
    DWORD r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
    return 0xFF000000 | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
}

BOOL poqhd_text_frame(void* tex_bits, int tex_pitch, void* primary_bits, int primary_pitch)
{
    if (!g_enabled || !g_recs)
        return FALSE;

    if ((int)g_ddraw.width != g_screen_w || (int)g_ddraw.height != g_screen_h)
    {
        EnterCriticalSection(&g_cs);
        memset(g_recs, 0, sizeof(GLYPHREC) * MAX_RECORDS);
        memset(g_hash, 0, sizeof(g_hash));
        g_last_rec = -1;
        g_screen_w = g_ddraw.width;
        g_screen_h = g_ddraw.height;
        LeaveCriticalSection(&g_cs);
        InterlockedExchange(&g_dirty, TRUE);
        return FALSE;
    }

    if (!primary_bits)
    {
        InterlockedExchange(&g_dirty, TRUE);
        return FALSE;
    }

    /* in-game the engine converts its 565 buffers into a 32 bit primary */
    int bpp = g_ddraw.bpp;

    if (bpp != 16 && bpp != 32)
        return FALSE;

    BOOL changed = FALSE;
    BOOL removed = FALSE;

    EnterCriticalSection(&g_cs);

    int cand = 0;

    for (int i = 0; i < MAX_RECORDS; i++)
    {
        if (g_recs[i].used && g_recs[i].screen && !g_recs[i].claimed)
            g_order[cand++] = i;
    }

    qsort(g_order, cand, sizeof(int), poqhd_cmp_seq_desc);

    /* check against the frame copy being cleaned, or the primary if there is none */
    BYTE* check_bits = tex_bits ? (BYTE*)tex_bits : (BYTE*)primary_bits;
    int check_pitch = tex_bits ? tex_pitch : primary_pitch;

    for (int c = 0; c < cand; c++)
    {
        GLYPHREC* r = &g_recs[g_order[c]];

        /* the glyph is shown if (nearly) every pixel it painted is still there */
        int painted = 0, bad = 0;

        for (int j = 0; j < r->bh; j++)
        {
            BYTE* row = check_bits + (r->by + j) * check_pitch;

            for (int k = 0; k < r->bw; k++)
            {
                int o = j * BOX + k;

                if (r->before[o] != r->after[o])
                {
                    WORD p = bpp == 16 ? ((WORD*)row)[r->bx + k] : poqhd_to565(((DWORD*)row)[r->bx + k]);

                    painted++;
                    bad += p != r->after[o];
                }
            }
        }

        BOOL match = painted > 0 && bad <= MATCH_TOLERANCE(painted);

        if (match)
        {
            r->fails = 0;

            if (tex_bits)
            {
                for (int j = 0; j < r->bh; j++)
                {
                    BYTE* t = (BYTE*)tex_bits + (r->by + j) * tex_pitch;

                    for (int k = 0; k < r->bw; k++)
                    {
                        int o = j * BOX + k;

                        if (r->before[o] == r->after[o])
                            continue;

                        /* only where the glyph still is */
                        if (bpp == 16)
                        {
                            if (((WORD*)t)[r->bx + k] == r->after[o])
                                ((WORD*)t)[r->bx + k] = r->before[o];
                        }
                        else if (poqhd_to565(((DWORD*)t)[r->bx + k]) == r->after[o])
                        {
                            ((DWORD*)t)[r->bx + k] = poqhd_to888(r->before[o]);
                        }
                    }
                }
            }
        }
        else if (++r->fails > DROP_AFTER_FAILS || painted == 0)
        {
            r->used = FALSE;
            removed = TRUE;
        }

        if (match != r->visible)
        {
            r->visible = match;
            changed = TRUE;
        }
    }

    if (removed)
    {
        poqhd_hash_rebuild();
        g_last_rec = -1;
    }

    if (InterlockedExchange(&g_dirty, FALSE))
        changed = TRUE;

    LeaveCriticalSection(&g_cs);

    return changed;
}

/* rebuilds the overlay (render size, premultiplied BGRA) from the visible screen records */
DWORD* poqhd_text_overlay(int width, int height)
{
    if (!g_enabled || width <= 0 || height <= 0)
        return NULL;

    if (width != g_overlay_w || height != g_overlay_h)
    {
        free(g_overlay);
        g_overlay = calloc((size_t)width * height, 4);
        g_overlay_w = width;
        g_overlay_h = height;
    }

    if (!g_overlay)
        return NULL;

    memset(g_overlay, 0, (size_t)width * height * 4);

    float scale = (float)g_ddraw.render.viewport.height / g_ddraw.height;
    static POQHD_GLYPH glyphs[MAX_RECORDS];
    int n = 0;

    EnterCriticalSection(&g_cs);

    for (int i = 0; i < MAX_RECORDS; i++)
    {
        GLYPHREC* r = &g_recs[i];

        if (!r->used || !r->screen || r->claimed || !r->visible)
            continue;

        POQHD_GLYPH* g = &glyphs[n++];
        g->x = (short)r->x;
        g->y = (short)r->y;
        g->ch = r->ch;
        g->fg = r->fg;
        g->shadow = r->shadow;
        g->has_shadow = (BYTE)r->has_shadow;
        g->cell_h = (BYTE)r->cell_h;
        g->ink_cx2 = r->ink_cx2;
        g->has_ink = (BYTE)r->has_ink;
        g->ink_w = (BYTE)r->ink_w;
    }

    LeaveCriticalSection(&g_cs);

    poqhd_text_render(
        g_overlay, width, height,
        (float)g_ddraw.render.viewport.x, (float)g_ddraw.render.viewport.y, scale, glyphs, n);

    return g_overlay;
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
    if (!g_poqhd.hdtext)
        return;

    HMODULE gfx = poqhd_gfx_module();
    BYTE* paint = gfx ? (BYTE*)GetProcAddress(gfx, "?Paint@CFontBuffer@@QAEHPAVDBUF@@HHHHHKPBVGRECT@@H@Z") : NULL;

    if (!paint)
    {
        poqhd_log("text: CFontBuffer::Paint not found\n");
        return;
    }

    g_recs = calloc(MAX_RECORDS, sizeof(GLYPHREC));

    if (!g_recs)
        return;

    InitializeCriticalSection(&g_cs);
    g_font_paint_orig = (FONTPAINTPROC)poqhd_redirect_thunk(paint, (void*)poqhd_font_paint);
    g_enabled = g_font_paint_orig != NULL;

    /* the advances the game lays its text out by (every call goes through the export's thunk) */
    BYTE* cx = (BYTE*)GetProcAddress(gfx, "?GetCxFont@CFontBuffer@@UAEHHH@Z");

    g_font_cx_orig = cx ? (FONTCXPROC)poqhd_redirect_thunk(cx, (void*)poqhd_font_cx) : NULL;

    /* the game's two fonts, before either thread asks */
    poqhd_text_em(13);
    poqhd_text_em(16);
    poqhd_log("text: the game's text laid out %s\n", g_font_cx_orig ? "for the font it is drawn in" : "by its own font (GetCxFont not found)");

    poqhd_log("text: hook %s, font '%ls' scale %.2f weight %d\n",
        g_enabled ? "installed" : "FAILED", g_poqhd.text_font, g_poqhd.text_scale, g_poqhd.text_weight);
}
