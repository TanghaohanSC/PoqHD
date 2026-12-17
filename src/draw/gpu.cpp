/*
 * The GPU: executes the operation stream (ops.hpp) on GPU buffers and
 * presents the frame (docs/architecture.md, 5-7). The render thread.
 *
 * A GPU buffer holds a game buffer at S texels a pixel (S = K, the world's
 * scale, times its own: a window's is shown at the UI size), BGRA,
 * premultiplied, alpha where it is not the key colour. Pictures are drawn
 * from their redrawn version when it is there, else from their pixels.
 * Operations of a route (ui.cpp) are kept for the frame and executed at
 * present onto it, placed as the frame's list of routes has them. A frame
 * waits for the swap chain unless a newer one is already there: then it is
 * not shown (its operations are executed all the same), so the newest frame
 * is shown at each refresh.
 */
#include "draw.hpp"
#include "pictures.hpp"

#include <initguid.h>
#include <d3d11_1.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>

extern "C" {
#include "core.h"
#include "poqhd.h"
#include "poqhd_dwrite.h"
#define LODEPNG_NO_COMPILE_CPP
#include "lodepng.h"
}

#include "poqhd_com.h"
#include "gpu_shaders.h"

namespace draw::gpu
{

namespace
{

/* the draw constants (gpu.hlsl's cbuffer draw) */
struct Constants
{
    float rect[4];
    float place[4];
    float target[4];
    float map[4];
    float src[4];
    u32 mode[4];
    float c0[4];
    float c1[4];
    float lv[4];
    float m[3][4];
    float n[3][4];
    float grid[4];
    u32 mask[4];
};

struct Tex
{
    com_ptr<ID3D11Texture2D> tex;
    com_ptr<ID3D11ShaderResourceView> srv;
    com_ptr<ID3D11RenderTargetView> rtv;
    int w = 0, h = 0;

    void reset()
    {
        rtv.reset();
        srv.reset();
        tex.reset();
        w = h = 0;
    }
};

/* a game buffer's */
struct Buffer
{
    int w, h;                   /* the game's size */
    float ui;                   /* its scale relative to the world's */
    int s;                      /* texels a pixel */
    bool live;
    bool remade;                /* what it holds the game makes again: not kept */
    Tex t;
    u32 drawn;                  /* the frame (+ 1) it was last drawn into, 0: not yet */

    /* what it holds, kept in memory once it stops changing (a lost device loses the texture) */
    heap_array<u8> kept;
    int kept_w, kept_h;         /* its texels */
    bool kept_now;              /* what the texture holds */
    u32 copied;                 /* the frame (+ 1) the copy on its way was asked for */
    com_ptr<ID3D11Texture2D> copy;

    /* drawn into: what is kept no longer what it holds */
    void touched(u32 frame)
    {
        drawn = frame + 1;
        kept_now = false;
    }

    /* nothing kept */
    void unkeep()
    {
        copy.reset();
        kept.reset();
        kept_w = kept_h = 0;
        kept_now = false;
    }

    /* a new buffer, or none */
    void clear()
    {
        t.reset();
        unkeep();
        remade = false;
        drawn = 0;
    }
};

/* a picture's textures, while the picture is this entry (gen) */
struct PicTex
{
    u16 gen;
    bool made;
    u32 used;                   /* the frame it was last drawn */
    Tex orig, hd;
};

/* where a draw lands: target pixel = p * a + b, p in the destination's game pixels */
struct Target
{
    Tex* t;
    float ax, ay, bx, by;
};

struct Device
{
    HWND hwnd;
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<ID3D11DeviceContext1> ctx1;   /* ClearView, if the driver has it (WDDM 1.2 and later) */
    int max_tex;                /* the widest and highest texture (8192 below feature level 11) */
    com_ptr<IDXGISwapChain1> swapchain;
    win_handle frame_wait;
    UINT sc_flags;
    bool tearing;
    int bb_w, bb_h;

    com_ptr<ID3D11VertexShader> vs_draw, vs_rects, vs_particle;
    com_ptr<ID3D11PixelShader> ps_solid, ps_draw, ps_draw_one, ps_dim, ps_glyph, ps_present, ps_image, ps_video, ps_particle;
    com_ptr<ID3D11Buffer> cb, cb_k;
    com_ptr<ID3D11SamplerState> s_lin, s_pt;
    com_ptr<ID3D11BlendState> over;
    com_ptr<ID3D11RasterizerState> raster;

    Tex frame;                  /* the frame composed, the back buffer's size */
    Tex copy_dst, copy_src;     /* what a draw reads of its target, of its own source */
    Tex grid;                   /* the light grid, R8_UINT */
    Tex map;                    /* a light map (Flat), R8_UINT */
    Tex glyphs;                 /* the glyphs' coverage, R8 */
    Tex video, fps;
    DWORD video_serial, fps_serial;

