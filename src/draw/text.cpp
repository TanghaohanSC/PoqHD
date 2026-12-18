/*
 * The game's text, followed as lines of text (OpText), drawn by the GPU from a
 * font (font.cpp) at the screen's resolution, or with the game's own glyphs
 * (hdtext off; and the check).
 *
 * All of the game's text goes through Gfx3D's CFontBuffer: Paint draws a
 * character's bitmap (its SBMP at +0x874 built for it, then painted), GetCxFont
 * gives its advance. A line is what one DrawLine (POQ.exe's), CTextDevice::Out
 * or OutInt paints: each character twice, a shadow (the same character one
 * pixel right and down, of another colour) just before it. Its advances are those
 * of the font it is drawn in, so the game lays out, aligns and boxes the real
 * text; the font's CJK characters are as tall as the game font's, or where
 * that makes them wider than the game font's (a script wider than tall) as
 * wide, and its punctuation marks take a whole em or their ink's room as the
 * game font's do (all measured from its files, font\*.fnt): the game's
 * dialogs are boxed for text set so ("属性升级点数：" in 95 pixels, which a
 * whole em for its colon does not fit in).
 */
#include "draw/draw.hpp"
#include "draw/follow.hpp"
#include "draw/font.hpp"
#include "draw/gfx3d.hpp"
#include "draw/pictures.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "base/text.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <unordered_map>
#include <vector>

