#include "draw/gpu/device.hpp"

#include "base/log.hpp"
#include "base/text.hpp"
#include "draw/pictures.hpp"
#include "gpu_shaders.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace draw::gpu
{

Device g;

namespace
{

constexpr int most_rectangles = 8192;       /* drawn at once */

/* ---- made once ---- */

bool shader(com_ptr<ID3D11VertexShader>& s, std::span<const u8> code)
{
    return SUCCEEDED(g.device->CreateVertexShader(code.data(), code.size(), nullptr, s.put()));
}

bool shader(com_ptr<ID3D11PixelShader>& s, std::span<const u8> code)
{
    return SUCCEEDED(g.device->CreatePixelShader(code.data(), code.size(), nullptr, s.put()));
}

bool make_shaders()
{
    return shader(g.vs_draw, g_shader_vs_draw) && shader(g.vs_rects, g_shader_vs_rects) && shader(g.vs_particle, g_shader_vs_particle) &&
        shader(g.ps_solid, g_shader_ps_solid) && shader(g.ps_draw, g_shader_ps_draw) && shader(g.ps_draw_one, g_shader_ps_draw_one) &&
        shader(g.ps_draw_four, g_shader_ps_draw_four) && shader(g.ps_dim, g_shader_ps_dim) && shader(g.ps_tint, g_shader_ps_tint) &&
        shader(g.ps_glyph, g_shader_ps_glyph) && shader(g.ps_video, g_shader_ps_video) && shader(g.ps_particle, g_shader_ps_particle);
}

bool make_states()
{
    CD3D11_BUFFER_DESC constants(sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    CD3D11_SAMPLER_DESC sampler(CD3D11_DEFAULT{});
    CD3D11_BLEND_DESC over(CD3D11_DEFAULT{}), times(CD3D11_DEFAULT{});
    CD3D11_RASTERIZER_DESC raster(CD3D11_DEFAULT{});
    auto blend = [](D3D11_RENDER_TARGET_BLEND_DESC& b, D3D11_BLEND source, D3D11_BLEND there, D3D11_BLEND there_alpha) {
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = source;
        b.DestBlend = there;
        b.DestBlendAlpha = there_alpha;
    };

    blend(over.RenderTarget[0], D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA);
    blend(times.RenderTarget[0], D3D11_BLEND_ZERO, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_ONE);
    raster.CullMode = D3D11_CULL_NONE;
    raster.ScissorEnable = TRUE;

    if (FAILED(g.device->CreateBuffer(&constants, nullptr, g.constants.put())) ||
        FAILED(g.device->CreateSamplerState(&sampler, g.linear.put())) ||
        FAILED(g.device->CreateBlendState(&over, g.over.put())) || FAILED(g.device->CreateBlendState(&times, g.times.put())) ||
        FAILED(g.device->CreateRasterizerState(&raster, g.raster.put())))
        return false;

    /* what stays bound */
    g.ctx->RSSetState(g.raster.get());
    g.ctx->VSSetConstantBuffers(0, 1, g.constants.addressof());
    g.ctx->PSSetConstantBuffers(0, 1, g.constants.addressof());
    g.ctx->PSSetSamplers(0, 1, g.linear.addressof());
    return true;
}

bool make_swapchain(const Screen& screen)
{
    com_ptr<IDXGIDevice1> dxgi;
    com_ptr<IDXGIAdapter> adapter;
    com_ptr<IDXGIFactory2> factory;
    com_ptr<IDXGIFactory5> factory5;
    com_ptr<IDXGISwapChain1> chain;
    DXGI_ADAPTER_DESC about;
    BOOL tearing = FALSE;

    if (FAILED(g.device->QueryInterface(IID_PPV_ARGS(dxgi.put()))) || FAILED(dxgi->GetAdapter(adapter.put())) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put()))))
        return false;

    if (SUCCEEDED(adapter->GetDesc(&about)))
        log_line("gpu: adapter {}", utf8(about.Description));

    /* allowed to tear, so variable refresh can follow the game (frame_pacing=1) */
    if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(factory5.put()))) &&
        FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
        tearing = FALSE;

    DXGI_SWAP_CHAIN_DESC1 desc = {
        .Width = static_cast<UINT>(screen.client.w),
        .Height = static_cast<UINT>(screen.client.h),
        .Format = bgra,
        .SampleDesc = { 1, 0 },
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = 3,
        .Scaling = DXGI_SCALING_STRETCH,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
        .AlphaMode = DXGI_ALPHA_MODE_IGNORE,
        .Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0),
    };

    HRESULT hr = factory->CreateSwapChainForHwnd(g.device.get(), screen.hwnd, &desc, nullptr, nullptr, chain.put());

    if (SUCCEEDED(hr))
        hr = chain->QueryInterface(IID_PPV_ARGS(g.swapchain.put()));

    if (FAILED(hr))
    {
        log_line("gpu: CreateSwapChainForHwnd failed {:08X}", static_cast<u32>(hr));
        return false;
    }

    factory->MakeWindowAssociation(screen.hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    g.hwnd = screen.hwnd;
    g.flags = desc.Flags;
    g.tearing = tearing;
    g.ready.reset(g.swapchain->GetFrameLatencyWaitableObject());
    g.ahead = 1;
    return true;
}

