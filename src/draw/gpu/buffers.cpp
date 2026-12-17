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
int g_k = 1;

/* a buffer's texels a pixel at ui x the world's scale, within the largest texture */
int scale_of(float ui, Size size)
{
    int s = std::clamp(static_cast<int>(std::ceil(g_k * ui - 0.01f)), 1, 8);

    return std::clamp(g.max_texture / std::max({ size.w, size.h, 1 }), 1, s);
}

Rect16 whole(const Buffer& f)
{
    return { 0, 0, static_cast<i16>(f.size.w), static_cast<i16>(f.size.h) };
}

/* a buffer at another scale: what it shows resampled */
void rescale(Buf b, float ui)
{
    Buffer& f = g_buffers[b];

    f.ui = ui;

    if (!f.tex || scale_of(ui, f.size) == f.s)
        return;

    Tex old = std::exchange(f.tex, {});

    draw_source(target_of(b), whole(f), { &old, static_cast<float>(f.size.w), static_cast<float>(f.size.h), f.size, nullptr, false },
        { .cover = Cover::all }, { 1, 1, 0, 0 });
    buffer_drawn(b);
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
        f.s = scale_of(f.ui, f.size);

        if (!f.tex.make(f.size.w * f.s, f.size.h * f.s, bgra, true))
        {
            log_line("gpu: a {}x{} buffer at {}x could not be made", f.size.w, f.size.h, f.s);
            return {};
        }

        g.ctx->ClearRenderTargetView(f.tex.rtv.get(), Float4{ 0, 0, 0, 1 }.data());
    }

    float s = static_cast<float>(f.s);

    return { &f.tex, s, s, 0, 0 };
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
        buffer_drawn(op.h.dst);
    }
}

void buffer_release(Buf b)
{
    g_buffers[b] = {};
}

void buffer_hold(const OpHold& op)
{
    Buffer& f = g_buffers[op.h.dst];

    rescale(op.h.dst, op.ui);
    f.remade = op.remade;

    if (f.remade)
        f.kept = {};
}

void buffer_drawn(Buf b)
{
    g_buffers[b].drawn = g_frame + 1;
    g_buffers[b].kept.now = false;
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
    if (game.w <= 0 || game.h <= 0)
        return;

    float need = std::max(static_cast<float>(shown.w) / game.w, static_cast<float>(shown.h) / game.h);
    int k = std::clamp(static_cast<int>(std::ceil(need - 0.05f)), 1, 4);

    if (k == g_k)
        return;

    log_line("gpu: the world at {}x (was {}x)", k, g_k);
    g_k = k;
    pictures::set_scale(k);
    pictures_rescale();

    for (int b = 1; b < max_buffers; b++)
        rescale(static_cast<Buf>(b), g_buffers[b].ui);

    /* shown resampled until the game draws them again */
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