namespace draw::text
{

namespace
{

/* CFontBuffer */
constexpr int font_current = 0x870;     /* its font index */
constexpr int font_sbmp = 0x874;        /* the SBMP a character is built in (a member, not a pointer to one) */

constexpr int max_cell = 64;

int font_index(const BYTE* self, int font)
{
    return font == -1 ? at<int>(self, font_current) : font;
}

/* the cell height of a CFontBuffer's font (-1: its current one), 0: none */
int font_cell(const BYTE* self, int font)
{
    int i = font_index(self, font);

    return i >= 0 && i < 4 ? at<u16>(self, i * 0xB4 + 0x8A) : 0;
}

/* ---- the size of the font's characters, by the game font's cell height ---- */

/* the body of the script: the ink of common CJK characters together */
constexpr std::wstring_view cjk_body = 
    L"国经验的一是了我人有在中大不这上们来到说时要就出会可也你对生能而子那得于着下自之年过发后作里用道行所然家种事成方多经么去法学如都同现当没动面起看定天分还进好小部其些主样理心她本前开但因只从想实";

std::array<float, max_cell> g_em;
std::array<font::Marks, max_cell> g_marks;

/*
 * The game's fonts (font\*.fnt): a 0xB4 byte head (cell height at 0x66, a
 * row's bytes at 0x68, a character's bytes at 0x69), then a bitmap per UTF-16
 * code (rows of bits, 0 where there is ink), then two bytes per code, the
 * first its advance.
 */
struct GameFont
{
    int cell;
    int top, bottom;        /* the rows its CJK characters' ink is on */
    int advance;            /* an ideograph's, 0: not known */
    font::Marks marks;      /* tight: a comma has less than half an ideograph's advance */
};

std::optional<GameFont> measure(const std::filesystem::path& file)
{
    constexpr size_t head = 0xB4;
    auto data = read_file(file);

    if (!data || data->size() < head)
        return {};

    size_t row = (*data)[0x68], bytes = (*data)[0x69];

    if (!row || !bytes || data->size() < head + 0x10000 * bytes)
        return {};

    GameFont font = { at<u16>(data->data(), 0x66), 255, 0, 0, font::Marks::whole };

    if (auto advances = std::span(*data).subspan(head + 0x10000 * bytes); advances.size() >= 0x20000)
    {
        font.advance = advances[2 * cjk_body.front()];
        font.marks = advances[2 * L'，'] * 2 < font.advance ? font::Marks::tight : font::Marks::whole;
    }

    for (wchar_t ch : cjk_body)
    {
        auto bits = std::span(*data).subspan(head + ch * bytes, bytes);

        for (size_t r = 0; r < bytes / row; r++)
            if (std::ranges::any_of(bits.subspan(r * row, row), [](u8 b) { return b != 0xFF; }))
            {
                font.top = std::min(font.top, static_cast<int>(r));
                font.bottom = std::max(font.bottom, static_cast<int>(r) + 1);
            }
    }

    return font.cell > 0 && font.cell < max_cell && font.bottom > font.top ? std::optional(font) : std::nullopt;
}

/* ---- the advances the game lays its text out by ---- */

using CxFont = int __thiscall(BYTE* self, int ch, int font);
CxFont* g_cx;

int __thiscall cx_font(BYTE* self, int ch, int font)
{
    constexpr u8 unknown = 0, none = 255;
    static std::array<std::vector<u8>, max_cell> known;     /* by cell height: advance + 1 */
    int cell = font_cell(self, font);
    float em = g_config.hdtext && ch > 0 && ch < 0x10000 ? em_of(cell) : 0;

    if (em <= 0)
        return g_cx(self, ch, font);

    std::vector<u8>& line = known[cell];

    line.resize(0x10000);

    if (line[ch] == unknown)
    {
        float w = font::advance(static_cast<wchar_t>(ch), em, g_marks[cell]);

        line[ch] = w < 0 ? none : static_cast<u8>(std::min(static_cast<int>(w + 0.5f), 253) + 1);
    }

    return line[ch] == none ? g_cx(self, ch, font) : line[ch] - 1;
}

/* ---- a character's glyph as the game paints it (hdtext off, the check) ---- */

struct GlyphPic
{
    Pic pic;
    u16 gen;
};

std::unordered_map<u64, GlyphPic> g_glyphs;     /* by font, character and colours */

/* the glyph the paint just made unpacked into the font's SBMP (UnpackBitmap writes its pixels: no Build) */
Pic glyph_pic(BYTE* font, int ch, int fg, int edge, int index)
{
    BYTE* sbmp = font + font_sbmp;
    u64 key = static_cast<u64>(index & 0xFFFF) << 48 | static_cast<u64>(ch & 0xFFFF) << 32 | static_cast<u32>(fg & 0xFFFF) << 16 |
        static_cast<u32>(edge & 0xFFFF);
    auto known = g_glyphs.find(key);

    if (known != g_glyphs.end())
        if (const pictures::Picture* p = pictures::get(known->second.pic); p && p->gen == known->second.gen)
            return known->second.pic;

    /* its pixels now */
    pictures::forget(sbmp);
    Pic pic = pictures::of_paper(sbmp);
    pictures::forget(sbmp);

    if (const pictures::Picture* p = pictures::get(pic))
        g_glyphs[key] = { pic, p->gen };

    return pic;
}

/* ---- the line being drawn (game thread) ---- */

struct Paint
{
    u16 ch, fg;
    i16 x, y;
    u8 adv;
    bool painted;
    Pic pic;

    /* this is the shadow of p */
    bool shadow_of(const Paint& p) const { return ch == p.ch && x == p.x + 1 && y == p.y + 1 && fg != p.fg; }
};

/* what the paints of a line have in common */
struct Style
{
    BYTE* dst;
    Buf buf;
    int cell;
    u8 alpha;

    bool operator==(const Style&) const = default;
};

int g_depth;                    /* the line functions entered */
Style g_style;
Rect16 g_clip;
std::vector<Paint> g_paints;

void flush()
{
    static std::vector<Paint> paints;       /* the line's, and for each the one it is the shadow of, or -1 */
    static std::vector<int> shadow_of;

    paints.clear();
    std::swap(paints, g_paints);

    int n = static_cast<int>(paints.size());

    if (!n || !g_style.buf)
        return;

    /* a shadow is painted just before its character */
    shadow_of.assign(n, -1);

    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n && j <= i + 2 && shadow_of[i] < 0; j++)
            if (paints[i].shadow_of(paints[j]))
                shadow_of[i] = j;