/* ---- each draw ---- */

/* the states a draw into t within px has */
void begin(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11VertexShader* vs, ID3D11PixelShader* ps,
    ID3D11BlendState* blend)
{
    D3D11_VIEWPORT viewport = { 0, 0, static_cast<float>(t.tex->w), static_cast<float>(t.tex->h), 0, 1 };
    D3D11_MAPPED_SUBRESOURCE m;

    if (SUCCEEDED(g.ctx->Map(g.constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        std::memcpy(m.pData, &c, sizeof(c));
        g.ctx->Unmap(g.constants.get(), 0);
    }

    ID3D11RenderTargetView* const targets[] = { t.tex->rtv.get(), t.also ? t.also->rtv.get() : nullptr };

    g.ctx->OMSetRenderTargets(t.also ? 2 : 1, targets, nullptr);
    g.ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
    g.ctx->RSSetViewports(1, &viewport);
    g.ctx->RSSetScissorRects(1, &px);
    g.ctx->VSSetShader(vs, nullptr, 0);
    g.ctx->PSSetShader(ps, nullptr, 0);
}

}

/* ---- textures and lists ---- */

bool Tex::make(int width, int height, DXGI_FORMAT format, bool drawn_into)
{
    if (tex && w == width && h == height)
        return true;

    *this = {};

    if (width <= 0 || height <= 0 || width > g.max_texture || height > g.max_texture)
        return false;

    CD3D11_TEXTURE2D_DESC desc(format, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE | (drawn_into ? D3D11_BIND_RENDER_TARGET : 0));

    if (FAILED(g.device->CreateTexture2D(&desc, nullptr, tex.put())) ||
        FAILED(g.device->CreateShaderResourceView(tex.get(), nullptr, srv.put())) ||
        (drawn_into && FAILED(g.device->CreateRenderTargetView(tex.get(), nullptr, rtv.put()))))
    {
        *this = {};
        return false;
    }

    w = width;
    h = height;
    return true;
}

bool Tex::room(int width, int height, DXGI_FORMAT format)
{
    return make(std::max(width, w), std::max(height, h), format);
}

void Tex::write(const void* texels, int pitch, const D3D11_BOX* part)
{
    g.ctx->UpdateSubresource(tex.get(), 0, part, texels, pitch, 0);
}

void Tex::bind(Slot slot) const
{
    g.ctx->PSSetShaderResources(slot, 1, srv.addressof());
}

bool List::make(int length)
{
    CD3D11_BUFFER_DESC desc(length * sizeof(Float4), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    CD3D11_SHADER_RESOURCE_VIEW_DESC view(D3D11_SRV_DIMENSION_BUFFER, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, length);

    return SUCCEEDED(g.device->CreateBuffer(&desc, nullptr, buffer.put())) &&
        SUCCEEDED(g.device->CreateShaderResourceView(buffer.get(), &view, srv.put()));
}

bool List::write(std::span<const std::byte> data)
{
    D3D11_MAPPED_SUBRESOURCE m;

    if (!buffer || FAILED(g.ctx->Map(buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return false;

    std::memcpy(m.pData, data.data(), data.size());
    g.ctx->Unmap(buffer.get(), 0);
    return true;
}

com_ptr<ID3D11Texture2D> staged(ID3D11Texture2D* tex, const D3D11_BOX* part)
{
    D3D11_TEXTURE2D_DESC from;

    tex->GetDesc(&from);

    UINT w = part ? part->right - part->left : from.Width, h = part ? part->bottom - part->top : from.Height;
    CD3D11_TEXTURE2D_DESC desc(from.Format, w, h, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    com_ptr<ID3D11Texture2D> copy;

    if (SUCCEEDED(g.device->CreateTexture2D(&desc, nullptr, copy.put())))
        g.ctx->CopySubresourceRegion(copy.get(), 0, 0, 0, 0, tex, 0, part);

    return copy;
}

Image read_back(ID3D11Texture2D* tex, const D3D11_BOX* part, bool opaque)
{
    com_ptr<ID3D11Texture2D> copy = staged(tex, part);
    D3D11_TEXTURE2D_DESC desc;

    if (!copy)
        return {};

    copy->GetDesc(&desc);

    Image image(static_cast<int>(desc.Width), static_cast<int>(desc.Height));
    HRESULT hr = mapped(copy.get(), 0, [&](const u8* texels, size_t pitch) {
        for (int y = 0; y < image.h; y++)
        {
            const u8* from = texels + y * pitch;
            u8* to = image.at(0, y);

            for (int x = 0; x < image.w; x++, from += 4, to += 4)
            {
                int a = opaque ? 255 : from[3];

                for (int c = 0; c < 3; c++)
                    to[c] = static_cast<u8>(a ? std::min(255, from[2 - c] * 255 / a) : 0);

                to[3] = static_cast<u8>(a);
            }
        }
    });

    return SUCCEEDED(hr) ? image : Image{};
}

/* ---- drawing ---- */

Float4 colour(u16 c)
{
    return { (c >> 11) / 31.0f, (c >> 5 & 63) / 63.0f, (c & 31) / 31.0f, 1 };
}

Float4 colour_or_key(u16 c)
{
    return c == key565 ? Float4{} : colour(c);
}

std::optional<D3D11_RECT> pixels_of(const Target& t, Rect16 r)
{
    if (!t.tex)
        return std::nullopt;

    /* the first pixel whose centre is at or past an edge, within the target */
    auto pixel = [](float edge, int size) { return std::clamp(static_cast<LONG>(std::ceil(edge - 0.5f)), 0L, static_cast<LONG>(size)); };
    D3D11_RECT px = { pixel(r.x0 * t.ax + t.bx, t.tex->w), pixel(r.y0 * t.ay + t.by, t.tex->h), pixel(r.x1 * t.ax + t.bx, t.tex->w),
        pixel(r.y1 * t.ay + t.by, t.tex->h) };

    if (px.right <= px.left || px.bottom <= px.top)
        return std::nullopt;

    return px;
}

Constants constants_for(const Target& t, Rect16 r)
{
    Constants c = {};

    c.rect = float4(r.x0, r.y0, r.x1, r.y1);
    c.place = { t.ax, t.ay, t.bx, t.by };
    c.target = float4(t.tex->w, t.tex->h, 1.0f / t.tex->w, 1.0f / t.tex->h);
    return c;
}

bool copy_below(const Target& t, const D3D11_RECT& px)
{
    if (!g.below.room(t.tex->w, t.tex->h, bgra))
        return false;

    D3D11_BOX part = box(px.left, px.top, px.right, px.bottom);

    g.ctx->CopySubresourceRegion(g.below.tex.get(), 0, px.left, px.top, 0, t.tex->tex.get(), 0, &part);
    g.below.bind(slot_below);
    return true;
}

void quad(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11PixelShader* ps, ID3D11ShaderResourceView* source,
    ID3D11BlendState* blend)
{
    begin(t, c, px, g.vs_draw.get(), ps, blend);
    g.ctx->PSSetShaderResources(slot_source, 1, &source);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g.ctx->Draw(4, 0);
}

void triangles(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11VertexShader* vs, ID3D11PixelShader* ps, Slot slot,
    const List& list, int vertices, ID3D11BlendState* blend)
{
    begin(t, c, px, vs, ps, blend);
    g.ctx->VSSetShaderResources(slot, 1, list.srv.addressof());
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->Draw(vertices, 0);
}

void rectangles(const Target& t, const Constants& c, const D3D11_RECT& px, ID3D11PixelShader* ps, std::span<const Rectangle> list,
    ID3D11BlendState* blend)
{
    while (!list.empty())
    {
        auto now = list.first(std::min<size_t>(list.size(), most_rectangles));

        if (g.rects.write(std::as_bytes(now)))
            triangles(t, c, px, g.vs_rects.get(), ps, slot_rects, g.rects, static_cast<int>(now.size()) * 6, blend);

        list = list.subspan(now.size());
    }
}

/* ---- the device ---- */

bool device_make(const Screen& screen)
{
    constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, std::size(levels), D3D11_SDK_VERSION,
        g.device.put(), &level, g.ctx.put());

    if (FAILED(hr))
    {
        log_line("gpu: D3D11CreateDevice failed {:08X}", static_cast<u32>(hr));
        return false;
    }

    D3D11_FEATURE_DATA_D3D11_OPTIONS options = {};

    if (SUCCEEDED(g.device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) && options.ClearView)
        g.ctx->QueryInterface(IID_PPV_ARGS(g.ctx1.put()));

    g.max_texture = level >= D3D_FEATURE_LEVEL_11_0 ? D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION : D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    pictures::set_max_texture(g.max_texture);

    if (!make_shaders() || !make_states() || !g.rects.make(most_rectangles * sizeof(Rectangle) / sizeof(Float4)))
    {
        log_line("gpu: the shaders or states could not be made");
        return false;
    }

    log_line("gpu: feature level {:X}{}", static_cast<u32>(level), g.ctx1 ? "" : ", no ClearView: fills drawn");
    return device_fit(screen);
}

bool device_fit(const Screen& screen)
{
    auto [w, h] = screen.client;
    bool sized = g.swapchain && g.hwnd == screen.hwnd && g.frame.w == w && g.frame.h == h;

    if (sized)
        return true;

    /* nothing may hold the swap chain's buffer */
    g.frame = {};
    g.ctx->OMSetRenderTargets(0, nullptr, nullptr);

    if (g.swapchain && g.hwnd == screen.hwnd)
    {
        if (HRESULT hr = g.swapchain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, g.flags); FAILED(hr))
        {
            log_line("gpu: ResizeBuffers {}x{} failed {:08X}", w, h, static_cast<u32>(hr));
            return false;
        }
    }
    else
    {
        /* (a window has one at a time: the old one's end carried out first) */
        g.swapchain.reset();
        g.ready.reset();
        g.taking = false;
        g.ctx->Flush();

        if (!make_swapchain(screen))
            return false;
    }

    /* buffer 0 is always the one to draw into */
    if (FAILED(g.swapchain->GetBuffer(0, IID_PPV_ARGS(g.frame.tex.put()))) ||
        FAILED(g.device->CreateRenderTargetView(g.frame.tex.get(), nullptr, g.frame.rtv.put())))
    {
        g.frame = {};
        return false;
    }

    g.frame.w = w;
    g.frame.h = h;
    log_line("gpu: {}x{} shown in {}x{}", screen.game.w, screen.game.h, w, h);
    return true;
}

void device_release()
{
    if (g.ctx)
    {
        g.ctx->ClearState();
        g.ctx->Flush();
    }

    g = {};
}

bool device_ready(DWORD most)
{
    if (!g.swapchain || !g.frame)
        return false;

    if (!g.taking)
        g.taking = WaitForSingleObject(g.ready.get(), most) == WAIT_OBJECT_0;

    return g.taking;
}

HRESULT device_show(bool at_refresh, bool tear)
{
    /*
     * Frames shown at once replace one another in the swap chain: it takes a
     * second while the first waits for its refresh, so the GPU draws on. Frames
     * shown each at a refresh would queue there: one at a time.
     */
    if (UINT ahead = at_refresh ? 1 : 2; ahead != g.ahead && SUCCEEDED(g.swapchain->SetMaximumFrameLatency(ahead)))
        g.ahead = ahead;

    g.taking = false;
    return g.swapchain->Present(at_refresh ? 1 : 0, tear && g.tearing && !at_refresh ? DXGI_PRESENT_ALLOW_TEARING : 0);
}

}
