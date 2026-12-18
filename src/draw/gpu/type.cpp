/*
 * Text drawn in the font (DirectWrite) at the target's resolution: the
 * glyphs' coverage in one texture, by font, glyph, size (eighths of a pixel)
 * and where in a pixel the pen is (quarters). When it is full, it starts over.
 */
#include "draw/gpu/buffers.hpp"
#include "draw/gpu/paint.hpp"

#include "base/config.hpp"
#include "draw/font.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

namespace draw::gpu
{

namespace
{

constexpr int atlas_size = 2048;
constexpr int phases = 4;

/* a glyph in the texture */
struct Cell
{
    int x, y, w, h;         /* w 0: no ink */
    int left, top;          /* its top left pixel from the pen's pixel on the baseline */
};

struct
{
    Tex tex;
    std::unordered_map<u64, Cell> cells;
    int x, y, row;          /* the next one's place, the row's height */
} g_atlas;

void atlas_empty()
{
    g_atlas.cells.clear();
    g_atlas.x = g_atlas.y = g_atlas.row = 0;
}

/* null: the texture is full */
const Cell* cell_of(int face, u16 gid, int em8, int phase)
{
    u64 key = static_cast<u64>(em8) << 40 | static_cast<u64>(face) << 24 | static_cast<u64>(phase) << 16 | gid;

    if (auto found = g_atlas.cells.find(key); found != g_atlas.cells.end())
        return &found->second;

    font::Ink ink = font::raster(face, gid, em8 / 8.0f, phase / static_cast<float>(phases));
    Cell cell = { 0, 0, ink.w, ink.h, ink.left, ink.top };

    if (ink.w)
    {
        /* a texel free around each */
        int w = ink.w + 2, h = ink.h + 2;

        if (g_atlas.x + w > atlas_size)
        {
            g_atlas.x = 0;
            g_atlas.y += std::exchange(g_atlas.row, 0);
        }

        if (g_atlas.y + h > atlas_size)
            return nullptr;

        cell.x = g_atlas.x + 1;
        cell.y = g_atlas.y + 1;
        g_atlas.x += w;
        g_atlas.row = std::max(g_atlas.row, h);

        D3D11_BOX part = box(cell.x, cell.y, cell.x + ink.w, cell.y + ink.h);

        g_atlas.tex.write(ink.coverage.data(), ink.w, &part);
    }

    return &g_atlas.cells.emplace(key, cell).first->second;
}

/* glyphs gathered, drawn together within px */
class Glyphs
{
public:
    Glyphs(const Target& target, const Constants& constants, const D3D11_RECT& within) : t(target), c(constants), px(within) {}

    /* at the target's pixels, its pen on a whole one and a quarter */
    void add(const font::Placed& glyph, int em8, float x, float y, const Float4& colour)
    {
        float pen = std::floor(x * phases + 0.5f) / phases, pixel = std::floor(pen);
        int phase = static_cast<int>((pen - pixel) * phases);
        const Cell* cell = cell_of(glyph.face, glyph.gid, em8, phase);

        if (!cell)
        {
            draw();
            atlas_empty();
            cell = cell_of(glyph.face, glyph.gid, em8, phase);
        }

        if (!cell || !cell->w)
            return;

        float left = pixel + cell->left, top = y - std::floor(glyph.y + 0.5f) + cell->top;

        list.push_back({ { (left - t.bx) / t.ax, (top - t.by) / t.ay, (left + cell->w - t.bx) / t.ax, (top + cell->h - t.by) / t.ay },
            float4(cell->x, cell->y, cell->x + cell->w, cell->y + cell->h), colour });
    }

