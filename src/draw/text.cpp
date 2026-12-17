/*
 * The game's text, followed as lines of text (OpText), drawn by the GPU from a
 * font (poqhd_dwrite.cpp) at the screen's resolution, or with the game's own
 * glyphs (hdtext off; and the check).
 *
 * All of the game's text goes through Gfx3D's CFontBuffer: Paint draws a
 * character's bitmap (its SBMP at +0x874 built for it, then painted), GetCxFont
 * gives its advance. A line is what one DrawLine (POQ.exe's), CTextDevice::Out
 * or OutInt paints: each character twice, a shadow (the same character one
 * pixel left and up, of another colour) just before it. Its advances are those
 * of the font it is drawn in, so the game lays out, aligns and boxes the real
 * text; the font's CJK characters are as large as the game font's (measured
 * from its files, font\*.fnt).
 */
#include "follow.hpp"
#include "draw.hpp"
#include "gfx3d.hpp"
#include "pictures.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include "poqhd_dwrite.h"
}

#define TC __attribute__((thiscall))

namespace draw::text
{

namespace
{

/* CFontBuffer */
constexpr int font_current = 0x870;     /* its font index */
constexpr int font_sbmp = 0x874;        /* the SBMP a character is built in */

/* the cell height of a CFontBuffer's font (-1: its current one), 0: none */
int font_cell(BYTE* self, int font)
{
    int fi = font == -1 ? *reinterpret_cast<int*>(self + font_current) : font;

    return fi >= 0 && fi < 4 ? *reinterpret_cast<u16*>(self + fi * 0xB4 + 0x8A) : 0;
}

/* ---- the size of the font's characters, by the game font's cell height ---- */

/*
 * The game's fonts (font\*.fnt): a 0xB4 byte head (cell height at 0x66, a
 * row's bytes at 0x68, a character's bytes at 0x69), then a bitmap per UTF-16
 * code (rows of bits, 0 where there is ink).
 */
constexpr int font_head = 0xB4;

/* the body of the script: the ink of common CJK characters together */
const wchar_t cjk_body[] = L"国经验的一是了我人有在中大不这上们来到说时要就出会可也你对生能而子那得于着下自之年过发后作里用道行所然家种事成方多经么去法学如都同现当没动面起看定天分还进好小部其些主样理心她本前开但因只从想实";

float g_em[64];

bool font_rows(HANDLE h, int row, int bytes, int ch, int* top, int* bottom)
{
    BYTE bits[256];
    DWORD got = 0;
    int rows = bytes / row, ink = 0, all = 0;

    if (bytes > 256 || SetFilePointer(h, font_head + ch * bytes, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER ||
        !ReadFile(h, bits, bytes, &got, nullptr) || got != static_cast<DWORD>(bytes))
        return false;

    /* the cell is mostly blank: what there is less of is ink */
    for (int j = 0; j < bytes; j++)
        for (int b = 0; b < 8; b++)
            all++, ink += !(bits[j] >> b & 1);

    bool zero_ink = ink * 2 < all;

    *top = *bottom = -1;

    for (int r = 0; r < rows; r++)
    {
        bool any = false;

        for (int c = 0; c < row; c++)
            any |= zero_ink ? bits[r * row + c] != 0xFF : bits[r * row + c] != 0;

        if (any && *top < 0)
            *top = r;

        if (any)
            *bottom = r + 1;
    }

    return *top >= 0;
}

/* a font file's cell height (0: none) and the rows its CJK characters' ink is on */
int font_file_ink(const char* name, int* top, int* bottom)
{
    char path[MAX_PATH];

    std::snprintf(path, sizeof(path), "%sfont\\%s", g_config.game_path, name);

    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);

    if (h == INVALID_HANDLE_VALUE)
        return 0;

    BYTE head[font_head];
    DWORD got = 0, size = GetFileSize(h, nullptr);
    int cell = 0;

    *top = 255;
    *bottom = -1;

    if (ReadFile(h, head, sizeof(head), &got, nullptr) && got == sizeof(head) && head[0x68] && head[0x69] &&
        size > font_head + 0x10000u * head[0x69])
    {
        for (const wchar_t* c = cjk_body; *c; c++)
        {
            int t, b;

            if (font_rows(h, head[0x68], head[0x69], *c, &t, &b))
            {
                *top = std::min(*top, t);
                *bottom = std::max(*bottom, b);
            }
        }

        if (*bottom > *top)
            cell = *reinterpret_cast<u16*>(head + 0x66);
    }

    CloseHandle(h);
    return cell;
}

/* ---- the advances the game lays its text out by ---- */

using CxFont = int(TC*)(BYTE* self, int ch, int font);
CxFont g_cx;

int TC cx_font(BYTE* self, int ch, int font)
{
    static u8* adv[64];     /* by cell height: advance + 1, 0 not known yet */
    int cell = font_cell(self, font);
    float em = g_poqhd.hdtext && ch > 0 && ch < 0x10000 && cell > 0 && cell < 64 ? g_em[cell] : 0;

    if (em <= 0 || (!adv[cell] && !(adv[cell] = static_cast<u8*>(std::calloc(0x10000, 1)))))
        return g_cx(self, ch, font);

    u8* a = &adv[cell][ch];

    if (!*a)
    {
        float w = poqhd_dw_advance(ch, em);

        *a = w < 0 ? 255 : static_cast<u8>(std::min(static_cast<int>(w + 0.5f), 253) + 1);
    }

    return *a == 255 ? g_cx(self, ch, font) : *a - 1;
}

/* ---- a character's glyph as the game paints it (hdtext off, the check) ---- */

struct GlyphKey
{
    u32 ch_font;
    u16 fg, edge;
    Pic pic;
    u16 gen;
};

GlyphKey g_glyphs[4096];

/* the glyph the paint just made unpacked into the font's SBMP (UnpackBitmap writes its pixels: no Build) */
Pic glyph_pic(BYTE* font, int ch, int fg, int edge, int fi)
{
    BYTE* sbmp = *reinterpret_cast<BYTE**>(font + font_sbmp);

    if (!sbmp)
        return no_pic;

    u32 key = static_cast<u32>(ch & 0xFFFF) | static_cast<u32>(fi & 0xFF) << 16;
    GlyphKey& g = g_glyphs[(key * 2654435761u ^ static_cast<u32>(fg) * 40503u ^ static_cast<u32>(edge)) >> 20];

    if (g.ch_font == key && g.fg == static_cast<u16>(fg) && g.edge == static_cast<u16>(edge))
        if (const pictures::Picture* p = pictures::get(g.pic); p && p->orig && p->gen == g.gen)
            return g.pic;

    /* its pixels now */
    pictures::forget(sbmp);
    Pic pic = pictures::of_paper(sbmp);
    pictures::forget(sbmp);

    const pictures::Picture* p = pictures::get(pic);

    g = { key, static_cast<u16>(fg), static_cast<u16>(edge), pic, static_cast<u16>(p ? p->gen : 0) };
    return pic;
}

/* ---- the line being drawn (game thread) ---- */

constexpr int line_max = 512;

struct Paint
{
    u16 ch, fg;
    i16 x, y;
    u8 adv;
    bool painted;
    Pic pic;
};

struct Line
{
    int depth;
    BYTE* dst;
    Buf buf;
    int cell;
    u8 alpha;
    Rect16 clip;
    int n;
    Paint p[line_max];
};

Line g_line;

void flush()
{
    int n = g_line.n;
    Paint* p = g_line.p;

    g_line.n = 0;

    if (!n || !g_line.buf)
        return;

    /* a paint's shadow: the same character one pixel left and up, of another colour, just before it */
    short shadow_of[line_max];

    for (int i = 0; i < n; i++)
        shadow_of[i] = -1;

    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n && j <= i + 2 && shadow_of[i] < 0; j++)
            if (p[j].ch == p[i].ch && p[j].x == p[i].x - 1 && p[j].y == p[i].y - 1 && p[j].fg != p[i].fg)
                shadow_of[i] = static_cast<short>(j);