    /* by row: a line is one */
    for (int i = 0; i < n;)
    {
        if (shadow_of[i] >= 0)
        {
            i++;
            continue;
        }

        const Paint& first = paints[i];
        int end = i, count = 0;

        for (; end < n && (shadow_of[end] >= 0 || paints[end].y == first.y); end++)
            count += shadow_of[end] < 0;

        auto* op = put<OpText>(Kind::text, g_style.buf, sizeof(Glyph) * count);

        if (!op)
            return;

        auto* glyph = reinterpret_cast<Glyph*>(op + 1);

        op->x = first.x;
        op->y = first.y;
        op->n = static_cast<u16>(count);
        op->cell = static_cast<u8>(g_style.cell);
        op->alpha = g_style.alpha;
        op->clip = g_clip;

        for (; i < end; i++)
        {
            if (shadow_of[i] >= 0)
                continue;

            const Paint& p = paints[i];
            Glyph& g = *glyph++;

            g = { p.ch, p.fg, static_cast<i16>(p.x - first.x), p.adv, static_cast<u8>(p.painted ? 1 : 0), p.pic, no_pic };

            if (p.pic != no_pic)
                follow::uses(p.pic);

            for (int s = std::max(i - 2, 0); s < i; s++)
            {
                if (shadow_of[s] != i)
                    continue;

                g.painted |= paints[s].painted ? 2 : 0;
                g.shadow_pic = paints[s].pic;
                op->shadow = paints[s].fg;
                op->has_shadow = 1;

                if (g.shadow_pic != no_pic)
                    follow::uses(g.shadow_pic);
            }
        }
    }
}

/* how an SBMP painted with mode covers, in 16ths: 0 keyed, 0x80 half, 0x280 at its level (SetTransGrade) */
u8 alpha_of(int mode, const BYTE* sbmp)
{
    switch (mode)
    {
    case 0x80:
        return 8;

    case 0x280:
        return static_cast<u8>(std::clamp(at<int>(sbmp, gfx3d::level16), 0, 16));

    default:
        if (static int logged; dev_build && mode && mode != logged)
            log_line("text: paint mode {:X} not followed as such", logged = mode);

        return 16;
    }
}

/* CFontBuffer::Paint */
using FontPaint = int __thiscall(BYTE* self, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, const int* clip, int font);
FontPaint* g_font_paint;

int __thiscall font_paint(BYTE* self, BYTE* dst, int x, int y, int ch, int fg, int edge, int mode, const int* clip, int font)
{
    gfx3d::Inside in;
    int advance = g_font_paint(self, dst, x, y, ch, fg, edge, mode, clip, font);

    /* a control character (a tab leading a tooltip's line) is not text: its place is in the others' */
    if (!in.outermost() || !dst || (ch >= 0 && ch < 0x20))
        return advance;

    const BYTE* sbmp = self + font_sbmp;
    Rect16 clip16 = follow::clip_of(dst, clip);
    bool painted = !follow::meet(clip16, x, y, gfx3d::width(sbmp), gfx3d::height(sbmp)).empty();
    Style style = { dst, follow::dst_of(dst), font_cell(self, font), alpha_of(mode, sbmp) };

    if (!g_paints.empty() && (style != g_style || g_paints.size() == max_characters))
        flush();

    /* every paint is made twice: the same again is the same paint */
    if (Paint* last = g_paints.empty() ? nullptr : &g_paints.back();
        last && last->ch == static_cast<u16>(ch) && last->x == x && last->y == y && last->fg == static_cast<u16>(fg))
    {
        last->painted |= painted;
    }
    else
    {
        if (g_paints.empty())
        {
            g_style = style;
            g_clip = clip16;
        }

        g_paints.push_back({ static_cast<u16>(ch), static_cast<u16>(fg), static_cast<i16>(x), static_cast<i16>(y),
            static_cast<u8>(std::clamp(advance, 0, 255)), painted,
            painted ? glyph_pic(self, ch, fg, edge, font_index(self, font)) : no_pic });
    }

    if (!g_depth)
        flush();

    return advance;
}

/* a line: DrawLine (POQ.exe's CGfxRenderDevice, vtable +0x64), CTextDevice::Out, OutInt */
struct Scope
{
    Scope() { g_depth++; }