    void draw()
    {
        g_atlas.tex.bind(slot_glyphs);
        rectangles(t, c, px, g.ps_glyph.get(), list, g.over.get());
        list.clear();
    }

private:
    const Target& t;
    const Constants& c;
    const D3D11_RECT& px;
    std::vector<Rectangle> list;
};

/* text laid out, kept while it is drawn */
const font::Line& line_of(const std::wstring& text, int em8, font::Marks marks)
{
    constexpr size_t most = 1024;
    static std::unordered_map<std::wstring, font::Line> lines;
    std::wstring key = text + static_cast<wchar_t>(em8) + static_cast<wchar_t>(marks);

    if (auto found = lines.find(key); found != lines.end())
        return found->second;

    if (lines.size() >= most)
        lines.clear();

    return lines.emplace(std::move(key), font::layout(text, em8 / 8.0f, marks)).first->second;
}

/* the line with the game's own glyphs: its shadow, then itself */
void draw_bitmaps(const OpText& op, std::span<const Glyph> glyphs, const Target& t)
{
    Mode m = { .blend = op.alpha < 16 ? Blend::level : Blend::replace, .level = op.alpha };

    auto line = [&](Pic Glyph::*picture, int off) {
        for (const Glyph& gl : glyphs)
        {
            auto s = gl.*picture == no_pic ? std::nullopt : source_of(0, gl.*picture, t);

            if (!s)
                continue;

            int x = op.x + gl.x + off, y = op.y + off;
            Rect16 r = { static_cast<i16>(std::max<int>(op.clip.x0, x)), static_cast<i16>(std::max<int>(op.clip.y0, y)),
                static_cast<i16>(std::min<int>(op.clip.x1, x + s->size.w)), static_cast<i16>(std::min<int>(op.clip.y1, y + s->size.h)) };

            if (!r.empty())
                draw_source(t, r, *s, m, float4(1, 1, -x, -y));
        }
    };

    if (op.has_shadow)
        line(&Glyph::shadow_pic, 1);

    line(&Glyph::pic, 0);
}

}

/*
 * Each run of characters one after another as wide as the game made it, the
 * baseline in the middle of the game font's cell; the shadow first.
 */
void draw_text(const OpText& op, const Target& t)
{
    std::span glyphs(reinterpret_cast<const Glyph*>(&op + 1), op.n);
    auto px = pixels_of(t, op.clip);
    float em_game = text::em_of(op.cell);

    if (!px || glyphs.empty())
        return;

    if (!g_config.hdtext || em_game <= 0 || !g_atlas.tex.make(atlas_size, atlas_size, DXGI_FORMAT_R8_UNORM))
        return draw_bitmaps(op, glyphs, t);

    static std::wstring text;

    text.clear();

    for (const Glyph& gl : glyphs)
        text += static_cast<wchar_t>(gl.ch);

    int em8 = static_cast<int>(em_game * t.ay * 8 + 0.5f);
    const font::Line& line = line_of(text, em8, text::marks_of(op.cell));

    if (line.starts.empty())
        return;

    float em = em8 / 8.0f;
    auto [ascent, descent] = font::metrics();
    float base = std::floor(op.y * t.ay + t.by + (op.cell * t.ay - (ascent + descent) * em) / 2 + ascent * em + 0.5f);
    Constants c = constants_for(t, op.clip);
    Glyphs gathered(t, c, *px);

    c.lv[0] = op.alpha / 16.0f;

    auto pass = [&](u8 painted, float dx, float dy, const Float4* one_colour) {
        for (size_t a = 0, b; a < glyphs.size(); a = b)
        {
            /* a run: characters one after another */
            for (b = a + 1; b < glyphs.size() && glyphs[b].x == glyphs[b - 1].x + glyphs[b - 1].adv; b++)
                ;

            float wide = (glyphs[b - 1].x + glyphs[b - 1].adv - glyphs[a].x) * t.ax, laid = line.starts[b] - line.starts[a];
            float s = wide > 0 && laid > 0 ? wide / laid : 1;
            float x = (op.x + glyphs[a].x) * t.ax + t.bx + dx;

            for (const font::Placed& p : line.glyphs)
                if (auto ch = static_cast<size_t>(p.ch); ch >= a && ch < b && glyphs[ch].painted & painted)
                    gathered.add(p, em8, x + (p.x - line.starts[a]) * s, base + dy, one_colour ? *one_colour : colour(glyphs[ch].fg));
        }
    };

    if (op.has_shadow)
    {
        Float4 shadow = colour(op.shadow);

        pass(2, std::max(std::floor(t.ax + 0.5f), 1.0f), std::max(std::floor(t.ay + 0.5f), 1.0f), &shadow);
    }

    pass(1, 0, 0, nullptr);
    gathered.draw();
}

void draw_label(const Target& t, std::wstring_view text, float x, float y, float em)
{
    constexpr Float4 dark = { 0, 0, 0, 0.63f }, light = { 0.5f, 1, 0.5f, 1 };
    int em8 = static_cast<int>(em * 8);

    if (!font::ready() || !g_atlas.tex.make(atlas_size, atlas_size, DXGI_FORMAT_R8_UNORM))
        return;

    const font::Line& line = line_of(std::wstring(text), em8, font::Marks::whole);

    if (line.starts.empty())
        return;

    auto [ascent, descent] = font::metrics();
    float w = line.starts.back() + em, h = em * 1.5f;
    Rect16 r = { static_cast<i16>(x), static_cast<i16>(y), static_cast<i16>(x + w), static_cast<i16>(y + h) };
    auto px = pixels_of(t, r);

    if (!px)
        return;

    Constants c = constants_for(t, r);
    Glyphs gathered(t, c, *px);

    c.lv[0] = 1;
    rectangles(t, c, *px, g.ps_solid.get(), { { { float4(r.x0, r.y0, r.x1, r.y1), {}, dark } } }, g.over.get());

    for (const font::Placed& p : line.glyphs)
        gathered.add(p, em8, x + em / 2 + p.x, std::floor(y + (h + (ascent - descent) * em) / 2), light);

    gathered.draw();
}

void type_release()
{
    g_atlas.tex = {};
    atlas_empty();
}

}
