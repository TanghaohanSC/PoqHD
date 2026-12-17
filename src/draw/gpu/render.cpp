/*
 * The render thread: executes the operation stream (ops.hpp) on the GPU
 * buffers and composes the frame (docs/architecture.md, 5-7).
 *
 * Pictures are drawn from their redrawn version when there is one, else from
 * their pixels. Operations of a route (ui.cpp) are kept for the frame and
 * executed at present onto it, placed as the frame's list of routes has them.
 * A frame waits for the swap chain unless a newer one is already there: then
 * it is not shown (its operations are executed all the same), so the newest
 * frame is shown at each refresh.
 */
#include "draw/gpu/buffers.hpp"
#include "draw/gpu/measure.hpp"
#include "draw/gpu/paint.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "base/text.hpp"
#include "game/pacing.hpp"
#include "game/thumbs.hpp"
#include "game/weather.hpp"
#include "video/video.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <string>
#include <thread>
#include <vector>

namespace draw::gpu
{

namespace
{

using namespace std::chrono_literals;
using measure::Stage;

Screen g_screen;
std::thread g_thread;
std::atomic<bool> g_run;
std::atomic<bool> g_screenshot;

std::vector<std::byte> g_routed;        /* the routed operations of the frame being made, in order */
List g_particles;
Tex g_video;
std::shared_ptr<const video::Frame> g_video_shown;      /* what g_video holds */

void device_lost(HRESULT hr);

/* ---- the frame ---- */

/* texels uv (u0, v0, u1, v1) of t drawn into the frame's place */
void blit(const Tex& t, const Float4& uv, const Float4& place, ID3D11PixelShader* ps, u32 mode, const Float4& lv)
{
    Target frame = { &g.frame, 1, 1, 0, 0 };
    auto [x0, y0, x1, y1] = place;
    Rect16 r = { static_cast<i16>(std::floor(x0)), static_cast<i16>(std::floor(y0)), static_cast<i16>(std::ceil(x1)), static_cast<i16>(std::ceil(y1)) };
    auto px = pixels_of(frame, r);

    if (!px)
        return;

    Constants c = constants_for(frame, r);
    float kx = (uv[2] - uv[0]) / (x1 - x0), ky = (uv[3] - uv[1]) / (y1 - y0);

    c.rect = place;
    c.map = { kx, ky, uv[0] - x0 * kx, uv[1] - y0 * ky };
    c.src = float4(t.w, t.h, 1.0f / t.w, 1.0f / t.h);
    c.mode[0] = mode;
    c.lv = lv;
    quad(frame, c, *px, ps, t.srv.get(), false);
}

/* a playing video in place of the game's frame, as large as it fits; false: none plays */
bool draw_video(bool* fresh)
{
    auto now = video::frame();

    if (!now || !g_video.make(now->w, now->h, DXGI_FORMAT_B8G8R8X8_UNORM))
    {
        g_video_shown.reset();
        return false;
    }

    if (now != g_video_shown)
    {
        g_video.write(now->pixels, now->pitch);
        g_video_shown = now;
        *fresh = true;
    }

    float w = static_cast<float>(now->w), h = static_cast<float>(now->h);
    float k = std::min(g.frame.w / w, g.frame.h / h);
    float x = (g.frame.w - w * k) / 2, y = (g.frame.h - h * k) / 2;
    Float4 uv = now->bottom_up ? Float4{ 0, h, w, 0 } : Float4{ 0, 0, w, h };

    blit(g_video, uv, { x, y, x + w * k, y + h * k }, g.ps_video.get(), static_cast<u32>(g_config.filter.load()), {});
    return true;
}

/* the frame's rain and snow, placed as the buffer shown */
void draw_weather(const Target& t, std::span<const weather::Particle> particles)
{
    if (particles.empty() || (!g_particles.buffer && !g_particles.make(weather::max_particles * sizeof(weather::Particle) / sizeof(Float4))) ||
        !g_particles.write(std::as_bytes(particles)))
        return;

    D3D11_RECT all = { 0, 0, t.tex->w, t.tex->h };

    triangles(t, constants_for(t, {}), all, g.vs_particle.get(), g.ps_particle.get(), slot_particles, g_particles,
        static_cast<int>(particles.size()) * 6, true);
}

/* the operations of a route */
void draw_route(Route route, const Target& t)
{
    for (size_t at = 0; at < g_routed.size();)
    {
        auto* h = reinterpret_cast<const Head*>(g_routed.data() + at);

        if (h->route == route)
            execute(h, t);

        at += h->size;
    }
}

/* the game's picture: the buffer shown, the weather, the frame's routes */
void draw_game(const OpPresent& op)
{
    const Tex* shown = target_of(op.h.dst).tex;
    const Place& p = g_screen.picture;
    const Rect16& r = op.r;

    if (!shown || r.empty())
        return;

    /* the frame's pixels a game pixel, and where the game's 0, 0 is */
    float sx = static_cast<float>(p.w) / (r.x1 - r.x0), sy = static_cast<float>(p.h) / (r.y1 - r.y0);
    float ox = p.x - r.x0 * sx, oy = p.y - r.y0 * sy;
    float k = static_cast<float>(buffer(op.h.dst).s);

    /* the radius that is smoothed over: 8 pixels of a 1080 line frame */
    float band = (g_config.deband ? 8 : 0) * (r.y1 - r.y0) / 1080.0f * k;

    blit(*shown, { r.x0 * k, r.y0 * k, r.x1 * k, r.y1 * k }, float4(p.x, p.y, p.x + p.w, p.y + p.h), g.ps_present.get(), 0,
        float4(band / shown->w, band / shown->h, g_frame & 1023, 0));

    measure::stage(Stage::weather);

    if (op.weather)
        draw_weather({ &g.frame, sx, sy, ox, oy }, { reinterpret_cast<const weather::Particle*>(op.weather), static_cast<size_t>(op.weather_n) });

    measure::stage(Stage::layers);

    if (auto* over = reinterpret_cast<const Over*>(op.over))
        for (const Layer& l : std::span(over->layer, over->n))
            draw_route(l.route, { &g.frame, l.k * sx, l.k * sy, l.ox * sx + ox, l.oy * sy + oy });
}

/* the frame rate over the last second, in the top left corner; fresh: this frame is another than the last */
void draw_fps(bool fresh)
{
    static auto since = std::chrono::steady_clock::now();
    static int frames;
    static std::wstring text;

    frames += fresh;

    if (auto passed = std::chrono::steady_clock::now() - since; passed >= 1s)
    {
        text = std::format(L"{:.0f} fps", frames / std::chrono::duration<double>(passed).count());
        since += passed;
        frames = 0;
    }

    float k = g.frame.h / 1080.0f;

    if (g_config.fps && !text.empty())
        draw_label({ &g.frame, 1, 1, 0, 0 }, text, 16 * k, 16 * k, 22 * k);
}

/* the frame saved as a PNG, on a thread of its own */
void save_screenshot()
{
    Image image = read_back(g.frame.tex.get(), nullptr, true);

    if (!image)
        return;

    std::thread([image = std::move(image)] {
        SYSTEMTIME t;

        GetLocalTime(&t);
        CreateDirectoryW(g_config.screenshots.c_str(), nullptr);

        std::wstring name = std::format(L"poq_{:04}-{:02}-{:02}_{:02}-{:02}-{:02}-{:03}.png", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
            t.wSecond, t.wMilliseconds);
        bool saved = png_write(g_config.screenshots / name, image);

        log_line("screenshot: {} {}", utf8(name), saved ? "saved" : "could not be saved");
    }).detach();
}

/* a frame composed and shown: op's, or a playing video's (null: only that) */
void show(const OpPresent* op)
{
    /* the swap chain waited for, unless a newer frame is already there: then this one is not shown */
    if (!g.swapchain || !g.frame || (g.ready && WaitForSingleObject(g.ready.get(), more_waiting() ? 0 : 50) != WAIT_OBJECT_0))
        return;

    bool fresh = false;

    measure::stage(Stage::scene);
    g.ctx->ClearRenderTargetView(g.frame.rtv.get(), Float4{ 0, 0, 0, 1 }.data());

    if (!draw_video(&fresh) && op)
    {
        draw_game(*op);
        fresh = true;
    }

    measure::stage(Stage::rest);
    draw_fps(fresh);

    if (g_screenshot.exchange(false))
        save_screenshot();

    measure::stage(Stage::end);

    HRESULT hr = device_show(g_config.vsync || pacing::locked(), g_config.pacing == Pacing::variable);

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        device_lost(hr);
}

void present(const OpPresent& op)
{
    /* development, the file <game>\lost: the device lost, as a driver's reset loses it */
    if constexpr (dev_build)
        if (take_request(g_config.game / L"lost"))
            device_lost(DXGI_ERROR_DEVICE_RESET);

    measure::frame();

    if (g.device)
    {
        buffers_scale({ op.r.x1 - op.r.x0, op.r.y1 - op.r.y0 }, { g_screen.picture.w, g_screen.picture.h });
        show(&op);
    }

    measure::stage(Stage::end);     /* (a frame not shown) */

    if (g.device)
    {
        buffers_keep();
        pictures_trim();
    }
}

/* ---- the other operations ---- */

/* for the game: 565, the key where it is see-through (a colour that rounds to the key is one green step off) */
void pull(const OpPull& op)
{
    Image image = g.device ? buffer_read_reduced(op.h.dst) : Image{};
    auto* out = reinterpret_cast<u16*>(op.pixels);
    size_t n = static_cast<size_t>(op.w) * op.h_;

    if (image.size() != Size{ op.w, op.h_ })
    {
        std::fill_n(out, n, 0);
        return;
    }

    for (const u8* px = image.px.data(); n; n--, px += 4, out++)
    {
        auto c = static_cast<u16>((px[0] * 31 + 127) / 255 << 11 | (px[1] * 63 + 127) / 255 << 5 | (px[2] * 31 + 127) / 255);

        *out = px[3] < 128 ? op.key : c == op.key ? static_cast<u16>(c ^ 0x20) : c;
    }
}

void shot(const OpShot& op)
{
    if (Image image = g.device ? buffer_read(op.h.dst, op.r) : Image{})
        thumbs::taken(std::move(image), op.hash, op.scale, reinterpret_cast<const wchar_t*>(op.path));
}

void compare(const OpCheck& op)
{
    if constexpr (dev_build)
        if (Image image = g.device ? buffer_read_reduced(op.h.dst) : Image{}; image.size() == Size{ op.w, op.h_ })
            check::compare(op.h.dst, image, reinterpret_cast<const u16*>(op.pixels), op.keep);
}

/* ---- the device ---- */

/*
 * The device made (again): the buffers that were kept as they were, the
 * others drawn again by the game; false: none yet, tried again at the next
 * frame. Without one what the buffers are and the light is kept, nothing drawn.
 */
bool remake()
{
    release();

    if (!device_make(g_screen))
    {
        release();
        return false;
    }

    buffers_restore();
    paint_restore();
    repaint();
    return true;
}

void device_lost(HRESULT hr)
{
    log_line("gpu: device lost {:08X} (reason {:08X})", static_cast<u32>(hr), static_cast<u32>(g.device->GetDeviceRemovedReason()));

    if (!remake())
        log_line("gpu: no device yet");
}

/* ---- the stream ---- */

void run(const Head* h)
{
    if (h->route)
    {
        auto* bytes = reinterpret_cast<const std::byte*>(h);

        g_routed.insert(g_routed.end(), bytes, bytes + h->size);
        return;
    }

    switch (h->kind)
    {
    case Kind::create:
        return buffer_create(*reinterpret_cast<const OpCreate*>(h));

    case Kind::release:
        return buffer_release(h->dst);

    case Kind::hold:
        return buffer_hold(*reinterpret_cast<const OpHold*>(h));

    case Kind::table:
        return set_table(*reinterpret_cast<const OpTable*>(h));

    case Kind::grid:
        return set_light(*reinterpret_cast<const OpGrid*>(h));

    case Kind::present:
    {
        auto& op = *reinterpret_cast<const OpPresent*>(h);

        if (g.device || remake())
            present(op);

        blob_free(op.over);
        blob_free(op.weather);
        g_routed.clear();
        g_frame++;
        return;
    }

    case Kind::shot:
        shot(*reinterpret_cast<const OpShot*>(h));
        return blob_free(reinterpret_cast<const OpShot*>(h)->path);

    case Kind::pull:
        return pull(*reinterpret_cast<const OpPull*>(h));

    case Kind::check:
        compare(*reinterpret_cast<const OpCheck*>(h));
        return blob_free(reinterpret_cast<const OpCheck*>(h)->pixels);

    default:
        if (!g.device)
            return;

        execute(h, target_of(h->dst));
        return buffer_drawn(h->dst);
    }
}

/* (a video's frame wakes it: the game shows nothing while one plays) */
void render()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    while (g_run)
    {
        std::unique_ptr<Chunk> c = take(50ms);

        if (!c)
        {
            if (g.device && video::frame())
                show(nullptr);

            continue;
        }

        for (u32 at = 0; at < c->used;)
        {
            auto* h = reinterpret_cast<const Head*>(c->data + at);

            measure::before(h);
            run(h);
            measure::after(h);
            at += h->size;
        }

        done(std::move(c));
    }
}

}

bool start(const Screen& screen)
{
    stop();
    g_screen = screen;

    if (g.device ? !device_fit(screen) : !remake())
        return false;

    g_run = true;
    g_thread = std::thread(render);
    return true;
}

void stop()
{
    if (!g_thread.joinable())
        return;

    g_run = false;
    wake();
    g_thread.join();
}

bool running()
{
    return g_thread.joinable();
}

void release()
{
    measure::release();
    pictures_release();
    buffers_release();
    paint_release();
    type_release();
    g_particles = {};
    g_video = {};
    g_video_shown.reset();
    device_release();
}

void screenshot()
{
    g_screenshot = true;
}

}
