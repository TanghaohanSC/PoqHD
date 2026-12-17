#include "draw/gpu/buffers.hpp"
#include "draw/gpu/paint.hpp"

#include "draw/pictures.hpp"

#include <algorithm>
#include <vector>

namespace draw::gpu
{

namespace
{

/* a picture's textures, while the picture is this entry (gen) */
struct Entry
{
    u16 gen = 0;
    u32 used = 0;               /* the frame it was last drawn */
    Tex own, redrawn;
};

constexpr size_t budget = size_t(768) << 20;

std::array<Entry, max_pictures> g_entries;
size_t g_bytes;

size_t bytes_of(const Tex& t)
{
    return static_cast<size_t>(t.w) * t.h * 4;
}

void let_go(Tex& t)
{
    g_bytes -= bytes_of(t);
    t = {};
}

/* (a pack's is read again when it is next drawn) */
void let_go_redrawn(Entry& e)
{
    if (!e.redrawn)
        return;

    pictures::hd_gone(static_cast<Pic>(&e - g_entries.data()), e.gen);
    let_go(e.redrawn);
}

void let_go(Entry& e)
{
    let_go_redrawn(e);
    let_go(e.own);
}

u32 premultiplied(u32 r, u32 g, u32 b, u32 a)
{
    return a << 24 | r * a / 255 << 16 | g * a / 255 << 8 | b * a / 255;
}

/* w x h made, texel i texel(i) */
template <class F>
bool make(Tex& t, int w, int h, F texel)
{
    std::vector<u32> texels(static_cast<size_t>(w) * h);

    if (!t.make(w, h, bgra))
        return false;

    for (size_t i = 0; i < texels.size(); i++)
        texels[i] = texel(i);

    t.write(texels.data(), w * 4);
    g_bytes += bytes_of(t);
    return true;
}

}

std::optional<PictureTex> picture_texture(Pic pic)
{
    pictures::Picture* p = pic < max_pictures ? pictures::get(pic) : nullptr;

    if (!p || p->px.empty())
        return std::nullopt;

    Entry& e = g_entries[pic];

    if (e.own && e.gen != p->gen)
        let_go(e);

    e.used = g_frame;

    if (!e.own)
    {
        bool made = make(e.own, p->w, p->h, [p](size_t i) {
            auto [r, g, b] = rgb8(p->px[i]);

            /* alpha 0: the key colour only (a pixel of no alpha is still not keyed) */
            return premultiplied(r, g, b, p->px[i] == key565 ? 0 : p->alpha.empty() ? 255 : std::max<u32>(p->alpha[i], 1));
        });

        if (!made)
            return std::nullopt;

        e.gen = p->gen;
    }

    if (!e.redrawn && pictures::hd_ready(pic))
    {
        const u8* px = p->hd.px.data();

        if (make(e.redrawn, p->hd.w, p->hd.h, [px](size_t i) { return premultiplied(px[i * 4], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3]); }))
            pictures::hd_uploaded(pic);
        else
            pictures::hd_unusable(pic);
    }

    if (!e.redrawn)
        return PictureTex{ &e.own, &e.own, { p->w, p->h } };

    return PictureTex{ &e.redrawn, pictures::own_outline(*p) ? nullptr : &e.own, { p->w, p->h } };
}

bool picture_redrawn(Pic pic)
{
    return pic < max_pictures && g_entries[pic].redrawn;
}

void pictures_rescale()
{
    for (Entry& e : g_entries)
    {
        pictures::Picture* p = e.redrawn ? pictures::get(static_cast<Pic>(&e - g_entries.data())) : nullptr;

        if (int k = p ? pictures::pack_scale(*p) : 0; k && e.redrawn.w != p->w * k)
            let_go_redrawn(e);
    }
}

void pictures_trim()
{
    if (g_bytes <= budget)
        return;

    for (u32 age : { 600u, 120u, 10u })
    {
        for (Entry& e : g_entries)
            if (e.own && g_frame - e.used > age)
                let_go(e);

        if (g_bytes <= budget / 4 * 3)
            return;
    }
}

void pictures_release()
{
    for (Entry& e : g_entries)
        let_go(e);
}

}
