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

/* factors of red, green and blue, as a texture has them */
using Half4 = std::array<_Float16, 4>;

/* the light as last sent */
struct
{
    std::vector<Half4> cells;                   /* each cell's factors; none: no light */
    int cols, rows, cell;
    std::array<Float4, light_levels> levels;    /* each level's */
} g_light;

Tex g_cells;                    /* its cells */
Tex g_map;                      /* a light map (DimKind::map) */
Tex g_self;                     /* what a draw reads of its own source */
List g_particles;               /* an operation's */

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

    for (const Tex* to : { t.tex, t.also })
        if (to)
            g.ctx->CopySubresourceRegion(to->tex.get(), 0, px.left, px.top, 0, s.tex->tex.get(), 0, &part);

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

    draw_source(t, op.src && op.mode.cover == Cover::key ? drawn_part(op) : op.clip, *s, op.mode, map);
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
    {
        for (const Tex* to : { t.tex, t.also })
            if (to)
                g.ctx1->ClearView(to->rtv.get(), c.data(), &*px, 1);
    }
    else
        rectangles(t, constants_for(t, op.r), *px, g.ps_solid.get(), { { { float4(op.r.x0, op.r.y0, op.r.x1, op.r.y1), {}, c } } }, nullptr);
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

    rectangles(t, constants_for(t, op.clip), *px, g.ps_solid.get(), list, nullptr);
}

void particles(const OpParticles& op, const Target& t)
{
    const auto px = pixels_of(t, op.clip);
    const std::span list(reinterpret_cast<const Particle*>(&op + 1), op.n);

    if (!px || (!g_particles.buffer && !g_particles.make(most_particles * sizeof(Particle) / sizeof(Float4))) || !g_particles.write(std::as_bytes(list)))
        return;

    triangles(t, constants_for(t, op.clip), *px, g.vs_particle.get(), g.ps_particle.get(), slot_particles, g_particles, op.n * 6, g.over.get());
}

void dim(const OpDim& op, const Target& t)
{
    auto px = pixels_of(t, op.r);

    if (!px)
        return;

    Constants c = constants_for(t, op.r);

    c.mode[0] = static_cast<u32>(op.dim);
    c.lv[0] = std::ldexp(1.0f, -op.level);

    if (op.dim == DimKind::table)
    {
        if (op.table >= max_tables || !copy_below(t, *px))
            return;

        c.m = g_tables[op.table];
        return quad(t, c, *px, g.ps_tint.get(), nullptr, nullptr);
    }

    if (op.dim == DimKind::map)
    {
        if (!g_map.room(op.mw, op.mh, DXGI_FORMAT_R8_UINT))
            return;

        D3D11_BOX part = box(0, 0, op.mw, op.mh);

        g_map.write(&op + 1, op.mw, &part);
        g_map.bind(slot_map);
        c.grid = float4(0, 0, op.mx, op.my);
    }

    quad(t, c, *px, g.ps_dim.get(), nullptr, g.times.get());
}

/* the light onto the GPU */
void upload_light()
{
    if (g_light.cells.empty() || !g_cells.make(g_light.cols, g_light.rows, DXGI_FORMAT_R16G16B16A16_FLOAT))
    {
        g_cells = {};
        return;
    }

    g_cells.write(g_light.cells.data(), g_light.cols * static_cast<int>(sizeof(Half4)));
    g_cells.bind(slot_light);
}

/*
 * How a draw is lit: from the cells, a point at the uv p * xy + zw of them (a
 * row R is centred on y = cell R - (cell / 2 - 0.5), a column C on x = cell C
 * + cell / 2 - 0.5, as the game's scene pass has it; Light::row: along the
 * row lv is in), or evenly, at one level.
 */
