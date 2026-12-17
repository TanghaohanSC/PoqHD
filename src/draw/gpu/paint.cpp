#include "draw/gpu/paint.hpp"

#include "draw/gpu/buffers.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace draw::gpu
{

namespace
{

constexpr int max_tables = 1024;

std::array<std::array<Float4, 3>, max_tables> g_tables;     /* the colour tables' matrices */

/* the light as last sent */
struct
{
    std::vector<u8> levels;     /* none: no light */
    int cols, rows, cell = 1;
    std::array<Float4, light_levels> factors;
} g_light;

Tex g_grid;                     /* its levels */
Tex g_map;                      /* a light map (DimKind::map) */
Tex g_self;                     /* what a draw reads of its own source */

/* a buffer drawn into itself: the part px reads of it copied, at the same texels, drawn from */
bool copy_self(const Target& t, const D3D11_RECT& px, const Float4& map, Source* s)
{
    const Tex& from = *s->tex;
    float k = from.w / s->w;    /* texels a source pixel */

    /* one direction: the source's texels under px's edges, a margin for the filter's neighbours */
    auto span = [k](LONG a, LONG b, float scale, float offset, float m, float o, int size) {
        auto under = [&](LONG edge) { return ((edge - offset) / scale * m + o) * k; };
        auto [least, most] = std::minmax({ under(a), under(b) });
        auto within = [size](float v) { return std::clamp(static_cast<LONG>(v), 0L, static_cast<LONG>(size)); };

        return std::pair(within(std::floor(least) - 2), within(std::ceil(most) + 2));
    };
    auto [x0, x1] = span(px.left, px.right, t.ax, t.bx, map[0], map[2], from.w);
    auto [y0, y1] = span(px.top, px.bottom, t.ay, t.by, map[1], map[3], from.h);

    if (x0 >= x1 || y0 >= y1 || !g_self.room(from.w, from.h, bgra))
        return false;

    D3D11_BOX part = box(x0, y0, x1, y1);

    g.ctx->CopySubresourceRegion(g_self.tex.get(), 0, x0, y0, 0, from.tex.get(), 0, &part);
    s->tex = &g_self;
    s->w = g_self.w / k;
    s->h = g_self.h / k;
    return true;
}

/*
 * A source copied into px texel for texel, as the shader would draw it (the
 * source at the target's density, not mirrored, on whole pixels, all of px
 * within it); false: not such a draw, nothing done.
 */
bool copy_texels(const Target& t, const D3D11_RECT& px, const Source& s, const Float4& map)
{
    auto whole = [](float v) { return v == std::floor(v); };

    /* the source's texel at the target's pixel X: X + o */
    float ox = map[2] * t.ax - t.bx, oy = map[3] * t.ay - t.by;

    if (map[0] != 1 || map[1] != 1 || !whole(t.bx) || !whole(t.by) || !whole(ox) || !whole(oy))
        return false;

    int x = static_cast<int>(ox), y = static_cast<int>(oy);

    if (px.left + x < 0 || px.top + y < 0 || px.right + x > s.tex->w || px.bottom + y > s.tex->h)
        return false;

    D3D11_BOX part = box(px.left + x, px.top + y, px.right + x, px.bottom + y);

    g.ctx->CopySubresourceRegion(t.tex->tex.get(), 0, px.left, px.top, 0, s.tex->tex.get(), 0, &part);
    return true;
}

void draw(const OpDraw& op, const Target& t)
{
    auto s = source_of(op.src, op.pic, t);

    if (!s)
        return;

    /* the source's game pixel under p: p - d, or mirrored across its extent */
    Float4 map = float4(1, 1, -op.dx, -op.dy);

    if (op.mode.flip & flip_x)
        map[0] = -1, map[2] = static_cast<float>(op.dx + s->size.w);

    if (op.mode.flip & flip_y)
        map[1] = -1, map[3] = static_cast<float>(op.dy + s->size.h);

    draw_source(t, op.clip, *s, op.mode, map);
}

void stretch(const OpStretch& op, const Target& t)
{
    auto s = source_of(op.src, op.pic, t);

    if (!s || op.to.empty())
        return;

    float kx = static_cast<float>(op.from.x1 - op.from.x0) / (op.to.x1 - op.to.x0);
    float ky = static_cast<float>(op.from.y1 - op.from.y0) / (op.to.y1 - op.to.y0);

    draw_source(t, op.clip, *s, op.mode, { kx, ky, op.from.x0 - op.to.x0 * kx, op.from.y0 - op.to.y0 * ky });
}

void fill(const OpFill& op, const Target& t)
{
    auto px = pixels_of(t, op.r);
    Float4 c = colour_or_key(op.colour);

    if (!px)
        return;

    if (g.ctx1)
        g.ctx1->ClearView(t.tex->rtv.get(), c.data(), &*px, 1);
    else
        rectangles(t, constants_for(t, op.r), *px, g.ps_solid.get(), { { { float4(op.r.x0, op.r.y0, op.r.x1, op.r.y1), {}, c } } }, false);
}

void pixels(const OpPixels& op, const Target& t)
{
    auto px = pixels_of(t, op.clip);

    if (!px)
        return;

    static std::vector<Rectangle> list;
    Float4 c = colour_or_key(op.colour);

    list.clear();

    for (const Run& r : std::span(reinterpret_cast<const Run*>(&op + 1), op.n))
        list.push_back({ float4(r.x, r.y, r.x + r.n, r.y + 1), {}, c });

    rectangles(t, constants_for(t, op.clip), *px, g.ps_solid.get(), list, false);
}

void dim(const OpDim& op, const Target& t)
{
    auto px = pixels_of(t, op.r);

    if (!px)
        return;

    Constants c = constants_for(t, op.r);

    c.mode[0] = static_cast<u32>(op.dim);
    c.lv[0] = std::ldexp(1.0f, -op.level);

    if (op.dim == DimKind::table && op.table < max_tables)
        c.m = g_tables[op.table];

    if (op.dim == DimKind::map)
    {
        if (!g_map.room(op.mw, op.mh, DXGI_FORMAT_R8_UINT))
            return;

        D3D11_BOX part = box(0, 0, op.mw, op.mh);

        g_map.write(&op + 1, op.mw, &part);
        g_map.bind(slot_map);
        c.grid = float4(0, 0, op.mx, op.my);
    }

    if (copy_below(t, *px))
        quad(t, c, *px, g.ps_dim.get(), nullptr, false);
}

/* the light's grid and factors onto the GPU */
void upload_light()
{
    if (g_light.levels.empty() || !g_grid.make(g_light.cols, g_light.rows, DXGI_FORMAT_R8_UINT))
    {
        g_grid = {};
        return;
    }

    g_grid.write(g_light.levels.data(), g_light.cols);
    g_grid.bind(slot_grid);
    g.ctx->UpdateSubresource(g.levels.get(), 0, nullptr, g_light.factors.data(), 0, 0);
}

}

std::optional<Source> source_of(Buf buf, Pic pic, const Target& t)
{
    if (buf)
    {
        const Tex* tex = target_of(buf).tex;
        const Buffer& f = buffer(buf);

        if (!tex)
            return std::nullopt;

        return Source{ tex, static_cast<float>(tex->w) / f.s, static_cast<float>(tex->h) / f.s, f.size, nullptr, tex == t.tex };
    }

    auto p = picture_texture(pic);

    if (!p)
        return std::nullopt;

    return Source{ p->tex, static_cast<float>(p->size.w), static_cast<float>(p->size.h), p->size, p->outline, false };
}

void draw_source(const Target& t, Rect16 clip, Source s, const Mode& m, const Float4& map)
{
    auto px = pixels_of(t, clip);

    if (!px || (s.self && !copy_self(t, *px, map, &s)))
        return;

    Constants c = constants_for(t, clip);
    Light light = g_grid || m.light == Light::fixed ? m.light : Light::none;

    c.map = map;
    c.src = { s.w, s.h, 1 / s.w, 1 / s.h };
    c.mode = { static_cast<u32>(m.cover), static_cast<u32>(m.colour), static_cast<u32>(m.blend), static_cast<u32>(light) };
    c.c0 = colour(m.c0);
    c.c1 = colour(m.c1);
    c.mask = { m.c1, s.outline != nullptr };
    c.lv = float4(m.level / 16.0f, 0, light == Light::fixed ? m.lv / 256.0f : m.lv, 0);
    c.grid = float4(g_grid.w, g_grid.h, g_light.cell, 0);

    if (m.table < max_tables)
        c.m = g_tables[m.table];

    if (m.blend == Blend::shade && m.c0 < max_tables)
        c.n = g_tables[m.c0];

    /*
     * The source's texels a target pixel: above 1.5 the shader takes the mean
     * over the pixel's footprint. A draw that needs neither that, nor what is
     * there, nor the original's outline, takes the shader without them
     * (ps_draw_one, the same result); a copy texel for texel is the GPU's copy.
     */
    float fx = std::abs(map[0]) * s.tex->w / (s.w * t.ax), fy = std::abs(map[1]) * s.tex->h / (s.h * t.ay);
    bool reads = m.blend == Blend::shade || m.blend == Blend::glow;
    bool one = !reads && !s.outline && std::max(fx, fy) <= 1.49f;
    bool opaque = m.cover == Cover::all && m.blend == Blend::replace;

    if (one && opaque && m.colour == Colour::source && light == Light::none && fx == 1 && fy == 1 && copy_texels(t, *px, s, map))
        return;

    if (reads && !copy_below(t, *px))
        return;

    if (s.outline)
        s.outline->bind(slot_outline);

    quad(t, c, *px, one ? g.ps_draw_one.get() : g.ps_draw.get(), s.tex->srv.get(), !reads && !opaque);
}

void execute(const Head* h, const Target& t)
{
    switch (h->kind)
    {
    case Kind::draw:
        return draw(*reinterpret_cast<const OpDraw*>(h), t);

    case Kind::stretch:
        return stretch(*reinterpret_cast<const OpStretch*>(h), t);

    case Kind::fill:
        return fill(*reinterpret_cast<const OpFill*>(h), t);

    case Kind::pixels:
        return pixels(*reinterpret_cast<const OpPixels*>(h), t);

    case Kind::dim:
        return dim(*reinterpret_cast<const OpDim*>(h), t);

    case Kind::text:
        return draw_text(*reinterpret_cast<const OpText*>(h), t);

    default:
        return;
    }
}

void set_table(const OpTable& op)
{
    if (op.id < max_tables)
        std::ranges::copy(op.m, g_tables[op.id].front().data());

    blob_free(op.lut);
}

void set_light(const OpGrid& op)
{
    auto* levels = reinterpret_cast<const u8*>(op.levels);

    g_light.levels.assign(levels, levels + static_cast<size_t>(op.cols) * op.rows);
    g_light.cols = op.cols;
    g_light.rows = op.rows;
    g_light.cell = std::max<int>(op.cell, 1);

    for (int l = 0; l < light_levels; l++)
        g_light.factors[l] = { op.k[l][0], op.k[l][1], op.k[l][2], 0 };

    blob_free(op.levels);

    if (g.device)
        upload_light();
}

void paint_restore()
{
    upload_light();
}

void paint_release()
{
    g_grid = {};
    g_map = {};
    g_self = {};
}

}
