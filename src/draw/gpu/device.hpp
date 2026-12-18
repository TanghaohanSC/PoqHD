/*
 * The Direct3D 11 device of the render thread: its states, shaders and swap
 * chain, textures, and the two ways anything is drawn (a quad, a list of
 * rectangles).
 *
 * Everything is BGRA, premultiplied, alpha 0 where it is see-through.
 */
#pragma once

#include "base/com.hpp"
#include "base/image.hpp"
#include "draw/draw.hpp"

#include <d3d11_1.h>
#include <dxgi1_5.h>

#include <array>
#include <optional>
#include <span>

namespace draw::gpu
{

using Float4 = std::array<float, 4>;

template <class... V>
Float4 float4(V... v)
{
    return { static_cast<float>(v)... };
}

/* the draw constants (gpu.hlsl's cbuffer draw) */
struct Constants
{
    Float4 rect, place, target, map, src;
    std::array<u32, 4> mode;
    Float4 c0, c1, lv;
    std::array<Float4, 3> m, n;
    Float4 grid;
    std::array<u32, 4> mask;
};

/* the shaders' textures and lists */
enum Slot : UINT
{
    slot_source,
    slot_below,         /* what is there */
    slot_light,
    slot_map,
    slot_glyphs,
    slot_rects,
    slot_particles,
    slot_outline,
};

/* the texels from x0, y0 up to x1, y1 */
inline D3D11_BOX box(LONG x0, LONG y0, LONG x1, LONG y1)
{
    return { static_cast<UINT>(x0), static_cast<UINT>(y0), 0, static_cast<UINT>(x1), static_cast<UINT>(y1), 1 };
}

struct Tex
{
    com_ptr<ID3D11Texture2D> tex;
    com_ptr<ID3D11ShaderResourceView> srv;
    com_ptr<ID3D11RenderTargetView> rtv;        /* null: it is not drawn into */
    int w = 0, h = 0;

    explicit operator bool() const { return tex.get() != nullptr; }

    /* made w x h, if it is not already; false: it can not be */
    bool make(int width, int height, DXGI_FORMAT format, bool drawn_into = false);
    /* at least w x h (grown, never shrunk) */
    bool room(int width, int height, DXGI_FORMAT format);
    /* its texels within part (null: all) */
    void write(const void* texels, int pitch, const D3D11_BOX* part = nullptr);
    void bind(Slot slot) const;
};

/* float4 the shaders read, written anew for each draw */
struct List
{
    com_ptr<ID3D11Buffer> buffer;
    com_ptr<ID3D11ShaderResourceView> srv;

    bool make(int length);
    bool write(std::span<const std::byte> data);
};

/* where a draw lands: target pixel = p * a + b, p in the destination's game pixels */
struct Target
{
    const Tex* tex;     /* null: nowhere */
    float ax, ay, bx, by;
    const Tex* also = nullptr;      /* drawn into with it, pixel for pixel (as large): the frame, while it is to show this buffer */
};

/* a rectangle of a list (vs_rects): where (the destination's game pixels), its texels, its colour */
struct Rectangle
{
    Float4 place, texels, colour;
};

struct Device
{
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> ctx;
    com_ptr<ID3D11DeviceContext1> ctx1;         /* with ClearView; null: the driver has not got it (before WDDM 1.2) */
    int max_texture = 0;                        /* the widest and highest (8192 below feature level 11) */

    HWND hwnd = nullptr;
    com_ptr<IDXGISwapChain2> swapchain;
    wil::unique_handle ready;                   /* the swap chain takes another frame: signalled once for each */
    UINT ahead = 1;                             /* frames it takes ahead of the display (device_show) */
    bool taking = false;                        /* it has been, and no frame shown since */
    UINT flags = 0;
    bool tearing = false;                       /* a frame can be shown without waiting for the display */
    Tex frame;                                  /* the swap chain's: the frame being composed */

    com_ptr<ID3D11VertexShader> vs_draw, vs_rects, vs_particle;
    com_ptr<ID3D11PixelShader> ps_solid, ps_draw, ps_draw_one, ps_draw_four, ps_dim, ps_tint, ps_glyph, ps_video, ps_particle;
    com_ptr<ID3D11Buffer> constants;
    com_ptr<ID3D11SamplerState> linear;
    com_ptr<ID3D11BlendState> over;             /* what is drawn over what is there (premultiplied) */
    com_ptr<ID3D11BlendState> times;            /* what is there multiplied by it, its alpha kept */
    com_ptr<ID3D11RasterizerState> raster;
    List rects;
    Tex below;                                  /* what a draw reads of its target */
};

extern Device g;

inline constexpr DXGI_FORMAT bgra = DXGI_FORMAT_B8G8R8A8_UNORM;

/* the device, its states and a swap chain for the screen's window; false: none (shader model 4.0: Direct3D 10 class GPUs and later) */
bool device_make(const Screen& screen);
/* the swap chain at the window's size, a new one for another window */
bool device_fit(const Screen& screen);
void device_release();

/* the swap chain takes a frame, waited for ms at most */
bool device_ready(DWORD most);

/* the frame composed shown; at_refresh: in step with the display */
HRESULT device_show(bool at_refresh, bool tear);

/* a 565 colour; the key colour see-through */
Float4 colour(u16 c);
Float4 colour_or_key(u16 c);

/* the target's pixels whose centres a rectangle of game pixels holds, as a quad of it covers them; nothing: none */
std::optional<D3D11_RECT> pixels_of(const Target& t, Rect16 r);

/* the constants every draw into t has, for what it draws within r */
Constants constants_for(const Target& t, Rect16 r);

/* what the target has within px copied to where the shaders read it (slot_below) */
bool copy_below(const Target& t, const D3D11_RECT& px);

/* c.rect drawn within px; blend: with what is there (nullptr: in its place) */
void quad(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11PixelShader* ps, ID3D11ShaderResourceView* source,
    ID3D11BlendState* blend);

/* the same of a list of rectangles */
void rectangles(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11PixelShader* ps, std::span<const Rectangle> list,
    ID3D11BlendState* blend);

/* as many vertices (triangles), made by vs from list */
void triangles(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11VertexShader* vs, ID3D11PixelShader* ps, Slot slot,
    const List& list, int vertices, ID3D11BlendState* blend);

/* a copy of a part of tex (null: all of it) the CPU can read; null: none */
com_ptr<ID3D11Texture2D> staged(ID3D11Texture2D* tex, const D3D11_BOX* part = nullptr);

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

/* the same as a picture; opaque: its alpha means nothing; empty: not read */
Image read_back(ID3D11Texture2D* tex, const D3D11_BOX* part, bool opaque);

}