void light(const Mode& m, Constants* c)
{
    if (m.light == Light::none || !g_cells)
        return;

    if (m.light == Light::fixed)
    {
        const Float4& k = g_light.levels[std::clamp<int>(m.lv, 0, light_levels - 1)];

        c->mode[3] = 2;
        c->lv = { c->lv[0], k[0], k[1], k[2] };
        return;
    }

    float w = static_cast<float>(g_light.cell) * g_light.cols, h = static_cast<float>(g_light.cell) * g_light.rows;

    c->mode[3] = 1;
    c->grid = m.light == Light::row ? Float4{ 1 / w, 0, 0, (m.lv / g_light.cell + 0.5f) / g_light.rows } :
        Float4{ 1 / w, 1 / h, 0, (g_light.cell - 1) / h };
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

        return Source{ tex, static_cast<float>(f.size.w), static_cast<float>(f.size.h), f.size, nullptr, tex == t.tex };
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

    c.map = map;
    c.src = { s.w, s.h, 1 / s.w, 1 / s.h };
    c.mode = { static_cast<u32>(m.cover), static_cast<u32>(m.colour), static_cast<u32>(m.blend), 0 };
    c.c0 = colour(m.c0);
    c.c1 = colour(m.c1);
    c.mask = { m.c1, s.outline != nullptr };
    c.lv[0] = m.level / 16.0f;
    light(m, &c);

    if (m.table < max_tables)
        c.m = g_tables[m.table];

    if (m.blend == Blend::shade && m.c0 < max_tables)
        c.n = g_tables[m.c0];

    /*
     * The source's texels a target pixel. A draw that needs neither what is
     * there nor the original's outline takes a shader without them: with one
     * sample, or with four where the source is made smaller, up to twice
     * (more: the mean over the pixel's footprint, ps_draw). A copy texel for
     * texel is the GPU's copy.
     */
    float fx = std::abs(map[0]) * s.tex->w / (s.w * t.ax), fy = std::abs(map[1]) * s.tex->h / (s.h * t.ay);
    auto same = [](float f) { return std::abs(f - 1) < 1e-5f; };
    bool reads = m.blend == Blend::shade || m.blend == Blend::glow;
    bool opaque = m.cover == Cover::all && m.blend == Blend::replace;

    if (opaque && m.colour == Colour::source && !c.mode[3] && !s.outline && same(fx) && same(fy) && copy_texels(t, *px, s, map))
        return;

    float most = std::max(fx, fy);
    ID3D11PixelShader* ps = (reads || s.outline || most > 2.01f ? g.ps_draw : most > 1.05f ? g.ps_draw_four : g.ps_draw_one).get();

    if (reads && !copy_below(t, *px))
        return;

    if (s.outline)
        s.outline->bind(slot_outline);

    quad(t, c, *px, ps, s.tex->srv.get(), reads || opaque ? nullptr : g.over.get());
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

    case Kind::particles:
        return particles(*reinterpret_cast<const OpParticles*>(h), t);

    default:
        return;
    }
}

void set_table(const OpTable& op)
{
    if (op.id < max_tables)
        std::ranges::copy(op.m, g_tables[op.id].front().data());
}

void set_light(const OpGrid& op)
{
    std::span levels(reinterpret_cast<const u8*>(op.levels), static_cast<size_t>(op.cols) * op.rows);
    std::array<Half4, light_levels> halves;

    for (int l = 0; l < light_levels; l++)
    {
        auto [r, gr, b] = op.k[l];

        g_light.levels[l] = { r, gr, b, 0 };
        halves[l] = { static_cast<_Float16>(r), static_cast<_Float16>(gr), static_cast<_Float16>(b), 0 };
    }

    g_light.cols = op.cols;
    g_light.rows = op.rows;
    g_light.cell = std::max<int>(op.cell, 1);
    g_light.cells.resize(levels.size());
    std::ranges::transform(levels, g_light.cells.begin(), [&](u8 l) { return halves[std::min<int>(l, light_levels - 1)]; });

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
    g_cells = {};
    g_map = {};
    g_self = {};
    g_particles = {};
}

}