    com_ptr<ID3D11Buffer> rects;
    com_ptr<ID3D11ShaderResourceView> rects_srv;
    com_ptr<ID3D11Buffer> particles;
    com_ptr<ID3D11ShaderResourceView> particles_srv;
};

Device& g = poqhd_static<Device>();

constexpr int max_rects = 8192;
constexpr int max_tables = 1024;
constexpr size_t pic_budget = size_t(768) << 20;

Buffer g_buf[max_buffers];
PicTex g_pic[max_pictures];
size_t g_pic_bytes;
float g_table[max_tables][12];
int g_k = 1;                    /* the world's scale */
u32 g_frame;
bool g_grid_ok;
int g_grid_cell = 4;
volatile LONG g_screenshot;

/* the routed operations of the frame being made, in order */
std::byte* g_routed;
size_t g_routed_n, g_routed_cap;

/* ---- textures ---- */

bool tex_make(Tex* t, int w, int h, DXGI_FORMAT fmt, bool target)
{
    if (t->tex && t->w == w && t->h == h)
        return true;

    t->reset();

    if (w <= 0 || h <= 0 || w > g.max_tex || h > g.max_tex)
        return false;

    D3D11_TEXTURE2D_DESC d = {};

    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (target ? D3D11_BIND_RENDER_TARGET : 0);

    if (FAILED(g.device->CreateTexture2D(&d, nullptr, t->tex.put())) ||
        FAILED(g.device->CreateShaderResourceView(t->tex, nullptr, t->srv.put())) ||
        (target && FAILED(g.device->CreateRenderTargetView(t->tex, nullptr, t->rtv.put()))))
    {
        t->reset();
        return false;
    }

    t->w = w;
    t->h = h;
    return true;
}

/* at least w x h (grown, never shrunk) */
bool tex_room(Tex* t, int w, int h, DXGI_FORMAT fmt, bool target)
{
    return t->tex && t->w >= w && t->h >= h ? true : tex_make(t, std::max(w, t->w), std::max(h, t->h), fmt, target);
}

constexpr DXGI_FORMAT bgra = DXGI_FORMAT_B8G8R8A8_UNORM;

/* ---- drawing ---- */

void cb_write(const Constants& c)
{
    D3D11_MAPPED_SUBRESOURCE m;

    if (SUCCEEDED(g.ctx->Map(g.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        std::memcpy(m.pData, &c, sizeof(c));
        g.ctx->Unmap(g.cb, 0);
    }
}

void target_set(const Target& t)
{
    D3D11_VIEWPORT vp = { 0, 0, static_cast<float>(t.t->w), static_cast<float>(t.t->h), 0, 1 };
    ID3D11RenderTargetView* rtv = t.t->rtv;

    g.ctx->OMSetRenderTargets(1, &rtv, nullptr);
    g.ctx->RSSetViewports(1, &vp);
}

/* the first pixel whose centre is at or past an edge */
long pixel_at(float edge)
{
    return static_cast<long>(std::ceil(edge - 0.5f));
}

/*
 * A rectangle of game pixels in the target's pixels: those whose centres it
 * holds, as a quad of it covers them; false: nothing of it
 */
bool to_pixels(const Target& t, Rect16 r, D3D11_RECT* out)
{
    out->left = std::max(0L, pixel_at(r.x0 * t.ax + t.bx));
    out->top = std::max(0L, pixel_at(r.y0 * t.ay + t.by));
    out->right = std::min(static_cast<long>(t.t->w), pixel_at(r.x1 * t.ax + t.bx));
    out->bottom = std::min(static_cast<long>(t.t->h), pixel_at(r.y1 * t.ay + t.by));
    return out->right > out->left && out->bottom > out->top;
}

void constants_base(Constants* c, const Target& t, Rect16 r)
{
    *c = {};
    c->rect[0] = r.x0;
    c->rect[1] = r.y0;
    c->rect[2] = r.x1;
    c->rect[3] = r.y1;
    c->place[0] = t.ax;
    c->place[1] = t.ay;
    c->place[2] = t.bx;
    c->place[3] = t.by;
    c->target[0] = static_cast<float>(t.t->w);
    c->target[1] = static_cast<float>(t.t->h);
    c->target[2] = 1.0f / t.t->w;
    c->target[3] = 1.0f / t.t->h;
}

void colour565(float* out, u16 c)
{
    out[0] = (c >> 11 & 31) / 31.0f;
    out[1] = (c >> 5 & 63) / 63.0f;
    out[2] = (c & 31) / 31.0f;
    out[3] = 1;
}

/* what the target has within r copied where the shaders read it (tdst) */
bool copy_target(const Target& t, const D3D11_RECT& px)
{
    if (!tex_room(&g.copy_dst, t.t->w, t.t->h, bgra, false))
        return false;

    D3D11_BOX box = { static_cast<UINT>(px.left), static_cast<UINT>(px.top), 0, static_cast<UINT>(px.right),
        static_cast<UINT>(px.bottom), 1 };

    g.ctx->CopySubresourceRegion(g.copy_dst.tex, 0, px.left, px.top, 0, t.t->tex, 0, &box);

    ID3D11ShaderResourceView* srv = g.copy_dst.srv;

    g.ctx->PSSetShaderResources(1, 1, &srv);
    return true;
}

/* a quad of c.rect, scissored to px */
void quad(const Constants& c, const D3D11_RECT& px, ID3D11PixelShader* ps, ID3D11ShaderResourceView* src, bool blend)
{
    cb_write(c);
    g.ctx->RSSetScissorRects(1, &px);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g.ctx->VSSetShader(g.vs_draw, nullptr, 0);
    g.ctx->PSSetShader(ps, nullptr, 0);
    g.ctx->PSSetShaderResources(0, 1, &src);
    g.ctx->OMSetBlendState(blend ? g.over.get() : nullptr, nullptr, 0xFFFFFFFF);
    g.ctx->Draw(4, 0);
}

/* n rectangles (3 float4 each, n at most max_rects) from data, scissored to px */
void rect_list(const Constants& c, const D3D11_RECT& px, ID3D11PixelShader* ps, const float* data, int n, bool blend)
{
    D3D11_MAPPED_SUBRESOURCE m;

    if (n <= 0 || n > max_rects || FAILED(g.ctx->Map(g.rects, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;

    std::memcpy(m.pData, data, static_cast<size_t>(n) * 12 * sizeof(float));
    g.ctx->Unmap(g.rects, 0);
    cb_write(c);
    g.ctx->RSSetScissorRects(1, &px);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->VSSetShader(g.vs_rects, nullptr, 0);
    g.ctx->VSSetShaderResources(5, 1, g.rects_srv.addr());
    g.ctx->PSSetShader(ps, nullptr, 0);
    g.ctx->OMSetBlendState(blend ? g.over.get() : nullptr, nullptr, 0xFFFFFFFF);
    g.ctx->Draw(n * 6, 0);
}

/* ---- buffers ---- */

/* a w x h buffer's texels a pixel at ui x the world's scale, within the largest texture */
int scale_of(float ui, int w, int h)
{
    int s = std::clamp(static_cast<int>(std::ceil(g_k * ui - 0.01f)), 1, 8);

    return std::clamp(g.max_tex / std::max({ w, h, 1 }), 1, s);
}

/* its texture, made (as it starts: black or see-through) if it has none; nullptr: none */
Tex* buf_tex(Buf b)
{
    Buffer& f = g_buf[b];

    if (!b || !f.live)
        return nullptr;

    if (!f.t.tex)
    {
        f.s = scale_of(f.ui, f.w, f.h);

        if (!tex_make(&f.t, f.w * f.s, f.h * f.s, bgra, true))
        {
            poqhd_log("gpu: a %dx%d buffer at %dx could not be made\n", f.w, f.h, f.s);
            return nullptr;
        }

        const float black[4] = { 0, 0, 0, 1 };

        g.ctx->ClearRenderTargetView(f.t.rtv, black);
    }

    return &f.t;
}

Target buf_target(Buf b)
{
    Tex* t = buf_tex(b);

    return { t, static_cast<float>(g_buf[b].s), static_cast<float>(g_buf[b].s), 0, 0 };
}

/* ---- pictures ---- */

/* its redrawn version's texture let go (a pack's is read again when next drawn) */
void pic_free_hd(PicTex& p)
{
    if (!p.hd.tex)
        return;

    pictures::hd_gone(static_cast<Pic>(&p - g_pic), p.gen);
    g_pic_bytes -= static_cast<size_t>(p.hd.w) * p.hd.h * 4;
    p.hd.reset();
}

void pic_free(PicTex& p)
{
    pic_free_hd(p);
    g_pic_bytes -= static_cast<size_t>(p.orig.w) * p.orig.h * 4;
    p.orig.reset();
    p.made = false;
}

bool upload(Tex* t, int w, int h, const u32* px)
{
    if (!tex_make(t, w, h, bgra, false))
        return false;

    g.ctx->UpdateSubresource(t->tex, 0, nullptr, px, static_cast<UINT>(w) * 4, 0);
    g_pic_bytes += static_cast<size_t>(w) * h * 4;
    return true;
}

/*
 * A picture's texture: its redrawn version if it has one (waited for if it
 * is being read), else its pixels; nullptr: none. *outline: what it covers by, its pixels (it
 * meets other pictures as it did), nullptr: the redrawn version's own alpha
 * (the sprites stand alone).
 */
const Tex* pic_tex(Pic id, int* w, int* h, ID3D11ShaderResourceView** outline)
{
    pictures::Picture* p = id < max_pictures ? pictures::get(id) : nullptr;

    if (!p || !p->orig)
        return nullptr;

    PicTex& c = g_pic[id];

    if (c.made && c.gen != p->gen)
        pic_free(c);

    *w = p->w;
    *h = p->h;
    c.used = g_frame;

    if (!c.made)
    {
        heap_array<u32> px;

        if (!px.alloc(static_cast<size_t>(p->w) * p->h))
            return nullptr;

        for (int i = 0; i < p->w * p->h; i++)
        {
            u16 v = p->orig[i];
            /* alpha 0: the key colour only (a pixel of no alpha is still not keyed) */
            u32 a = v == key565 ? 0 : p->alpha ? std::max<u32>(p->alpha[i], 1) : 255;
            Rgb8 c = rgb8(v);

            px[i] = a << 24 | (c.r * a / 255) << 16 | (c.g * a / 255) << 8 | c.b * a / 255;
        }

        if (!upload(&c.orig, p->w, p->h, px))
            return nullptr;

        c.gen = p->gen;
        c.made = true;
    }

    if (!c.hd.tex && pictures::hd_ready(id))
    {
        heap_array<u32> px;

        if (px.alloc(static_cast<size_t>(p->hd_w) * p->hd_h))
        {
            const u8* s = p->hd;

            for (int i = 0; i < p->hd_w * p->hd_h; i++, s += 4)
            {
                u32 a = s[3];

                px[i] = a << 24 | (s[0] * a / 255) << 16 | (s[1] * a / 255) << 8 | s[2] * a / 255;
            }

            if (upload(&c.hd, p->hd_w, p->hd_h, px))
                pictures::hd_uploaded(id);
            else
                pictures::hd_unusable(id);
        }
    }

    *outline = c.hd.tex && p->pak_outline ? nullptr : c.orig.srv.get();
    return c.hd.tex ? &c.hd : &c.orig;
}

/* textures of pictures not drawn for a while let go when they take too much */
void pic_trim()
{
    if (g_pic_bytes <= pic_budget)
        return;

    for (u32 age : { 600u, 120u, 10u })
    {
        for (PicTex& p : g_pic)
            if (p.made && g_frame - p.used > age)
                pic_free(p);

        if (g_pic_bytes <= pic_budget * 3 / 4)
            return;
    }
}

/* ---- the operations ---- */

/* a source: its texture and its size in game pixels (the texture's, at its scale) */
struct Src
{
    const Tex* tex;             /* the texture drawn from */
    float w, h;                 /* the texture in the source's game pixels */
    int gw, gh;                 /* the source's own size */
    ID3D11ShaderResourceView* outline;  /* what it covers by (pic_tex), nullptr: its own alpha */
    bool self;                  /* the target itself: drawn from a copy of what the draw reads (copy_source) */
};

bool src_of(Buf b, Pic pic, const Target& t, Src* s)
{
    s->outline = nullptr;
    s->self = false;

    if (b)
    {
        Tex* st = buf_tex(b);

        if (!st)
            return false;

        float k = static_cast<float>(g_buf[b].s);

        s->tex = st;
        s->w = st->w / k;
        s->h = st->h / k;
        s->gw = g_buf[b].w;
        s->gh = g_buf[b].h;
        s->self = st == t.t;
        return true;
    }

    int w, h;

    s->tex = pic_tex(pic, &w, &h, &s->outline);
    s->w = static_cast<float>(w);
    s->h = static_cast<float>(h);
    s->gw = w;
    s->gh = h;
    return s->tex != nullptr;
}

/* a buffer drawn into itself: the part px reads of it copied, at the same texels, into copy_src, drawn from */
bool copy_source(const Target& t, const D3D11_RECT& px, const float* map, Src* s)
{
    const Tex* st = s->tex;
    float k = st->w / s->w;     /* texels a source pixel */

    /* the source texels under px's corners, a margin for the filter's neighbours */
    auto at = [&](long x, float a, float b, float m, float o) { return ((x - b) / a * m + o) * k; };
    float x0 = at(px.left, t.ax, t.bx, map[0], map[2]), x1 = at(px.right, t.ax, t.bx, map[0], map[2]);
    float y0 = at(px.top, t.ay, t.by, map[1], map[3]), y1 = at(px.bottom, t.ay, t.by, map[1], map[3]);
    auto edge = [](float v, int n) { return static_cast<UINT>(std::clamp(static_cast<int>(v), 0, n)); };
    D3D11_BOX box = { edge(std::floor(std::min(x0, x1)) - 2, st->w), edge(std::floor(std::min(y0, y1)) - 2, st->h), 0,
        edge(std::ceil(std::max(x0, x1)) + 2, st->w), edge(std::ceil(std::max(y0, y1)) + 2, st->h), 1 };

    if (box.left >= box.right || box.top >= box.bottom || !tex_room(&g.copy_src, st->w, st->h, bgra, false))
        return false;

    g.ctx->CopySubresourceRegion(g.copy_src.tex, 0, box.left, box.top, 0, st->tex, 0, &box);
    s->tex = &g.copy_src;
    s->w = g.copy_src.w / k;
    s->h = g.copy_src.h / k;
    return true;
}

void table_into(float (*m)[4], u16 id)
{
    if (id < max_tables)
        std::memcpy(m, g_table[id], sizeof(g_table[id]));
}

/*
 * A source copied into px texel for texel, as the shader would draw it
 * (the source at the target's density, unflipped, on whole pixels, all of
 * px within it); false: not such a draw, nothing done.
 */
bool copy_texels(const Target& t, const D3D11_RECT& px, const Src& s, const float* map)
{
    /* target pixel X of source texel X + o */
    float ox = map[2] * t.ax - t.bx, oy = map[3] * t.ay - t.by;

    if (map[0] != 1 || map[1] != 1 || t.bx != std::floor(t.bx) || t.by != std::floor(t.by) || ox != std::floor(ox) ||
        oy != std::floor(oy))
        return false;

    if (px.left + ox < 0 || px.top + oy < 0 || px.right + ox > s.tex->w || px.bottom + oy > s.tex->h)
        return false;

    D3D11_BOX box = { static_cast<UINT>(px.left + ox), static_cast<UINT>(px.top + oy), 0, static_cast<UINT>(px.right + ox),
        static_cast<UINT>(px.bottom + oy), 1 };

    g.ctx->CopySubresourceRegion(t.t->tex, 0, px.left, px.top, 0, s.tex->tex, 0, &box);
    return true;
}

/* the parts of a draw both OpDraw and OpStretch have */
void draw_with(const Target& t, Rect16 clip, Src s, Cover cover, Colour colour, Blend blend, Light light, u8 level,
    u16 c0, u16 c1, i16 lv, u16 table, const float* map)
{
    D3D11_RECT px;

    if (!t.t || !to_pixels(t, clip, &px) || (s.self && !copy_source(t, px, map, &s)))
        return;

    Constants c;

    constants_base(&c, t, clip);
    std::memcpy(c.map, map, sizeof(c.map));
    c.src[0] = s.w;
    c.src[1] = s.h;
    c.src[2] = 1.0f / s.w;
    c.src[3] = 1.0f / s.h;
    c.mode[0] = static_cast<u32>(cover);
    c.mode[1] = static_cast<u32>(colour);
    c.mode[2] = static_cast<u32>(blend);
    c.mode[3] = g_grid_ok || light == Light::fixed ? static_cast<u32>(light) : 0;
    colour565(c.c0, c0);
    colour565(c.c1, c1);
    c.mask[0] = c1;
    c.mask[1] = s.outline != nullptr;
    c.lv[0] = level / 16.0f;
    c.lv[2] = light == Light::fixed ? lv / 256.0f : lv;

    if (colour == Colour::table || blend == Blend::shade)
        table_into(c.m, table);

    if (blend == Blend::shade)
        table_into(c.n, c0);

    if (g_grid_ok)
    {
        c.grid[0] = static_cast<float>(g.grid.w);
        c.grid[1] = static_cast<float>(g.grid.h);
        c.grid[2] = static_cast<float>(g_grid_cell);
    }

    /* what is there read: a copy */
    bool reads = blend == Blend::shade || blend == Blend::glow;

    /*
     * The source's texels a target pixel: above 1.5 the shader takes the mean
     * over the pixel's footprint. A draw that needs neither that, nor what is
     * there, nor the original's outline, takes the shader without them
     * (ps_draw_one, the same result); a copy texel for texel is the GPU's copy.
     */
    float fx = std::abs(map[0]) * static_cast<float>(s.tex->w) / (s.w * t.ax);
    float fy = std::abs(map[1]) * static_cast<float>(s.tex->h) / (s.h * t.ay);
    bool one = !reads && !s.outline && std::max(fx, fy) <= 1.49f;

    if (one && cover == Cover::all && blend == Blend::replace && colour == Colour::source && c.mode[3] == 0 && fx == 1 && fy == 1 &&
        copy_texels(t, px, s, map))
        return;

    if (reads && !copy_target(t, px))
        return;

    if (s.outline)
        g.ctx->PSSetShaderResources(7, 1, &s.outline);

    target_set(t);
    quad(c, px, one ? g.ps_draw_one : g.ps_draw, s.tex->srv, !(reads || (cover == Cover::all && blend == Blend::replace)));
}

void exec_draw(const OpDraw* op, const Target& t)
{
    Src s;

    if (!t.t || !src_of(op->src, op->pic, t, &s))
        return;

    /* the source's game pixel under p: p - d, or mirrored across its extent */
    float map[4] = { 1, 1, static_cast<float>(-op->dx), static_cast<float>(-op->dy) };

    if (op->flip & flip_x)
        map[0] = -1, map[2] = static_cast<float>(op->dx + s.gw);

    if (op->flip & flip_y)
        map[1] = -1, map[3] = static_cast<float>(op->dy + s.gh);

    draw_with(t, op->clip, s, op->cover, op->colour, op->blend, op->light, op->level, op->c0, op->c1, op->lv, op->table, map);
}

void exec_stretch(const OpStretch* op, const Target& t)
{
    Src s;

    if (!t.t || op->to.empty() || !src_of(op->src, op->pic, t, &s))
        return;

    float kx = static_cast<float>(op->from.x1 - op->from.x0) / (op->to.x1 - op->to.x0);
    float ky = static_cast<float>(op->from.y1 - op->from.y0) / (op->to.y1 - op->to.y0);
    float map[4] = { kx, ky, op->from.x0 - op->to.x0 * kx, op->from.y0 - op->to.y0 * ky };

    draw_with(t, op->clip, s, op->cover, op->colour, op->blend, op->light, op->level, op->c0, op->c1, 0, op->table, map);
}

/* c (565; the key colour: see-through) premultiplied */
void solid(float* out, u16 c)
{
    if (c == key565)
        out[0] = out[1] = out[2] = out[3] = 0;
    else
        colour565(out, c);
}

void exec_fill(const OpFill* op, const Target& t)
{
    D3D11_RECT px;

    if (!t.t || !to_pixels(t, op->r, &px))
        return;

    float col[4];

    solid(col, op->colour);

    if (g.ctx1)
    {
        g.ctx1->ClearView(t.t->rtv, col, &px, 1);
        return;
    }

    /* a driver without ClearView: the rectangle drawn */
    const float data[12] = { static_cast<float>(op->r.x0), static_cast<float>(op->r.y0), static_cast<float>(op->r.x1),
        static_cast<float>(op->r.y1), 0, 0, 0, 0, col[0], col[1], col[2], col[3] };
    Constants c;

    constants_base(&c, t, op->r);
    target_set(t);
    rect_list(c, px, g.ps_solid, data, 1, false);
}

void exec_pixels(const OpPixels* op, const Target& t)
{
    D3D11_RECT px;

    if (!t.t || !op->n || !to_pixels(t, op->clip, &px))
        return;

    static float data[max_rects * 12];
    auto* run = reinterpret_cast<const Run*>(op + 1);
    float col[4];
    Constants c;

    solid(col, op->colour);
    constants_base(&c, t, op->clip);
    target_set(t);

    for (int done = 0; done < op->n;)
    {
        int k = std::min(op->n - done, max_rects);

        for (int i = 0; i < k; i++)
        {
            const Run& r = run[done + i];
            float* d = data + i * 12;

            d[0] = r.x;
            d[1] = r.y;
            d[2] = static_cast<float>(r.x + r.n);
            d[3] = static_cast<float>(r.y + 1);
            d[4] = d[5] = d[6] = d[7] = 0;
            std::memcpy(d + 8, col, sizeof(col));
        }

        rect_list(c, px, g.ps_solid, data, k, false);
        done += k;
    }
}

void exec_dim(const OpDim* op, const Target& t)
{
    D3D11_RECT px;

    if (!t.t || !to_pixels(t, op->r, &px) || !copy_target(t, px))
        return;

    Constants c;

    constants_base(&c, t, op->r);
    c.mode[0] = static_cast<u32>(op->dim);
    c.lv[0] = std::ldexp(1.0f, -op->level);

    if (op->dim == DimKind::table)
        table_into(c.m, op->table);

    if (op->dim == DimKind::map)
    {
        if (!tex_room(&g.map, op->mw, op->mh, DXGI_FORMAT_R8_UINT, false))
            return;

        D3D11_BOX box = { 0, 0, 0, static_cast<UINT>(op->mw), static_cast<UINT>(op->mh), 1 };

        g.ctx->UpdateSubresource(g.map.tex, 0, &box, op + 1, op->mw, 0);
        g.ctx->PSSetShaderResources(3, 1, g.map.srv.addr());
        c.grid[2] = op->mx;
        c.grid[3] = op->my;
    }

    target_set(t);
    quad(c, px, g.ps_dim, nullptr, false);
}

void exec_table(const OpTable* op)
{
    if (op->id < max_tables)
        std::memcpy(g_table[op->id], op->m, sizeof(op->m));

    blob_free(op->lut);
}

/* the light as last sent, kept to be made again with the device */
struct LightNow
{
    heap_array<u8> levels;
    int cols, rows, cap;
    float k[light_levels][4];
};

LightNow g_light;

/* the light's grid and factors onto the GPU */
void light_upload()
{
    g_grid_ok = false;

    if (g_light.cols > 0 && tex_make(&g.grid, g_light.cols, g_light.rows, DXGI_FORMAT_R8_UINT, false))
    {
        g.ctx->UpdateSubresource(g.grid.tex, 0, nullptr, g_light.levels.get(), g_light.cols, 0);
        g.ctx->PSSetShaderResources(2, 1, g.grid.srv.addr());
        g_grid_ok = true;
    }

    g.ctx->UpdateSubresource(g.cb_k, 0, nullptr, g_light.k, 0, 0);
}

void exec_grid(const OpGrid* op)
{
    const void* levels = blob_get(op->levels);
    int n = op->cols * op->rows;

    g_light.cols = 0;

    if (levels && op->cols > 0 && op->rows > 0 && n > g_light.cap)
        g_light.cap = g_light.levels.alloc(n) ? n : 0;

    if (levels && op->cols > 0 && op->rows > 0 && n <= g_light.cap)
    {
        std::memcpy(g_light.levels.get(), levels, n);
        g_light.cols = op->cols;
        g_light.rows = op->rows;
        g_grid_cell = std::max<int>(op->cell, 1);
    }

    for (int l = 0; l < light_levels; l++)
        for (int ch = 0; ch < 3; ch++)
            g_light.k[l][ch] = op->k[l][ch];

    if (g.device)
        light_upload();

    blob_free(op->levels);
}

void exec_create(const OpCreate* op)
{
    Buffer& f = g_buf[op->h.dst];

    f.clear();
    f.w = op->w;
    f.h = op->h_;
    f.ui = 1;
    f.live = true;

    if (op->pic == no_pic || !g.device)
        return;

    Target t = buf_target(op->h.dst);
    Src s;
    float map[4] = { 1, 1, 0, 0 };

    if (t.t && src_of(0, op->pic, t, &s))
    {
        draw_with(t, { 0, 0, op->w, op->h_ }, s, Cover::all, Colour::source, Blend::replace, Light::none, 0, 0, 0, 0, 0xFFFF, map);
        f.touched(g_frame);
    }
}

/* a buffer at another scale: what it shows resampled */
void rescale(Buf b, float ui)
{
    Buffer& f = g_buf[b];

    f.ui = ui;

    if (!f.t.tex || scale_of(ui, f.w, f.h) == f.s)
        return;

    Tex old = f.t;

    f.t = Tex();
    f.touched(g_frame);

    Target t = buf_target(b);

    if (!t.t)
        return;

    Src s = { &old, static_cast<float>(f.w), static_cast<float>(f.h), f.w, f.h, nullptr, false };
    float map[4] = { 1, 1, 0, 0 };

    draw_with(t, { 0, 0, static_cast<i16>(f.w), static_cast<i16>(f.h) }, s, Cover::all, Colour::source, Blend::replace, Light::none,
        0, 0, 0, 0, 0xFFFF, map);
}

void exec_hold(const OpHold* op)
{
    Buffer& f = g_buf[op->h.dst];

    rescale(op->h.dst, op->ui);
    f.remade = op->remade;

    if (f.remade)
        f.unkeep();
}

/*
 * What the buffers hold kept in memory once they stop changing (settle frames
 * not drawn into), a copy or two a frame: the device lost, they are made
 * again from it, as the original's buffers in memory outlived a lost screen.
 * The buffers that change go on (the world, a window in use) the game draws
 * again (repaint).
 */
constexpr u32 settle = 30;

/* a copy of box of tex (all of it: nullptr) the CPU can read; nullptr: none */
com_ptr<ID3D11Texture2D> staged(ID3D11Texture2D* tex, const D3D11_BOX* box)
{
    D3D11_TEXTURE2D_DESC d;
    com_ptr<ID3D11Texture2D> s;

    tex->GetDesc(&d);

    if (box)
    {
        d.Width = box->right - box->left;
        d.Height = box->bottom - box->top;
    }

    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;

    if (SUCCEEDED(g.device->CreateTexture2D(&d, nullptr, s.put())))
        g.ctx->CopySubresourceRegion(s, 0, 0, 0, 0, tex, 0, box);

    return s;
}

/* such a copy's texels handed to read(texels, row pitch) while it is mapped; the Map's result */
template <class F>
HRESULT mapped(ID3D11Texture2D* staging, UINT flags, F read)
{
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr = g.ctx->Map(staging, 0, D3D11_MAP_READ, flags, &m);

    if (SUCCEEDED(hr))
    {
        read(static_cast<const u8*>(m.pData), static_cast<size_t>(m.RowPitch));
        g.ctx->Unmap(staging, 0);
    }

    return hr;
}

void keep_settled()
{
    int asked = 0;

    for (int b = 1; b < max_buffers; b++)
    {
        Buffer& f = g_buf[b];

        if (f.copy)
        {
            HRESULT hr = mapped(f.copy, D3D11_MAP_FLAG_DO_NOT_WAIT, [&](const u8* px, size_t pitch) {
                int w = f.t.w, h = f.t.h;

                /* not drawn into since it was asked for */
                if (f.drawn > f.copied || ((w != f.kept_w || h != f.kept_h) && !f.kept.alloc(static_cast<size_t>(w) * h * 4)))
                    return;

                for (int y = 0; y < h; y++)
                    std::memcpy(f.kept.get() + static_cast<size_t>(y) * w * 4, px + y * pitch, static_cast<size_t>(w) * 4);

                f.kept_w = w;
                f.kept_h = h;
                f.kept_now = true;
            });

            if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
                f.copy.reset();

            continue;
        }

        if (!f.live || f.remade || !f.t.tex || !f.drawn || f.kept_now || g_frame + 1 - f.drawn < settle || asked == 2)
            continue;

        if ((f.copy = staged(f.t.tex, nullptr)))
        {
            f.copied = g_frame + 1;
            asked++;
        }
    }
}
/* the device made again: the buffers that had stopped changing as they were */
void restore_kept()
{
    int n = 0;
    size_t bytes = 0;

    for (int b = 1; b < max_buffers; b++)
    {
        Buffer& f = g_buf[b];

        if (f.live && f.kept_now && tex_make(&f.t, f.kept_w, f.kept_h, bgra, true))
        {
            g.ctx->UpdateSubresource(f.t.tex, 0, nullptr, f.kept.get(), static_cast<UINT>(f.kept_w) * 4, 0);
            n++;
#ifdef POQHD_DEV
            poqhd_log("gpu: buffer %d (%dx%d) as it was kept\n", b, f.w, f.h);
#endif
        }

        bytes += static_cast<size_t>(f.kept_w) * f.kept_h * 4;
    }

    poqhd_log("gpu: %d buffers made again as they were kept (%u MB kept)\n", n, static_cast<unsigned>(bytes >> 20));
}

/* ---- text ---- */

/*
 * The glyphs of the text drawn (DirectWrite) at the target's resolution, in
 * one coverage texture: by font, glyph, size (eighths of a pixel) and where
 * in a pixel its pen is (quarters). When it is full, it starts over.
 */
constexpr int glyph_tex = 2048;
constexpr int glyph_slots = 8192;
constexpr int glyph_phases = 4;

struct GlyphLoc
{
    u32 key;                    /* gid | face << 16 | phase << 22 | 1 << 31, 0: free */
    int em8;
    i16 x, y, w, h;             /* in the texture; w 0: no ink */
    i16 left, top;              /* its top left pixel from the pen's pixel on the baseline */
};

struct Glyphs
{
    GlyphLoc e[glyph_slots];
    int n, x, y, row_h;
};

Glyphs& g_glyphs = poqhd_static<Glyphs>();

void glyphs_reset()
{
    std::memset(&g_glyphs, 0, sizeof(g_glyphs));
}

/* nullptr: the texture is full */
const GlyphLoc* glyph_get(int face, int gid, int em8, int phase)
{
    u32 key = static_cast<u32>(gid) | static_cast<u32>(face) << 16 | static_cast<u32>(phase) << 22 | 0x80000000u;
    u32 h = ((key ^ static_cast<u32>(em8) * 40503u) * 2654435761u) >> 19;

    for (int i = 0; i < glyph_slots; i++)
    {
        GlyphLoc* e = &g_glyphs.e[(h + i) & (glyph_slots - 1)];

        if (e->key == key && e->em8 == em8)
            return e;

        if (e->key)
            continue;

        if (g_glyphs.n >= glyph_slots / 2)
            return nullptr;

        static BYTE cov[256 * 256];
        int w = 0, gh = 0, left = 0, top = 0;

        if (!poqhd_dw_raster(face, gid, em8 / 8.0f, phase / static_cast<float>(glyph_phases), cov, sizeof(cov), &w, &gh, &left, &top))
            w = gh = 0;

        if (w > 0)
        {
            if (g_glyphs.x + w + 2 > glyph_tex)
            {
                g_glyphs.x = 0;
                g_glyphs.y += g_glyphs.row_h;
                g_glyphs.row_h = 0;
            }

            if (g_glyphs.y + gh + 2 > glyph_tex)
                return nullptr;

            D3D11_BOX box = { static_cast<UINT>(g_glyphs.x + 1), static_cast<UINT>(g_glyphs.y + 1), 0,
                static_cast<UINT>(g_glyphs.x + 1 + w), static_cast<UINT>(g_glyphs.y + 1 + gh), 1 };

            g.ctx->UpdateSubresource(g.glyphs.tex, 0, &box, cov, w, 0);
            e->x = static_cast<i16>(g_glyphs.x + 1);
            e->y = static_cast<i16>(g_glyphs.y + 1);
            g_glyphs.x += w + 2;
            g_glyphs.row_h = std::max(g_glyphs.row_h, gh + 2);
        }

        e->key = key;
        e->em8 = em8;
        e->w = static_cast<i16>(w);
        e->h = static_cast<i16>(gh);
        e->left = static_cast<i16>(left);
        e->top = static_cast<i16>(top);
        g_glyphs.n++;
        return e;
    }

    return nullptr;
}

/* lines of text laid out (by their characters and size), kept while they are drawn */
constexpr int layout_slots = 1024;

struct Layout
{
    u32 hash;
    int em8, n, glyphs;
    heap_array<wchar_t> text;
    heap_array<POQHD_DW_GLYPH> g;
    heap_array<float> cx;       /* where each character starts, n + 1 */

    void clear()
    {
        text.reset();
        g.reset();
        cx.reset();
        hash = 0;
        em8 = n = glyphs = 0;
    }
};

Layout* g_layouts;

const Layout* layout(const wchar_t* text, int n, int em8)
{
    if (!g_layouts && !(g_layouts = static_cast<Layout*>(std::calloc(layout_slots, sizeof(Layout)))))
        return nullptr;

    u32 hash = 2166136261u ^ static_cast<u32>(em8) * 40503u;

    for (int k = 0; k < n; k++)
        hash = (hash ^ text[k]) * 16777619u;

    Layout* c = &g_layouts[hash & (layout_slots - 1)];

    if (c->g && c->hash == hash && c->em8 == em8 && c->n == n && !std::memcmp(c->text, text, n * sizeof(wchar_t)))
        return c;

    c->clear();

    int max = 2 * n + 8;

    if (c->text.alloc(n) && c->g.alloc(max) && c->cx.alloc(n + 1) &&
        (c->glyphs = poqhd_dw_layout(text, n, em8 / 8.0f, c->g, max, c->cx)) >= 0)
    {
        std::memcpy(c->text, text, n * sizeof(wchar_t));
        c->hash = hash;
        c->em8 = em8;
        c->n = n;
        return c;
    }

    c->clear();
    return nullptr;
}

/* the line with the game's own glyphs (hdtext off): its shadow, then itself */
void text_bitmaps(const OpText* op, const Glyph* gl, const Target& t)
{
    for (int pass = op->has_shadow ? 0 : 1; pass < 2; pass++)
    {
        for (int i = 0; i < op->n; i++)
        {
            Pic pic = pass ? gl[i].pic : gl[i].shadow_pic;
            Src s;

            if (pic == no_pic || !src_of(0, pic, t, &s))
                continue;

            float x = static_cast<float>(op->x + gl[i].x + (pass ? 0 : 1)), y = static_cast<float>(op->y + (pass ? 0 : 1));
            float map[4] = { 1, 1, -x, -y };
            Rect16 r = { static_cast<i16>(std::max<int>(op->clip.x0, static_cast<int>(x))),
                static_cast<i16>(std::max<int>(op->clip.y0, static_cast<int>(y))),
                static_cast<i16>(std::min<int>(op->clip.x1, static_cast<int>(x) + s.gw)),
                static_cast<i16>(std::min<int>(op->clip.y1, static_cast<int>(y) + s.gh)) };

            if (!r.empty())
                draw_with(t, r, s, Cover::key, Colour::source, op->alpha < 16 ? Blend::level : Blend::replace, Light::none, op->alpha,
                    0, 0, 0, 0xFFFF, map);
        }
    }
}

/*
 * A line of text in the font, at the target's resolution: each run of
 * characters one after another as wide as the game made it, the baseline in
 * the middle of the game font's cell, within its clip; its shadow first.
 */
void exec_text(const OpText* op, const Target& t)
{
    auto* gl = reinterpret_cast<const Glyph*>(op + 1);
    D3D11_RECT px;

    if (!t.t || !op->n || !to_pixels(t, op->clip, &px))
        return;

    static bool tried, ok;
    static float ascent, descent;

    if (!tried)
    {
        tried = true;
        ok = poqhd_dw_init(g_poqhd.text_font, g_poqhd.text_weight) && poqhd_dw_line(&ascent, &descent);
    }

    float em_game = text::em_of(op->cell);

    bool fresh = !g.glyphs.tex;

    if (!g_poqhd.hdtext || !ok || em_game <= 0 || op->n > 512 || !tex_make(&g.glyphs, glyph_tex, glyph_tex, DXGI_FORMAT_R8_UNORM, false))
    {
        text_bitmaps(op, gl, t);
        return;
    }

    if (fresh)
        glyphs_reset();

    int em8 = static_cast<int>(em_game * t.ay * 8 + 0.5f);
    static wchar_t text[512];

    for (int k = 0; k < op->n; k++)
        text[k] = gl[k].ch;

    const Layout* lay = layout(text, op->n, em8);

    if (!lay)
        return;

    float em = em8 / 8.0f;
    float base = std::floor(op->y * t.ay + t.by + (op->cell * t.ay - (ascent + descent) * em) / 2 + ascent * em + 0.5f);
    int sdx = std::max(static_cast<int>(t.ax + 0.5f), 1), sdy = std::max(static_cast<int>(t.ay + 0.5f), 1);
    static float data[512 * 3 * 12];
    int n = 0;
    float fg[4], shadow[4];
    Constants c;

    constants_base(&c, t, op->clip);
    c.lv[0] = op->alpha / 16.0f;
    colour565(shadow, op->shadow);

    for (int pass = op->has_shadow ? 0 : 1; pass < 2; pass++)
    {
        for (int a = 0, b; a < op->n; a = b)
        {
            /* a run: characters one after another */
            for (b = a + 1; b < op->n && gl[b].x == gl[b - 1].x + gl[b - 1].adv; b++)
                ;

            float wide = (gl[b - 1].x + gl[b - 1].adv - gl[a].x) * t.ax, laid = lay->cx[b] - lay->cx[a];
            float s = wide > 0 && laid > 0 ? wide / laid : 1;
            float ox = (op->x + gl[a].x) * t.ax + t.bx + (pass ? 0 : sdx);

            for (int j = 0; j < lay->glyphs && n < 512 * 3; j++)
            {
                const POQHD_DW_GLYPH* dg = &lay->g[j];

                if (dg->ch < a || dg->ch >= b || !(gl[dg->ch].painted & (pass ? 1 : 2)))
                    continue;

                /* its pen on a whole pixel and a quarter of one */
                float pen = ox + (dg->x - lay->cx[a]) * s;
                float pxl = std::floor(pen);
                int phase = static_cast<int>((pen - pxl) * glyph_phases + 0.5f);

                if (phase == glyph_phases)
                    pxl += 1, phase = 0;

                const GlyphLoc* e = glyph_get(dg->face, dg->gid, em8, phase);

                if (!e)
                {
                    /* the texture is full: what is gathered drawn, it starts over */
                    g.ctx->PSSetShaderResources(4, 1, g.glyphs.srv.addr());
                    target_set(t);
                    rect_list(c, px, g.ps_glyph, data, n, true);
                    n = 0;
                    glyphs_reset();

                    if (!(e = glyph_get(dg->face, dg->gid, em8, phase)))
                        continue;
                }

                if (!e->w)
                    continue;

                float X = pxl + e->left, Y = base - std::floor(dg->y + 0.5f) + e->top + (pass ? 0 : sdy);
                float* d = data + n * 12;

                d[0] = (X - t.bx) / t.ax;
                d[1] = (Y - t.by) / t.ay;
                d[2] = (X + e->w - t.bx) / t.ax;
                d[3] = (Y + e->h - t.by) / t.ay;
                d[4] = e->x;
                d[5] = e->y;
                d[6] = static_cast<float>(e->x + e->w);
                d[7] = static_cast<float>(e->y + e->h);

                if (pass)
                    colour565(fg, gl[dg->ch].fg);

                std::memcpy(d + 8, pass ? fg : shadow, sizeof(fg));
                n++;
            }
        }
    }

    g.ctx->PSSetShaderResources(4, 1, g.glyphs.srv.addr());
    target_set(t);
    rect_list(c, px, g.ps_glyph, data, n, true);
}

/* ---- executing ---- */

void exec_on(const Head* h, const Target& t)
{
    switch (h->kind)
    {
    case Kind::draw:
        exec_draw(reinterpret_cast<const OpDraw*>(h), t);
        break;

    case Kind::stretch:
        exec_stretch(reinterpret_cast<const OpStretch*>(h), t);
        break;

    case Kind::fill:
        exec_fill(reinterpret_cast<const OpFill*>(h), t);
        break;

    case Kind::pixels:
        exec_pixels(reinterpret_cast<const OpPixels*>(h), t);
        break;

    case Kind::dim:
        exec_dim(reinterpret_cast<const OpDim*>(h), t);
        break;

    case Kind::text:
        exec_text(reinterpret_cast<const OpText*>(h), t);
        break;

    default:
        break;
    }
}

void route_keep(const Head* h)
{
    if (g_routed_n + h->size > g_routed_cap)
    {
        size_t cap = std::max<size_t>(g_routed_cap * 2, 1 << 20);
        auto* p = static_cast<std::byte*>(std::realloc(g_routed, cap));

        if (!p)
            return;

        g_routed = p;
        g_routed_cap = cap;
    }

    std::memcpy(g_routed + g_routed_n, h, h->size);
    g_routed_n += h->size;
}

/* r of a buffer read back (opaque RGBA) and handed to the thumbnails */
void exec_shot(const OpShot* op)
{
    auto* png = static_cast<const char*>(blob_get(op->path));
    Tex* t = buf_tex(op->h.dst);
    int s = g_buf[op->h.dst].s;
    int x0 = std::max(0, op->r.x0 * s), y0 = std::max(0, op->r.y0 * s);
    int x1 = t ? std::min(t->w, op->r.x1 * s) : 0, y1 = t ? std::min(t->h, op->r.y1 * s) : 0;
    int w = x1 - x0, h = y1 - y0;
    D3D11_BOX box = { static_cast<UINT>(x0), static_cast<UINT>(y0), 0, static_cast<UINT>(x1), static_cast<UINT>(y1), 1 };
    com_ptr<ID3D11Texture2D> staging = png && w > 0 && h > 0 ? staged(t->tex, &box) : nullptr;
    heap_array<u8> rgba;

    if (staging && rgba.alloc(static_cast<size_t>(w) * h * 4) && SUCCEEDED(mapped(staging, 0, [&](const u8* px, size_t pitch) {
            for (int y = 0; y < h; y++)
            {
                const u8* from = px + y * pitch;
                u8* to = rgba + static_cast<size_t>(y) * w * 4;

                for (int x = 0; x < w; x++, from += 4, to += 4)
                {
                    to[0] = from[2];
                    to[1] = from[1];
                    to[2] = from[0];
                    to[3] = 255;
                }
            }
        })))
        poqhd_thumb_taken(rgba.release(), w, h, op->hash, op->scale, png);

    blob_free(op->path);
}

/* a GPU buffer read back, reduced to its game buffer's size: straight RGBA, w x h (malloc; nullptr: not read) */
u8* read_back(Buf b)
{
    Buffer& f = g_buf[b];
    Tex* t = buf_tex(b);
    com_ptr<ID3D11Texture2D> staging = t ? staged(t->tex, nullptr) : nullptr;
    heap_array<u8> rgba;
    int s = f.s;

    if (!staging || !rgba.alloc(size_t(f.w) * f.h * 4) || FAILED(mapped(staging, 0, [&](const u8* px, size_t pitch) {
            for (int y = 0; y < f.h; y++)
                for (int x = 0; x < f.w; x++)
                {
                    u32 sum[4] = {};

                    for (int j = 0; j < s; j++)
                    {
                        const u8* p = px + size_t(y * s + j) * pitch + size_t(x) * s * 4;

                        for (int i = 0; i < s; i++, p += 4)
                            for (int c = 0; c < 4; c++)
                                sum[c] += p[c];
                    }

                    u8* o = rgba + (size_t(y) * f.w + x) * 4;
                    u32 a = sum[3];

                    /* premultiplied BGRA to straight RGBA */
                    o[0] = static_cast<u8>(a ? std::min<u32>(255, sum[2] * 255 / a) : 0);
                    o[1] = static_cast<u8>(a ? std::min<u32>(255, sum[1] * 255 / a) : 0);
                    o[2] = static_cast<u8>(a ? std::min<u32>(255, sum[0] * 255 / a) : 0);
                    o[3] = static_cast<u8>(a / (s * s));
                }
        })))
        return nullptr;

    return rgba.release();
}
/* for the game: 565, the key where it is see-through (a colour that rounds to the key is one green step off) */
void exec_pull(const OpPull* op)
{
    /* the op's own blob, for the render thread to fill */
    auto* out = static_cast<u16*>(const_cast<void*>(blob_get(op->pixels)));
    Buffer& f = g_buf[op->h.dst];
    u8* rgba = out && op->w == f.w && op->h_ == f.h ? read_back(op->h.dst) : nullptr;

    for (int i = 0; out && i < op->w * op->h_; i++)
    {
        const u8* q = rgba ? rgba + size_t(i) * 4 : nullptr;
        auto c = static_cast<u16>(q ? (q[0] * 31 + 127) / 255 << 11 | (q[1] * 63 + 127) / 255 << 5 | (q[2] * 31 + 127) / 255 : 0);

        out[i] = q && q[3] < 128 ? op->key : c == op->key ? static_cast<u16>(c ^ 0x20) : c;
    }

    std::free(rgba);
}

#ifdef POQHD_DEV
/* the buffer read back, compared with the game's */
void exec_check(const OpCheck* op)
{
    auto* game = static_cast<const u16*>(blob_get(op->pixels));
    Buffer& f = g_buf[op->h.dst];
    u8* rgba = game && op->w == f.w && op->h_ == f.h ? read_back(op->h.dst) : nullptr;

    if (rgba)
        check::compare(op->h.dst, rgba, game, f.w, f.h, f.s, op->keep != 0);

    std::free(rgba);
    blob_free(op->pixels);
}
#endif

#ifdef POQHD_DEV
/*
 * development: the file <game>\trace, "buffer x0 y0 x1 y1 [frames]", has the
 * operations into that part of that buffer logged for that many frames (1)
 */
struct Trace
{
    int buf, frames;
    Rect16 r;
};

Trace g_trace;

void trace_start()
{
    char path[MAX_PATH];
    int b = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0, n = 1;

    std::snprintf(path, sizeof(path), "%strace", g_config.game_path);

    FILE* f = std::fopen(path, "r");

    if (!f)
        return;

    int got = std::fscanf(f, "%d %d %d %d %d %d", &b, &x0, &y0, &x1, &y1, &n);

    std::fclose(f);
    DeleteFileA(path);

    if (got < 5)
        return;

    g_trace = { b, std::max(1, n), { static_cast<i16>(x0), static_cast<i16>(y0), static_cast<i16>(x1), static_cast<i16>(y1) } };
    poqhd_log("trace: buffer %d (%d,%d)-(%d,%d), %d frames\n", b, x0, y0, x1, y1, g_trace.frames);
}

void trace_pic(char* out, size_t n, Buf src, Pic pic)
{
    pictures::Picture* p = src || pic == no_pic ? nullptr : pictures::get(pic);

    if (src)
        std::snprintf(out, n, "buffer %d", src);
    else if (p)
        std::snprintf(out, n, "pic %d %08X %dx%d pak %d%s", pic, static_cast<unsigned>(p->hash), p->w, p->h, p->pak,
            g_pic[pic].hd.tex ? " hd" : "");
    else
        std::snprintf(out, n, "pic %d", pic);
}

void trace(const Head* h)
{
    if (!g_trace.frames || h->dst != g_trace.buf)
        return;

    Rect16 e = extent(h);

    if (e.x1 <= g_trace.r.x0 || e.x0 >= g_trace.r.x1 || e.y1 <= g_trace.r.y0 || e.y0 >= g_trace.r.y1)
        return;

    char s[96];

    switch (h->kind)
    {
    case Kind::draw:
    {
        auto* op = reinterpret_cast<const OpDraw*>(h);

        trace_pic(s, sizeof(s), op->src, op->pic);
        poqhd_log("trace: r%d draw %s at %d,%d clip %d,%d-%d,%d cover %d colour %d blend %d light %d flip %d level %d c %04X %04X lv %d "
            "table %d\n", h->route, s, op->dx, op->dy, op->clip.x0, op->clip.y0, op->clip.x1, op->clip.y1, int(op->cover),
            int(op->colour), int(op->blend), int(op->light), op->flip, op->level, op->c0, op->c1, op->lv, op->table);
        break;
    }

    case Kind::stretch:
    {
        auto* op = reinterpret_cast<const OpStretch*>(h);

        trace_pic(s, sizeof(s), op->src, op->pic);
        poqhd_log("trace: r%d stretch %s %d,%d-%d,%d to %d,%d-%d,%d cover %d colour %d blend %d light %d\n", h->route, s,
            op->from.x0, op->from.y0, op->from.x1, op->from.y1, op->to.x0, op->to.y0, op->to.x1, op->to.y1, int(op->cover),
            int(op->colour), int(op->blend), int(op->light));
        break;
    }

    case Kind::fill:
    {
        auto* op = reinterpret_cast<const OpFill*>(h);

        poqhd_log("trace: r%d fill %04X %d,%d-%d,%d\n", h->route, op->colour, op->r.x0, op->r.y0, op->r.x1, op->r.y1);
        break;
    }

    case Kind::dim:
    {
        auto* op = reinterpret_cast<const OpDim*>(h);

        poqhd_log("trace: r%d dim %d level %d table %d %d,%d-%d,%d map at %d,%d %dx%d\n", h->route, int(op->dim), op->level,
            op->table, op->r.x0, op->r.y0, op->r.x1, op->r.y1, op->mx, op->my, op->mw, op->mh);
        break;
    }

    case Kind::text:
    {
        auto* op = reinterpret_cast<const OpText*>(h);
        auto* gl = reinterpret_cast<const Glyph*>(op + 1);

        poqhd_log("trace: r%d text at %d,%d cell %d alpha %d, %d characters:", h->route, op->x, op->y, op->cell, op->alpha, op->n);

        for (int i = 0; i < op->n; i++)
            poqhd_log(" %04X@%d+%d%s", gl[i].ch, gl[i].x, gl[i].adv, gl[i].painted & 1 ? "" : "(-)");

        poqhd_log("\n");
        break;
    }

    default:
        poqhd_log("trace: r%d kind %d %d,%d-%d,%d\n", h->route, int(h->kind), e.x0, e.y0, e.x1, e.y1);
        break;
    }
}
#endif

void present(const OpPresent* op);
bool device_remake();
void idle(const Head* h);

#ifdef POQHD_DEV
/*
 * Development: the GPU's time, asked for by the file <game>\time. Over the
 * next 10 s every frame's by stage (timestamp queries, read a few frames
 * later): the operations into the buffers, the scene shown, the weather,
 * the layers, the rest (the FPS counter, the copy to the swap chain); and
 * the first frame's operation by operation, the dearest logged.
 */
enum Mark
{
    mark_begin,     /* the frame's first operation */
    mark_show,      /* the frame being shown */
    mark_scene,
    mark_weather,
    mark_layers,
    mark_end,       /* before Present */
    marks
};

struct Timing
{
    static constexpr int sets = 4, most = 1024;

    DWORD until;                /* measuring till then; 0: not */
    ID3D11Device* device;       /* the queries' */
    com_ptr<ID3D11Query> disjoint[sets], stamp[sets][marks];
    bool pending[sets];         /* made, not read yet */
    int at;
    bool open;                  /* a frame's set being made */
    int next;                   /* its next mark: those passed over are made with it */
    double ms[marks], worst;
    int frames, ops;
    u32 first;

    /* the one frame timed operation by operation */
    bool want, each;
    int n;
    com_ptr<ID3D11Query> each_disjoint, each_stamp[most + 2];
    char what[most + 1][160];
};

Timing& g_time = poqhd_static<Timing>();

/* the device let go: what was measured on it, its queries, dropped */
void time_reset()
{
    g_time.~Timing();
    ::new (&g_time) Timing();
}

const char* kind_name(Kind k)
{
    static const char* const names[] = { "create", "release", "hold", "draw", "stretch", "fill", "pixels", "dim", "text", "table",
        "grid", "present", "shot", "pull", "check" };

    return static_cast<size_t>(k) < std::size(names) ? names[static_cast<int>(k)] : "?";
}

/* the file <game>\time: measuring starts (once the measuring before is over) */
void time_start()
{
    char path[MAX_PATH];
    Timing& c = g_time;

    std::snprintf(path, sizeof(path), "%stime", g_config.game_path);

    if (c.until || !DeleteFileA(path))
        return;

    if (c.device != g.device.get())
    {
        D3D11_QUERY_DESC dj = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, ts = { D3D11_QUERY_TIMESTAMP, 0 };
        bool ok = SUCCEEDED(g.device->CreateQuery(&dj, c.each_disjoint.put()));

        for (auto& q : c.each_stamp)
            ok = ok && SUCCEEDED(g.device->CreateQuery(&ts, q.put()));

        for (int i = 0; i < Timing::sets; i++)
        {
            ok = ok && SUCCEEDED(g.device->CreateQuery(&dj, c.disjoint[i].put()));

            for (auto& q : c.stamp[i])
                ok = ok && SUCCEEDED(g.device->CreateQuery(&ts, q.put()));
        }

        if (!ok)
        {
            c.device = nullptr;
            return;
        }

        c.device = g.device.get();
    }

    for (bool& p : c.pending)
        p = false;

    for (double& v : c.ms)
        v = 0;

    c.open = false;
    c.worst = 0;
    c.frames = c.ops = 0;
    c.first = g_frame;
    c.want = true;
    c.until = GetTickCount() + 10000;
    poqhd_log("time: 10 s measured\n");
}

/* after h is executed: its time, in the frame timed operation by operation */
void time_op(const Head* h)
{
    Timing& c = g_time;

    if (!c.each || c.n >= Timing::most)
        return;

    char* w = c.what[c.n];
    const Buffer& f = g_buf[h->dst];
    int n = std::snprintf(w, sizeof(c.what[0]), "%s into %d (%dx%d at %d)", kind_name(h->kind), h->dst, f.w, f.h, f.s);

    if (h->kind == Kind::draw && n > 0)
    {
        auto* op = reinterpret_cast<const OpDraw*>(h);
        const Buffer& s = g_buf[op->src];

        char from[32];

        if (op->src)
            std::snprintf(from, sizeof(from), "buffer %d (at %d)", op->src, s.s);
        else
            std::snprintf(from, sizeof(from), "picture %d", op->pic);

        std::snprintf(w + n, sizeof(c.what[0]) - n, " %dx%d from %s cover %d colour %d blend %d light %d", op->clip.x1 - op->clip.x0,
            op->clip.y1 - op->clip.y0, from, static_cast<int>(op->cover), static_cast<int>(op->colour), static_cast<int>(op->blend),
            static_cast<int>(op->light));
    }

    g.ctx->End(c.each_stamp[++c.n]);
}

/* the frame timed operation by operation, before its Present: waited for, the dearest logged */
void time_each_end()
{
    Timing& c = g_time;

    c.each = false;
    std::snprintf(c.what[c.n], sizeof(c.what[0]), "the frame shown (scene, weather, layers, the rest)");
    g.ctx->End(c.each_stamp[c.n + 1]);
    g.ctx->End(c.each_disjoint);

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    static UINT64 t[Timing::most + 2];

    while (g.ctx->GetData(c.each_disjoint, &dj, sizeof(dj), 0) == S_FALSE)
        SwitchToThread();

    for (int i = 0; i <= c.n + 1; i++)
        while (g.ctx->GetData(c.each_stamp[i], &t[i], sizeof(t[i]), 0) == S_FALSE)
            SwitchToThread();

    if (dj.Disjoint || !dj.Frequency)
        return;

    struct Cost
    {
        double ms;
        int i;
    };

    static Cost cost[Timing::most + 1];
    int n = c.n + 1;
    double f = 1000.0 / static_cast<double>(dj.Frequency), all = 0;

    for (int i = 0; i < n; i++)
    {
        cost[i] = { static_cast<double>(t[i + 1] - t[i]) * f, i };
        all += cost[i].ms;
    }

    std::sort(cost, cost + n, [](const Cost& a, const Cost& b) { return a.ms > b.ms; });
    poqhd_log("time: a frame of %d operations, %.2f ms; the dearest:\n", c.n, all);

    for (int i = 0; i < std::min(n, 12); i++)
        poqhd_log("time:   %.3f ms  %s\n", cost[i].ms, c.what[cost[i].i]);
}

/* the sets made frames ago that are there now read */
void time_read()
{
    Timing& c = g_time;

    for (int i = 0; i < Timing::sets; i++)
    {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 t[marks];
        bool ready = c.pending[i] && g.ctx->GetData(c.disjoint[i], &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;

        for (int k = 0; k < marks && ready; k++)
            ready = g.ctx->GetData(c.stamp[i][k], &t[k], sizeof(t[k]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;

        if (!ready)
            continue;

        c.pending[i] = false;

        if (dj.Disjoint || !dj.Frequency)
            continue;

        double f = 1000.0 / static_cast<double>(dj.Frequency);

        for (int k = 1; k < marks; k++)
            c.ms[k] += static_cast<double>(t[k] - t[k - 1]) * f;

        c.worst = std::max(c.worst, static_cast<double>(t[mark_end] - t[mark_begin]) * f);
        c.frames++;
    }
}

void time_mark(Mark m)
{
    Timing& c = g_time;

    if (!c.until)
        return;

    if (m == mark_begin)
    {
        c.ops++;

        if (c.want && !c.each)
        {
            c.want = false;
            c.each = true;
            c.n = 0;
            g.ctx->Begin(c.each_disjoint);
            g.ctx->End(c.each_stamp[0]);
        }

        /* a set still not read: this frame not timed */
        if (c.open || c.pending[c.at])
            return;

        g.ctx->Begin(c.disjoint[c.at]);
        c.open = true;
        c.next = mark_begin;
    }

    for (; c.open && c.next <= m; c.next++)
        g.ctx->End(c.stamp[c.at][c.next]);

    if (m != mark_end)
        return;

    if (c.each)
        time_each_end();

    if (c.open)
    {
        g.ctx->End(c.disjoint[c.at]);
        c.pending[c.at] = true;
        c.at = (c.at + 1) % Timing::sets;
        c.open = false;
    }

    time_read();

    if (static_cast<int>(GetTickCount() - c.until) < 0)
        return;

    c.until = 0;

    if (!c.frames)
        return;

    double all = 0;

    for (double v : c.ms)
        all += v;

    poqhd_log("time: %.1f ms a frame (worst %.1f): operations %.1f, scene %.1f, weather %.1f, layers %.1f, the rest %.1f; "
              "%d operations a frame, %d frames timed\n",
        all / c.frames, c.worst, c.ms[mark_show] / c.frames, c.ms[mark_scene] / c.frames, c.ms[mark_weather] / c.frames,
        c.ms[mark_layers] / c.frames, c.ms[mark_end] / c.frames, c.ops / std::max(1, static_cast<int>(g_frame - c.first)),
        c.frames);
}
#define TIME(m) time_mark(m)
#else
#define TIME(m) ((void)0)
#endif

void exec(const Head* h)
{
#ifdef POQHD_DEV
    trace(h);
    TIME(mark_begin);
#endif

    if (h->route)
    {
        route_keep(h);
        return;
    }

    /* no device (lost, not made again yet): tried again at each frame */
    if (!g.device && !(h->kind == Kind::present && device_remake()))
    {
        idle(h);
        return;
    }

    switch (h->kind)
    {
    case Kind::create:
    case Kind::release:
    case Kind::hold:
    case Kind::table:
    case Kind::grid:
        idle(h);
        break;

    case Kind::present:
        present(reinterpret_cast<const OpPresent*>(h));
        break;

    case Kind::shot:
        exec_shot(reinterpret_cast<const OpShot*>(h));
        break;

    case Kind::pull:
        exec_pull(reinterpret_cast<const OpPull*>(h));
        break;

    case Kind::check:
#ifdef POQHD_DEV
        exec_check(reinterpret_cast<const OpCheck*>(h));
#else
        blob_free(reinterpret_cast<const OpCheck*>(h)->pixels);
#endif
        break;

    default:
        exec_on(h, buf_target(h->dst));
        g_buf[h->dst].touched(g_frame);
        break;
    }

#ifdef POQHD_DEV
    if (h->kind != Kind::present && g_time.until)
        time_op(h);
#endif
}

/* ---- the frame ---- */

/* the world's scale: the buffers at least as sharp as the screen shows them */
void k_update(int game_w, int game_h, const VIEWPORT& vp)
{
    if (game_w <= 0 || game_h <= 0)
        return;

    float need = std::max(static_cast<float>(vp.width) / game_w, static_cast<float>(vp.height) / game_h);
    int k = std::clamp(static_cast<int>(std::ceil(need - 0.05f)), 1, 4);

    if (k == g_k)
        return;

    poqhd_log("gpu: the world at %dx (was %dx)\n", k, g_k);
    g_k = k;
    pictures::set_scale(k);

    /* the packs' redrawn versions read at another scale than they are kept at now: read again */
    for (int i = 0; i < max_pictures; i++)
        if (pictures::Picture* p = g_pic[i].hd.tex ? pictures::get(static_cast<Pic>(i)) : nullptr;
            p && p->pak && g_pic[i].hd.w != p->w * pictures::pak_scale(*p))
            pic_free_hd(g_pic[i]);

    for (int b = 1; b < max_buffers; b++)
        if (g_buf[b].live && g_buf[b].t.tex)
            rescale(static_cast<Buf>(b), g_buf[b].ui);

    /* shown resampled until the game draws them again */
    repaint();
}

/* the frame's rain and snow, in the shown buffer's game pixels */
void draw_weather(const Target& t, const POQHD_PARTICLE* parts, int n)
{
    if (!parts || n <= 0 || !g.vs_particle)
        return;

    n = std::min(n, POQHD_MAX_PARTICLES);

    if (!g.particles)
    {
        D3D11_BUFFER_DESC bd = {};

        bd.ByteWidth = POQHD_MAX_PARTICLES * sizeof(POQHD_PARTICLE);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};

        sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = POQHD_MAX_PARTICLES * 3;

        if (FAILED(g.device->CreateBuffer(&bd, nullptr, g.particles.put())) ||
            FAILED(g.device->CreateShaderResourceView(g.particles, &sd, g.particles_srv.put())))
        {
            g.particles.reset();
            g.vs_particle.reset();
            return;
        }
    }

    D3D11_MAPPED_SUBRESOURCE m;

    if (FAILED(g.ctx->Map(g.particles, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;

    std::memcpy(m.pData, parts, n * sizeof(POQHD_PARTICLE));
    g.ctx->Unmap(g.particles, 0);

    Constants c;
    D3D11_RECT all = { 0, 0, t.t->w, t.t->h };

    constants_base(&c, t, {});
    cb_write(c);
    target_set(t);
    g.ctx->RSSetScissorRects(1, &all);
    g.ctx->OMSetBlendState(g.over, nullptr, 0xFFFFFFFF);
    g.ctx->VSSetShader(g.vs_particle, nullptr, 0);
    g.ctx->VSSetShaderResources(6, 1, g.particles_srv.addr());
    g.ctx->PSSetShader(g.ps_particle, nullptr, 0);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->Draw(n * 6, 0);
}

/* texels u0, v0, u1, v1 of a w x h texture drawn into the frame's x0, y0, x1, y1 */
void blit(ID3D11ShaderResourceView* srv, int w, int h, const float* uv, float x0, float y0, float x1, float y1, ID3D11PixelShader* ps,
    u32 mode, bool blend, const float* lv = nullptr)
{
    Target t = { &g.frame, 1, 1, 0, 0 };
    Rect16 r = { static_cast<i16>(std::floor(x0)), static_cast<i16>(std::floor(y0)), static_cast<i16>(std::ceil(x1)),
        static_cast<i16>(std::ceil(y1)) };
    D3D11_RECT px;
    Constants c;

    if (!to_pixels(t, r, &px))
        return;

    constants_base(&c, t, r);
    c.rect[0] = x0;
    c.rect[1] = y0;
    c.rect[2] = x1;
    c.rect[3] = y1;
    c.map[0] = (uv[2] - uv[0]) / (x1 - x0);
    c.map[1] = (uv[3] - uv[1]) / (y1 - y0);
    c.map[2] = uv[0] - x0 * c.map[0];
    c.map[3] = uv[1] - y0 * c.map[1];
    c.src[0] = static_cast<float>(w);
    c.src[1] = static_cast<float>(h);
    c.src[2] = 1.0f / w;
    c.src[3] = 1.0f / h;
    c.mode[0] = mode;

    if (lv)
        std::memcpy(c.lv, lv, sizeof(c.lv));

    target_set(t);
    quad(c, px, ps, srv, blend);
}

/* a playing video replaces the game's frame; false: none plays */
bool draw_video(bool* new_frame)
{
    DWORD* pixels;
    int w, h;
    DWORD serial;

    if (!poqhd_mf_frame(&pixels, &w, &h, &serial) || !tex_make(&g.video, w, h, DXGI_FORMAT_B8G8R8X8_UNORM, false))
        return false;

    if (serial != g.video_serial)
    {
        poqhd_mf_frame_lock();

        if (poqhd_mf_frame(&pixels, &w, &h, &serial) && w == g.video.w && h == g.video.h)
        {
            g.ctx->UpdateSubresource(g.video.tex, 0, nullptr, pixels, static_cast<UINT>(w) * 4, 0);
            g.video_serial = serial;
            *new_frame = true;
        }

        poqhd_mf_frame_unlock();
    }

    float k = std::min(static_cast<float>(g.frame.w) / w, static_cast<float>(g.frame.h) / h);
    float x0 = (g.frame.w - w * k) / 2, y0 = (g.frame.h - h * k) / 2;

    const float uv[4] = { 0, 0, static_cast<float>(w), static_cast<float>(h) };

    blit(g.video.srv, w, h, uv, x0, y0, x0 + w * k, y0 + h * k, g.ps_video, static_cast<u32>(g_config.filter), false);
    return true;
}

struct Shot
{
    u32* pixels;
    int w, h;
};

DWORD WINAPI shot_save(LPVOID param)
{
    auto* s = static_cast<Shot*>(param);
    char name[MAX_PATH], when[64];
    time_t now = time(nullptr);

    CreateDirectoryA(g_config.screenshot_dir, nullptr);
    std::strftime(when, sizeof(when), "%Y-%m-%d_%H-%M-%S", std::localtime(&now));

    for (int i = 0; i < 100; i++)
    {
        std::snprintf(name, sizeof(name), i ? "%spoq_%s_%d.png" : "%spoq_%s.png", g_config.screenshot_dir, when, i);

        if (GetFileAttributesA(name) == INVALID_FILE_ATTRIBUTES)
            break;
    }

    unsigned error = lodepng_encode32_file(name, reinterpret_cast<unsigned char*>(s->pixels), s->w, s->h);

    poqhd_log("screenshot: %s %s\n", name, error ? lodepng_error_text(error) : "saved");
    std::free(s->pixels);
    std::free(s);
    return 0;
}

/* the frame saved as PNG (on a thread of its own) */
void capture()
{
    com_ptr<ID3D11Texture2D> staging = staged(g.frame.tex, nullptr);
    D3D11_TEXTURE2D_DESC d;
    heap_array<Shot> s;
    heap_array<u32> px;

    if (!staging)
        return;

    staging->GetDesc(&d);

    if (!s.alloc_zero(1) || !px.alloc(static_cast<size_t>(d.Width) * d.Height) ||
        FAILED(mapped(staging, 0, [&](const u8* texels, size_t pitch) {
            for (UINT y = 0; y < d.Height; y++)
            {
                auto* from = reinterpret_cast<const u32*>(texels + y * pitch);
                u32* to = px + static_cast<size_t>(y) * d.Width;

                for (UINT x = 0; x < d.Width; x++)
                    to[x] = 0xFF000000 | (from[x] & 0x00FF00) | (from[x] >> 16 & 0xFF) | (from[x] & 0xFF) << 16;
            }
        })))
        return;
    s->pixels = px;
    s->w = d.Width;
    s->h = d.Height;

    if (HANDLE th = CreateThread(nullptr, 0, shot_save, s, 0, nullptr))
    {
        CloseHandle(th);
        px.release();
        s.release();
    }
}

void device_lost(HRESULT hr);

/* the frame shown: r of the buffer, the weather, the routes, the overlays; false: the swap chain was not ready */
bool show(Buf shown, Rect16 r, const Over* over, const POQHD_PARTICLE* weather, int weather_n, bool game_frame)
{
    if (!g.swapchain || !g.frame.rtv)
        return false;

    /* the swap chain waited for, unless a newer frame is already there: then this one is not shown */
    if (g.frame_wait && WaitForSingleObject(g.frame_wait, more_waiting() ? 0 : 50) != WAIT_OBJECT_0)
        return false;

    EnterCriticalSection(&g_ddraw.cs);
    VIEWPORT vp = g_ddraw.render.viewport;
    LeaveCriticalSection(&g_ddraw.cs);

    const float black[4] = { 0, 0, 0, 1 };

    g.ctx->ClearRenderTargetView(g.frame.rtv, black);
    TIME(mark_show);

    bool video_frame = false;

    if (draw_video(&video_frame))
        game_frame = video_frame;
    else if (Tex* bt = shown ? buf_tex(shown) : nullptr; bt && !r.empty())
    {
        float sx = static_cast<float>(vp.width) / (r.x1 - r.x0), sy = static_cast<float>(vp.height) / (r.y1 - r.y0);
        float k = static_cast<float>(g_buf[shown].s);
        const float uv[4] = { r.x0 * k, r.y0 * k, r.x1 * k, r.y1 * k };
        float ox = vp.x - r.x0 * sx, oy = vp.y - r.y0 * sy;

        /* the deband's radius is given for a 1080 line frame, in the game's pixels */
        float band = g_poqhd.deband > 0 ? g_poqhd.deband * (r.y1 - r.y0) / 1080.0f : 0;
        const float lv[4] = { band * k / bt->w, band * k / bt->h, static_cast<float>(g_frame & 1023), 0 };

        blit(bt->srv, bt->w, bt->h, uv, static_cast<float>(vp.x), static_cast<float>(vp.y), static_cast<float>(vp.x + vp.width),
            static_cast<float>(vp.y + vp.height), g.ps_present, 0, false, lv);
        TIME(mark_scene);

        Target frame = { &g.frame, sx, sy, ox, oy };

        draw_weather(frame, weather, weather_n);
        TIME(mark_weather);

        for (int i = 0; over && i < over->n; i++)
        {
            const Layer& l = over->layer[i];
            Target t = { &g.frame, l.k * sx, l.k * sy, l.ox * sx + ox, l.oy * sy + oy };

            for (size_t at = 0; at < g_routed_n;)
            {
                auto* h = reinterpret_cast<const Head*>(g_routed + at);

                if (h->route == l.route)
                    exec_on(h, t);

                at += h->size;
            }
        }

        TIME(mark_layers);
    }

    float k = g.frame.h / 1080.0f;

    if (POQHD_IMAGE* img = poqhd_fps_image(game_frame, k))
    {
        if (tex_make(&g.fps, img->w, img->h, bgra, false) && img->serial != g.fps_serial)
        {
            g.ctx->UpdateSubresource(g.fps.tex, 0, nullptr, img->pixels, static_cast<UINT>(img->w) * 4, 0);
            g.fps_serial = img->serial;
        }

        const float uv[4] = { 0, 0, static_cast<float>(img->w), static_cast<float>(img->h) };

        blit(g.fps.srv, img->w, img->h, uv, 16 * k, 16 * k, 16 * k + img->w, 16 * k + img->h, g.ps_image, 0, true);
    }

    if (InterlockedExchange(&g_screenshot, 0))
        capture();

    com_ptr<ID3D11Texture2D> bb;

    if (SUCCEEDED(g.swapchain->GetBuffer(0, IID_ID3D11Texture2D, bb.put_void())))
        g.ctx->CopyResource(bb, g.frame.tex);

    TIME(mark_end);

    HRESULT hr;

    if (g_poqhd.frame_pacing == 1 && g.tearing && !g_config.vsync)
        hr = g.swapchain->Present(0, DXGI_PRESENT_ALLOW_TEARING);
    else
        hr = g.swapchain->Present(g_config.vsync || poqhd_pacing_locked() ? 1 : 0, 0);

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        device_lost(hr);

    return true;
}

void present(const OpPresent* op)
{
#ifdef POQHD_DEV
    if (g_trace.frames)
        g_trace.frames--;

    trace_start();
    time_start();

    /* the device lost, as a driver's reset loses it: the file <game>\lost */
    char lost[MAX_PATH];

    std::snprintf(lost, sizeof(lost), "%slost", g_config.game_path);

    if (DeleteFileA(lost))
        device_lost(DXGI_ERROR_DEVICE_RESET);
#endif

    auto* over = static_cast<const Over*>(blob_get(op->over));

    EnterCriticalSection(&g_ddraw.cs);
    VIEWPORT vp = g_ddraw.render.viewport;
    LeaveCriticalSection(&g_ddraw.cs);

    k_update(op->r.x1 - op->r.x0, op->r.y1 - op->r.y0, vp);
    show(op->h.dst, op->r, over, static_cast<const POQHD_PARTICLE*>(blob_get(op->weather)), op->weather_n, true);
    TIME(mark_end);             /* a frame not shown (show returned early): ends here */
    blob_free(op->over);
    blob_free(op->weather);
    keep_settled();
    g_routed_n = 0;
    g_frame++;
    pic_trim();
}

/* ---- the device ---- */

#define VS(name, out) SUCCEEDED(g.device->CreateVertexShader(g_shader_##name, sizeof(g_shader_##name), nullptr, out))
#define PS(name, out) SUCCEEDED(g.device->CreatePixelShader(g_shader_##name, sizeof(g_shader_##name), nullptr, out))

bool make_states()
{
    bool ok = VS(vs_draw, g.vs_draw.put()) && VS(vs_rects, g.vs_rects.put()) && VS(vs_particle, g.vs_particle.put()) &&
        PS(ps_solid, g.ps_solid.put()) && PS(ps_draw, g.ps_draw.put()) && PS(ps_draw_one, g.ps_draw_one.put()) &&
        PS(ps_dim, g.ps_dim.put()) && PS(ps_glyph, g.ps_glyph.put()) && PS(ps_present, g.ps_present.put()) &&
        PS(ps_image, g.ps_image.put()) && PS(ps_video, g.ps_video.put()) && PS(ps_particle, g.ps_particle.put());

    D3D11_BUFFER_DESC bd = {};

    bd.ByteWidth = sizeof(Constants);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = ok && SUCCEEDED(g.device->CreateBuffer(&bd, nullptr, g.cb.put()));

    bd.ByteWidth = light_levels * 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.CPUAccessFlags = 0;
    ok = ok && SUCCEEDED(g.device->CreateBuffer(&bd, nullptr, g.cb_k.put()));

    bd.ByteWidth = max_rects * 3 * 16;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    D3D11_SHADER_RESOURCE_VIEW_DESC rd = {};

    rd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    rd.Buffer.NumElements = max_rects * 3;
    ok = ok && SUCCEEDED(g.device->CreateBuffer(&bd, nullptr, g.rects.put())) &&
        SUCCEEDED(g.device->CreateShaderResourceView(g.rects, &rd, g.rects_srv.put()));

    D3D11_SAMPLER_DESC sd = {};

    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    ok = ok && SUCCEEDED(g.device->CreateSamplerState(&sd, g.s_lin.put()));
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    ok = ok && SUCCEEDED(g.device->CreateSamplerState(&sd, g.s_pt.put()));

    /* premultiplied over */
    D3D11_BLEND_DESC bl = {};

    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ok = ok && SUCCEEDED(g.device->CreateBlendState(&bl, g.over.put()));

    D3D11_RASTERIZER_DESC ra = {};

    ra.FillMode = D3D11_FILL_SOLID;
    ra.CullMode = D3D11_CULL_NONE;
    ra.DepthClipEnable = TRUE;
    ra.ScissorEnable = TRUE;
    ok = ok && SUCCEEDED(g.device->CreateRasterizerState(&ra, g.raster.put()));

    if (!ok)
    {
        poqhd_log("gpu: the shaders or states could not be made\n");
        return false;
    }

    /* what stays bound */
    ID3D11SamplerState* samplers[2] = { g.s_lin, g.s_pt };
    ID3D11Buffer* cbs[2] = { g.cb, g.cb_k };

    g.ctx->RSSetState(g.raster);
    g.ctx->IASetInputLayout(nullptr);
    g.ctx->VSSetConstantBuffers(0, 2, cbs);
    g.ctx->PSSetConstantBuffers(0, 2, cbs);
    g.ctx->PSSetSamplers(0, 2, samplers);
    return true;
}

bool make_swapchain()
{
    com_ptr<IDXGIDevice1> dd;
    com_ptr<IDXGIAdapter> adapter;
    com_ptr<IDXGIFactory2> factory;

    if (FAILED(g.device->QueryInterface(IID_IDXGIDevice1, dd.put_void())) || FAILED(dd->GetAdapter(adapter.put())) ||
        FAILED(adapter->GetParent(IID_IDXGIFactory2, factory.put_void())))
        return false;

    DXGI_ADAPTER_DESC ad;

    if (SUCCEEDED(adapter->GetDesc(&ad)))
        poqhd_log("gpu: adapter %ls\n", ad.Description);

    dd->SetMaximumFrameLatency(1);

    DXGI_SWAP_CHAIN_DESC1 desc = {};

    desc.Width = g_ddraw.render.width;
    desc.Height = g_ddraw.render.height;
    desc.Format = bgra;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    /* allowed to tear, so variable refresh can follow the game (frame_pacing=1) */
    com_ptr<IDXGIFactory5> f5;
    BOOL tearing = FALSE;

    if (SUCCEEDED(factory->QueryInterface(IID_IDXGIFactory5, f5.put_void())) &&
        FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
        tearing = FALSE;

    if (tearing)
        desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    HRESULT hr = factory->CreateSwapChainForHwnd(g.device, g_ddraw.hwnd, &desc, nullptr, nullptr, g.swapchain.put());

    if (FAILED(hr))
    {
        poqhd_log("gpu: CreateSwapChainForHwnd failed %08X\n", static_cast<unsigned>(hr));
        return false;
    }

    factory->MakeWindowAssociation(g_ddraw.hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    g.bb_w = desc.Width;
    g.bb_h = desc.Height;
    g.sc_flags = desc.Flags;
    g.tearing = tearing != FALSE;

    com_ptr<IDXGISwapChain2> sc2;

    if (SUCCEEDED(g.swapchain->QueryInterface(IID_IDXGISwapChain2, sc2.put_void())))
    {
        sc2->SetMaximumFrameLatency(1);
        g.frame_wait = sc2->GetFrameLatencyWaitableObject();
    }

    return true;
}

/* what depends on the window's size */
bool resize()
{
    g.ctx->OMSetRenderTargets(0, nullptr, nullptr);

    if (g.bb_w != static_cast<int>(g_ddraw.render.width) || g.bb_h != static_cast<int>(g_ddraw.render.height))
    {
        HRESULT hr = g.swapchain->ResizeBuffers(0, g_ddraw.render.width, g_ddraw.render.height, DXGI_FORMAT_UNKNOWN, g.sc_flags);

        if (FAILED(hr))
        {
            poqhd_log("gpu: ResizeBuffers %dx%d failed %08X\n", g_ddraw.render.width, g_ddraw.render.height, static_cast<unsigned>(hr));
            return false;
        }

        g.bb_w = g_ddraw.render.width;
        g.bb_h = g_ddraw.render.height;
    }

    if (!tex_make(&g.frame, g.bb_w, g.bb_h, bgra, true))
        return false;

    poqhd_log("gpu: %dx%d shown in %dx%d\n", g_ddraw.width, g_ddraw.height, g.bb_w, g.bb_h);
    return true;
}

/* the device, its states and the swap chain for the window made; false: none (shader model 4.0: Direct3D 10 class GPUs and later) */
bool device_make()
{
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
        g.device.put(), &level, g.ctx.put());

    if (FAILED(hr))
    {
        poqhd_log("gpu: D3D11CreateDevice failed %08X\n", static_cast<unsigned>(hr));
        return false;
    }

    g.hwnd = g_ddraw.hwnd;
    g.max_tex = level >= D3D_FEATURE_LEVEL_11_0 ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION : D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    pictures::set_max_texture(g.max_tex);

    /* ClearView: Direct3D 11.1's context, on a driver that has it */
    D3D11_FEATURE_DATA_D3D11_OPTIONS opt = {};

    if (SUCCEEDED(g.device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opt, sizeof(opt))) && opt.ClearView)
        g.ctx->QueryInterface(IID_ID3D11DeviceContext1, g.ctx1.put_void());

    if (!make_states() || !make_swapchain())
        return false;

    poqhd_log("gpu: device made, feature level %X%s\n", static_cast<unsigned>(level), g.ctx1 ? "" : ", no ClearView: fills drawn");
    return resize();
}

/*
 * The device made (again): the buffers that were kept as they were, the
 * others drawn again by the game; false: none yet, tried again at the next
 * frame (what is put meanwhile is not executed).
 */
bool device_remake()
{
    gpu_release();

    if (!device_make())
    {
        gpu_release();
        return false;
    }

    restore_kept();
    light_upload();
    repaint();
    return true;
}

void device_lost(HRESULT hr)
{
    poqhd_log("gpu: device lost %08X (reason %08X)\n", static_cast<unsigned>(hr),
        g.device ? static_cast<unsigned>(g.device->GetDeviceRemovedReason()) : 0);

    if (!device_remake())
        poqhd_log("gpu: no device yet\n");
}

/*
 * An operation while there is no device: what the buffers are and the light
 * kept, nothing drawn (the game draws again once there is one), what is read
 * back black.
 */
void idle(const Head* h)
{
    switch (h->kind)
    {
    case Kind::create:
        exec_create(reinterpret_cast<const OpCreate*>(h));
        break;

    case Kind::release:
        g_buf[h->dst].clear();
        g_buf[h->dst].live = false;
        break;

    case Kind::hold:
        exec_hold(reinterpret_cast<const OpHold*>(h));
        break;

    case Kind::table:
        exec_table(reinterpret_cast<const OpTable*>(h));
        break;

    case Kind::grid:
        exec_grid(reinterpret_cast<const OpGrid*>(h));
        break;

    case Kind::present:
        blob_free(reinterpret_cast<const OpPresent*>(h)->over);
        blob_free(reinterpret_cast<const OpPresent*>(h)->weather);
        g_routed_n = 0;
        g_frame++;
        break;

    case Kind::shot:
        blob_free(reinterpret_cast<const OpShot*>(h)->path);
        break;

    case Kind::pull:
    {
        auto* op = reinterpret_cast<const OpPull*>(h);

        if (void* out = const_cast<void*>(blob_get(op->pixels)))
            std::memset(out, 0, size_t(op->w) * op->h_ * 2);

        break;
    }

    case Kind::check:
        blob_free(reinterpret_cast<const OpCheck*>(h)->pixels);
        break;

    default:
        break;
    }
}

}

}

using namespace draw;
using namespace draw::gpu;

/* the window thread's, the renderer stopped: the device made, or what depends on the window made again */
extern "C" BOOL gpu_create()
{
    if (!g.device)
        return device_remake();

    /* another window: a swap chain for it (the device and what is on it stay) */
    if (g.hwnd != g_ddraw.hwnd)
    {
        g.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        g.swapchain.reset();
        g.frame_wait.reset();
        g.hwnd = g_ddraw.hwnd;

        if (!make_swapchain())
            return FALSE;
    }

    return resize();
}

/* the device and all made on it let go; the buffers are made again, blank, as they are next drawn */
extern "C" BOOL gpu_release()
{
    if (g.ctx)
    {
        g.ctx->ClearState();
        g.ctx->Flush();
    }

#ifdef POQHD_DEV
    time_reset();
#endif

    for (Buffer& b : g_buf)
    {
        b.t.reset();
        b.copy.reset();
    }

    for (PicTex& p : g_pic)
        if (p.made)
            pic_free(p);

    for (int i = 0; g_layouts && i < layout_slots; i++)
        g_layouts[i].clear();

    glyphs_reset();
    g_grid_ok = false;
    g.~Device();
    ::new (&g) Device();
    return TRUE;
}

extern "C" void gpu_screenshot()
{
    InterlockedExchange(&g_screenshot, 1);
}

/*
 * The render thread: the stream executed as it comes; woken without a frame
 * of the game's (a video's frame: the game shows nothing while one plays),
 * the video shown.
 */
extern "C" DWORD WINAPI gpu_main(LPVOID)
{
    while (g_ddraw.render.run)
    {
        Chunk* c = take(50);

        if (!c)
        {
            DWORD* px;
            int w, h;
            DWORD serial;

            /* a video's frame (a screenshot asked for waits for the next frame shown) */
            if (poqhd_mf_frame(&px, &w, &h, &serial) && g.device)
                show(0, {}, nullptr, nullptr, 0, false);

            continue;
        }

        for (u32 at = 0; at < c->used;)
        {
            auto* op = reinterpret_cast<const Head*>(c->data + at);

            exec(op);
            at += op->size;
        }

        done(c);
    }

    return 0;
}