    /* by row: a line is one */
    for (int i = 0; i < n;)
    {
        if (shadow_of[i] >= 0)
        {
            i++;
            continue;
        }

        int y = p[i].y, x0 = p[i].x, first = i, m = 0;

        for (int k = i; k < n && (shadow_of[k] >= 0 || p[k].y == y); k++)
            m += shadow_of[k] < 0;

        auto* op = put<OpText>(Kind::text, g_line.buf, sizeof(Glyph) * m);

        if (!op)
            return;

        auto* g = reinterpret_cast<Glyph*>(op + 1);
        int k = 0;

        op->x = static_cast<i16>(x0);
        op->y = static_cast<i16>(y);
        op->cell = static_cast<u8>(g_line.cell);
        op->alpha = g_line.alpha;
        op->clip = g_line.clip;

        for (i = first; i < n && k < m; i++)
        {
            if (shadow_of[i] >= 0)
                continue;

            Glyph& c = g[k++];

            c = { p[i].ch, p[i].fg, static_cast<i16>(p[i].x - x0), p[i].adv, static_cast<u8>(p[i].painted ? 1 : 0), p[i].pic,
                no_pic };

            if (p[i].pic != no_pic)
                follow::uses(p[i].pic);

            for (int s = std::max(i - 2, 0); s < i; s++)
            {
                if (shadow_of[s] != i)
                    continue;

                c.painted |= p[s].painted ? 2 : 0;
                c.shadow_pic = p[s].pic;
                op->shadow = p[s].fg;
                op->has_shadow = 1;

                if (p[s].pic != no_pic)
                    follow::uses(p[s].pic);
            }
        }

        op->n = static_cast<u16>(k);
    }
}

/* CFontBuffer::Paint(dst, x, y, ch, fg, edge, mode, clip, font) */
using FontPaint = int(TC*)(BYTE* self, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, const int* clip, int font);
FontPaint g_font_paint;

int TC font_paint(BYTE* self, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, const int* clip, int font)
{
    gfx3d::Inside in;
    int r = g_font_paint(self, dst, x, y, ch, fg, edge, mode, clip, font);

    /* a control character (a tab leading a tooltip's line) is not text: its place is in the others' */
    if (!in.outermost() || !dst || (ch >= 0 && ch < 0x20))
        return r;

    int fi = font == -1 ? *reinterpret_cast<int*>(self + font_current) : font;
    int cell = font_cell(self, font);
    BYTE* sbmp = *reinterpret_cast<BYTE**>(self + font_sbmp);
    Rect16 clip16 = follow::clip_of(dst, clip);
    Rect16 box = follow::meet(clip16, x, y, sbmp ? gfx3d::width(sbmp) : 0, sbmp ? gfx3d::height(sbmp) : 0);

    /* its SBMP painted with mode: 0 keyed, 0x80 half, 0x280 at the SBMP's level (SetTransGrade) */
#ifdef POQHD_DEV
    static int s_logged = -1;

    if (mode != 0 && mode != 0x80 && mode != 0x280 && mode != s_logged)
        poqhd_log("text: paint mode %X not followed as such\n", s_logged = mode);
#endif
    u8 alpha = mode == 0x80 ? 8 : mode == 0x280 && sbmp ? static_cast<u8>(std::clamp(*reinterpret_cast<int*>(sbmp + gfx3d::level16), 0, 16)) : 16;
    Buf buf = follow::dst_of(dst);

    if (g_line.n && (dst != g_line.dst || cell != g_line.cell || alpha != g_line.alpha || g_line.n == line_max))
        flush();

    /* every paint is made twice: the same again is the same paint */
    Paint* last = g_line.n ? &g_line.p[g_line.n - 1] : nullptr;

    if (last && last->ch == static_cast<u16>(ch) && last->x == x && last->y == y && last->fg == static_cast<u16>(fg))
    {
        last->painted |= !box.empty();
    }
    else
    {
        if (!g_line.n)
        {
            g_line.dst = dst;
            g_line.buf = buf;
            g_line.cell = cell;
            g_line.alpha = alpha;
            g_line.clip = clip16;
        }

        g_line.p[g_line.n++] = { static_cast<u16>(ch), static_cast<u16>(fg), static_cast<i16>(x), static_cast<i16>(y),
            static_cast<u8>(std::clamp(r, 0, 255)), !box.empty(),
            box.empty() ? no_pic : glyph_pic(self, ch, fg, edge, fi) };
    }

    if (!g_line.depth)
        flush();

    return r;
}

/* a line: DrawLine (POQ.exe's CGfxRenderDevice, vtable +0x64), CTextDevice::Out, OutInt */
struct Scope
{
    Scope() { g_line.depth++; }

