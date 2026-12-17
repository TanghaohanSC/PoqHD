#include "draw/gpu/buffers.hpp"

#include "base/log.hpp"
#include "draw/gpu/paint.hpp"
#include "draw/pictures.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace draw::gpu
{

u32 g_frame;

namespace
{

constexpr u32 settled = 30;         /* frames not drawn into: it is kept */
constexpr int copies = 2;           /* asked for a frame */

std::array<Buffer, max_buffers> g_buffers;
Size g_game = { 1, 1 }, g_shown = { 1, 1 };     /* the game's picture, and the size it is shown at */

/* the whole number of texels a pixel for what is shown at ui x the picture's scale: as sharp as that, or a little less */
int texels_for(float ui)
{
    float need = std::max(static_cast<float>(g_shown.w) / g_game.w, static_cast<float>(g_shown.h) / g_game.h) * ui;

    return std::clamp(static_cast<int>(std::ceil(need - 0.05f)), 1, 8);
}

/* the texture a buffer should have, within the largest there can be */
Size texels_of(const Buffer& f)
{
    const auto [w, h] = f.size;

    /* (no smaller than the game's: its lines are one pixel wide) */
    if (f.density == Density::screen)
        return { std::clamp(w * g_shown.w / g_game.w, w, std::max(w, g.max_texture)),
            std::clamp(h * g_shown.h / g_game.h, h, std::max(h, g.max_texture)) };

    int s = texels_for(f.ui);

    if (f.density == Density::art)
        s = std::min(s, art_scale);

    s = std::clamp(g.max_texture / std::max({ w, h, 1 }), 1, s);
    return { w * s, h * s };
}

Rect16 whole(const Buffer& f)
{
    return { 0, 0, static_cast<i16>(f.size.w), static_cast<i16>(f.size.h) };
}

/* its texture is another now than the one kept */
void changed(Buffer& f)
{
    f.drawn = g_frame + 1;
    f.kept.now = false;
}

/* a buffer's texture the one it should have, what it shows resampled; true: it was not */
bool refit(Buf b)
{
    Buffer& f = g_buffers[b];

    if (!f.tex || texels_of(f) == Size{ f.tex.w, f.tex.h })
        return false;

    Tex old = std::exchange(f.tex, {});

    const Rect16 covered = f.covered;

    draw_source(target_of(b), whole(f), { &old, static_cast<float>(f.size.w), static_cast<float>(f.size.h), f.size, nullptr, false },
        { .cover = Cover::all }, { 1, 1, 0, 0 });
    f.covered = covered;
    changed(f);
    return true;
}

/* the copy asked for frames ago, if it is there and still what the texture holds */
void take_copy(Buffer& f)
{
    HRESULT hr = mapped(f.kept.copy.get(), D3D11_MAP_FLAG_DO_NOT_WAIT, [&](const u8* texels, size_t pitch) {
        if (f.drawn > f.kept.asked)
            return;

        size_t row = static_cast<size_t>(f.tex.w) * 4;

        f.kept.w = f.tex.w;
        f.kept.h = f.tex.h;
        f.kept.texels.resize(row * f.tex.h);
        f.kept.now = true;

        for (int y = 0; y < f.tex.h; y++)
            std::memcpy(f.kept.texels.data() + y * row, texels + y * pitch, row);
    });

    if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
        f.kept.copy.reset();
}

}

Buffer& buffer(Buf b)
{
    return g_buffers[b];
}

Target target_of(Buf b)
{
    Buffer& f = g_buffers[b];

    if (!b || !f.live)
        return {};

    if (!f.tex)
    {
        Size texels = texels_of(f);

        if (!f.tex.make(texels.w, texels.h, bgra, true))
        {
            log_line("gpu: a {}x{} texture for a {}x{} buffer could not be made", texels.w, texels.h, f.size.w, f.size.h);
            return {};
        }

        g.ctx->ClearRenderTargetView(f.tex.rtv.get(), Float4{ 0, 0, 0, 1 }.data());
        f.covered = whole(f);
    }

    return { &f.tex, static_cast<float>(f.tex.w) / f.size.w, static_cast<float>(f.tex.h) / f.size.h, 0, 0 };
}

void buffer_create(const OpCreate& op)
{
    Buffer& f = g_buffers[op.h.dst];

    f = {};
    f.size = { op.w, op.h_ };
    f.live = true;

    if (op.pic == no_pic || !g.device)
        return;

    Target t = target_of(op.h.dst);

    if (auto s = source_of(0, op.pic, t); t.tex && s)
    {
        draw_source(t, whole(f), *s, { .cover = Cover::all }, { 1, 1, 0, 0 });
        changed(f);
    }
}

void buffer_release(Buf b)
{
    g_buffers[b] = {};
}

void buffer_hold(const OpHold& op)
{
    Buffer& f = g_buffers[op.h.dst];

    f.ui = op.ui;
    f.density = op.density;
    f.remade = op.remade;
    refit(op.h.dst);

    if (f.remade)
        f.kept = {};
}

void buffer_drawn(const Head* h)
{
    Buffer& f = g_buffers[h->dst];
    const Rect16 r = extent(h);
    Rect16 now = r;                 /* what it has of it */
    bool over = false;              /* nothing of what was there is left */

    if (h->kind == Kind::fill)
    {
        over = true;

        if (reinterpret_cast<const OpFill*>(h)->colour == key565)
            now = {};
    }
    else if (h->kind == Kind::draw)
    {
        auto& op = *reinterpret_cast<const OpDraw*>(h);

        over = op.mode.cover == Cover::all && op.mode.blend == Blend::replace;

        if (op.src)
            now = drawn_part(op);
    }

    f.covered = over && r.holds(f.covered) ? now : unite(f.covered, now);
    changed(f);
}

Rect16 drawn_part(const OpDraw& op)
{
    const Rect16& c = g_buffers[op.src].covered;

    if (c.empty())
        return {};

    /* (mirrored, or its see-through pixels drawn in a colour) */
    if (op.mode.flip || op.mode.colour == Colour::two)
        return op.clip;

    /* a pixel more around: the filter's */
    auto within = [](int v, i16 least, i16 most) { return static_cast<i16>(std::clamp<int>(v, least, std::max(least, most))); };

    return { within(c.x0 + op.dx - 1, op.clip.x0, op.clip.x1), within(c.y0 + op.dy - 1, op.clip.y0, op.clip.y1),
        within(c.x1 + op.dx + 1, op.clip.x0, op.clip.x1), within(c.y1 + op.dy + 1, op.clip.y0, op.clip.y1) };
}

Image buffer_read(Buf b, Rect16 r)
{
    Target t = target_of(b);
    auto px = pixels_of(t, r);

    if (!px)
        return {};

    D3D11_BOX part = box(px->left, px->top, px->right, px->bottom);

    return read_back(t.tex->tex.get(), &part, true);
}

Image buffer_read_reduced(Buf b)
{
    Target t = target_of(b);
    Image all = t.tex ? read_back(t.tex->tex.get(), nullptr, false) : Image{};

    return all && all.size() != g_buffers[b].size ? reduced(all, g_buffers[b].size) : all;
}

void buffers_scale(Size game, Size shown)
{
    if (game.w <= 0 || game.h <= 0 || (game == g_game && shown == g_shown))
        return;

    int was = texels_for(1);

    g_game = game;
    g_shown = shown;

    if (int k = texels_for(1); k != was)
    {
        log_line("gpu: buffers at {}x (were {}x)", k, was);
        pictures::set_scale(k);
        pictures_rescale();
    }

    /* (the screen is drawn anew for each frame) */
    bool resampled = false;

    for (int b = 1; b < max_buffers; b++)
        if (refit(static_cast<Buf>(b)) && g_buffers[b].density != Density::screen)
            resampled = true;

    /* shown so until the game draws them again */
    if (resampled)
        repaint();
}

void buffers_keep()
{
    int asked = 0;

    for (Buffer& f : g_buffers)
    {
        if (f.kept.copy)
            take_copy(f);
        else if (asked < copies && f.live && f.tex && !f.remade && f.drawn && !f.kept.now && g_frame + 1 - f.drawn >= settled &&
            (f.kept.copy = staged(f.tex.tex.get())))
        {
            f.kept.asked = g_frame + 1;
            asked++;
        }
    }
}

void buffers_restore()
{
    int n = 0;
    size_t bytes = 0;

    for (Buffer& f : g_buffers)
    {
        bytes += f.kept.texels.size();

        if (!f.live || !f.kept.now || !f.tex.make(f.kept.w, f.kept.h, bgra, true))
            continue;

        f.tex.write(f.kept.texels.data(), f.kept.w * 4);
        n++;
        dev_log("gpu: buffer {} ({}x{}) as it was kept", &f - g_buffers.data(), f.size.w, f.size.h);
    }

    log_line("gpu: {} buffers made again as they were kept ({} MB kept)", n, bytes >> 20);
}

void buffers_release()
{
    for (Buffer& f : g_buffers)
    {
        f.tex = {};
        f.kept.copy.reset();
    }
}

}