    ~Scope()
    {
        if (--g_depth == 0)
            flush();
    }
};

using DrawLine = int __thiscall(BYTE* self, void* r, void* font, int* colour, int* shadow, int* unused, char* text, int len, BOOL escapes);
using Out = void __thiscall(BYTE* self, BYTE* dst, wchar_t* text, int x, int y, int n);
using OutInt = void __thiscall(BYTE* self, BYTE* dst, int v, int x, int y, int n);

DrawLine* g_draw_line;
Out* g_out;
OutInt* g_out_int;

int __thiscall draw_line(BYTE* self, void* r, void* font, int* colour, int* shadow, int* unused, char* text, int len, BOOL escapes)
{
    Scope line;

    return g_draw_line(self, r, font, colour, shadow, unused, text, len, escapes);
}

void __thiscall out(BYTE* self, BYTE* dst, wchar_t* text, int x, int y, int n)
{
    Scope line;

    g_out(self, dst, text, x, y, n);
}

void __thiscall out_int(BYTE* self, BYTE* dst, int v, int x, int y, int n)
{
    Scope line;

    g_out_int(self, dst, v, x, y, n);
}

}

float em_of(int cell)
{
    return cell > 0 && cell < max_cell ? g_em[cell] : 0;
}

font::Marks marks_of(int cell)
{
    return cell > 0 && cell < max_cell ? g_marks[cell] : font::Marks::whole;
}

void init()
{
    g_font_paint = gfx3d::take("?Paint@CFontBuffer@@QAEHPAVDBUF@@HHHHHKPBVGRECT@@H@Z", font_paint);
    g_cx = gfx3d::take("?GetCxFont@CFontBuffer@@UAEHHH@Z", cx_font);
    g_out = gfx3d::take("?Out@CTextDevice@@QAEXPAVDBUF@@PA_WHHH@Z", out);
    g_out_int = gfx3d::take("?OutInt@CTextDevice@@QAEXPAVDBUF@@HHHH@Z", out_int);

    /* DrawLine, where it is (its slot holds it or a thunk to it) */
    constexpr DWORD draw_line_slot = 0x1FF648 + 0x64, draw_line_at = 0x188150;

    if (patch::jump_target(at<BYTE*>(exe, draw_line_slot)) == exe + draw_line_at)
        g_draw_line = patch::pointer(exe + draw_line_slot, draw_line);
    else
        log_line("text: DrawLine not where expected, its lines are followed by character");

    if (!font::open())
        return;

    /* the game's fonts' sizes, before either thread asks */
    const float ink = font::ink_height(cjk_body), wide = font::advance(cjk_body.front(), 1, font::Marks::whole);

    for (const wchar_t* name : { L"13Point.fnt", L"16Point.fnt", L"24Point.fnt" })
        if (auto font = ink > 0 ? measure(g_config.game / L"font" / name) : std::nullopt)
        {
            float em = static_cast<float>(font->bottom - font->top) / ink;

            /* an ideograph's advance, a whole number of pixels to the game, is not to be more than the game font's */
            if (font->advance && wide > 0 && static_cast<int>(em * wide + 0.5f) > font->advance)
                em = font->advance / wide;

            g_em[font->cell] = em * g_config.text_scale;
            g_marks[font->cell] = font->marks;
            log_line("text: {}: {} high, CJK on rows {}-{}, drawn at {:.1f}, its marks {}", utf8(name), font->cell, font->top,
                font->bottom - 1, g_em[font->cell], font->marks == font::Marks::tight ? "tight" : "on a whole em");
        }
}

}