    ~Scope()
    {
        if (--g_line.depth <= 0)
        {
            g_line.depth = 0;
            flush();
        }
    }
};

constexpr DWORD rva_device_vtbl = 0x1FF648;
constexpr DWORD rva_drawline = 0x188150;

using DrawLine = int(TC*)(BYTE* self, void* r, void* font, int* colour, int* shadow, int* unused, char* text, int len, BOOL escapes);
using Out = void(TC*)(BYTE* self, BYTE* dst, wchar_t* text, int x, int y, int n);
using OutInt = void(TC*)(BYTE* self, BYTE* dst, int v, int x, int y, int n);

DrawLine g_drawline;
Out g_out;
OutInt g_out_int;

int TC drawline(BYTE* self, void* r, void* font, int* colour, int* shadow, int* unused, char* text, int len, BOOL escapes)
{
    Scope s;
    return g_drawline(self, r, font, colour, shadow, unused, text, len, escapes);
}

void TC out(BYTE* self, BYTE* dst, wchar_t* text, int x, int y, int n)
{
    Scope s;
    g_out(self, dst, text, x, y, n);
}

void TC out_int(BYTE* self, BYTE* dst, int v, int x, int y, int n)
{
    Scope s;
    g_out_int(self, dst, v, x, y, n);
}

}

float em_of(int cell)
{
    return cell > 0 && cell < 64 ? g_em[cell] : 0;
}

void init()
{
    gfx3d::take("?Paint@CFontBuffer@@QAEHPAVDBUF@@HHHHHKPBVGRECT@@H@Z", font_paint, &g_font_paint);
    gfx3d::take("?GetCxFont@CFontBuffer@@UAEHHH@Z", cx_font, &g_cx);
    gfx3d::take("?Out@CTextDevice@@QAEXPAVDBUF@@PA_WHHH@Z", out, &g_out);
    gfx3d::take("?OutInt@CTextDevice@@QAEXPAVDBUF@@HHHH@Z", out_int, &g_out_int);

    /* DrawLine, where it is (its slot holds it or a thunk to it) */
    BYTE* exe = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));
    void** dev = reinterpret_cast<void**>(exe + rva_device_vtbl);
    BYTE* to = static_cast<BYTE*>(dev[0x64 / 4]);

    if (to != exe + rva_drawline && poqhd_jump_target(to) != exe + rva_drawline)
        poqhd_log("text: DrawLine not where expected, its lines are followed by character\n");
    else
        g_drawline = reinterpret_cast<DrawLine>(poqhd_patch_ptr(&dev[0x64 / 4], reinterpret_cast<void*>(drawline)));

    /* the game's fonts' sizes, before either thread asks */
    static const char* const files[] = { "13Point.fnt", "16Point.fnt", "24Point.fnt" };
    float ink_h;

    if (poqhd_dw_init(g_poqhd.text_font, g_poqhd.text_weight) && poqhd_dw_ref(cjk_body, &ink_h))
    {
        for (const char* f : files)
        {
            int top, bottom, cell = font_file_ink(f, &top, &bottom);

            if (cell > 0 && cell < 64 && !g_em[cell])
            {
                g_em[cell] = (bottom - top) / ink_h * g_poqhd.text_scale;
                poqhd_log("text: font %s: %d high, CJK on rows %d-%d\n", f, cell, top, bottom - 1);
            }
        }
    }

    poqhd_log("text: followed, font '%ls' scale %.2f weight %d\n", g_poqhd.text_font, g_poqhd.text_scale, g_poqhd.text_weight);
}

}
