/*
 * The render thread: executes the operation stream (ops.hpp) on the GPU
 * buffers and composes the frame (docs/architecture.md, 5-7).
 *
 * Pictures are drawn from their redrawn version when there is one, else from
 * their pixels. Operations of a route (ui.cpp) are kept for the frame and
 * executed at present onto it, placed as the frame's list of routes has them.
 * Nothing is executed before the swap chain takes a frame; then the newest
 * frame there is is shown, and of all the operations up to it those are
 * executed that it, or a later one, shows something of (plan.hpp).
 *
 * The buffer that frame shows is as a rule the frame pixel for pixel. What is
 * drawn into it then goes into the frame with it (a second target of the same
 * draw), from the operation on that covers it whole: the frame has its picture
 * when its present comes, with no copy of it.
 */
#include "draw/gpu/buffers.hpp"
#include "draw/gpu/measure.hpp"
#include "draw/gpu/paint.hpp"
#include "draw/gpu/plan.hpp"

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
#include <memory>
#include <string>
#include <thread>
#include <utility>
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
Buf g_showing;                          /* the buffer the frame is to show pixel for pixel; 0: none, or not so */
bool g_frame_has;                       /* the frame has what that buffer holds */
List g_particles;
Tex g_video;
std::shared_ptr<const video::Frame> g_video_shown;      /* what g_video holds */

void device_lost(HRESULT hr);

/* ---- the frame ---- */

/* a playing video's frame in place of the game's, as large as it fits; false: none plays */
bool draw_video(const std::shared_ptr<const video::Frame>& now, bool* fresh)
{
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

    /* p in the video's pixels */
    float w = static_cast<float>(now->w), h = static_cast<float>(now->h);
    float k = std::min(g.frame.w / w, g.frame.h / h);
    const Target frame = { &g.frame, k, k, (g.frame.w - w * k) / 2, (g.frame.h - h * k) / 2 };
    const Rect16 all = { 0, 0, static_cast<i16>(now->w), static_cast<i16>(now->h) };

    if (auto px = pixels_of(frame, all))
    {
        Constants c = constants_for(frame, all);

        c.map = now->bottom_up ? Float4{ 1, -1, 0, h } : Float4{ 1, 1, 0, 0 };
        c.src = { w, h, 1 / w, 1 / h };
        c.mode[0] = static_cast<u32>(g_config.filter.load());
        quad(frame, c, *px, g.ps_video.get(), g_video.srv.get(), nullptr);
    }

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
        static_cast<int>(particles.size()) * 6, g.over.get());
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

/* the game's picture: the buffer shown (has: the frame has it), the weather, the frame's routes */
void draw_game(const OpPresent& op, bool has)
{
    const Place& p = g_screen.picture;
    const Rect16& r = op.r;

    if (r.empty())
        return;

    /* the frame's pixels a game pixel, and where the game's 0, 0 is */
    float sx = static_cast<float>(p.w) / (r.x1 - r.x0), sy = static_cast<float>(p.h) / (r.y1 - r.y0);
    float ox = p.x - r.x0 * sx, oy = p.y - r.y0 * sy;
    const Target frame = { &g.frame, sx, sy, ox, oy };

    if (!has)
    {
        const auto shown = source_of(op.h.dst, no_pic, frame);

        if (!shown)
            return;

        draw_source(frame, r, *shown, { .cover = Cover::all }, { 1, 1, 0, 0 });
    }

    measure::stage(Stage::weather);

    if (op.weather)
        draw_weather(frame, { reinterpret_cast<const weather::Particle*>(op.weather), static_cast<size_t>(op.weather_n) });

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

/* a frame composed and shown (device_ready): op's, or a playing video's (null: only that) */
void show(const OpPresent* op)
{
    if (!g.frame)
        return;

    const auto playing = video::frame();
    const bool has = std::exchange(g_frame_has, false) && op && !playing;
    bool fresh = false;

    measure::stage(Stage::scene);

    if (!has)
        g.ctx->ClearRenderTargetView(g.frame.rtv.get(), Float4{ 0, 0, 0, 1 }.data());

    if (!draw_video(playing, &fresh) && op)
    {
        draw_game(*op, has);
        fresh = true;
    }

    measure::stage(Stage::rest);
    draw_fps(fresh);

    if (g_screenshot.exchange(false))
        save_screenshot();

    measure::stage(Stage::end);

    HRESULT hr = device_show(pacing::locked(), g_config.pacing == Pacing::variable);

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

/* the buffer a present shows, if the frame is that buffer pixel for pixel; 0: it is not */
Buf same_as_frame(const OpPresent& op)
{
    if (!g.device || !g.frame)
        return 0;

    const Place& p = g_screen.picture;
    const Buffer& f = buffer(op.h.dst);
    const Tex* tex = target_of(op.h.dst).tex;
    const bool same = tex && tex->w == g.frame.w && tex->h == g.frame.h && p.x == 0 && p.y == 0 && p.w == g.frame.w && p.h == g.frame.h &&
        op.r.x0 == 0 && op.r.y0 == 0 && op.r.x1 == f.size.w && op.r.y1 == f.size.h;

    return same ? op.h.dst : 0;
}

/* where an operation into a buffer draws: the buffer, and the frame with it once it shows the same (s covers it whole, or one before did) */
Target target_for(const Step& s)
{
    Target t = target_of(s.h->dst);

    if (s.h->dst != g_showing || !t.tex)
        return t;

    /* (one that covers whole draws from a buffer, or fills: it does cover if that buffer has a texture) */
    const bool covers = s.whole && (s.h->kind != Kind::draw || target_of(reinterpret_cast<const OpDraw*>(s.h)->src).tex);

    g_frame_has = (g_frame_has || covers) && t.tex->w == g.frame.w && t.tex->h == g.frame.h;

    if (g_frame_has)
        t.also = &g.frame;

    return t;
}

/* an operation executed, or (not needed) what came with it let go */
void run(const Step& s)
{
    const Head* h = s.h;
    const bool needed = s.needed;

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

        if (needed && (g.device || remake()))
            present(op);

        if (needed)
            g_showing = 0;

        g_frame_has = false;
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
        if (!needed || !g.device)
            return;

        execute(h, target_for(s));
        return buffer_drawn(h);
    }
}

constexpr DWORD patience = 50;          /* ms waited for the next chunk, or for the swap chain, before going on without */
constexpr size_t most_chunks = 16;      /* gathered for a frame */

std::vector<std::unique_ptr<Chunk>> g_chunks;       /* taken, not executed yet */

/* a frame ends with it, or the game's thread waits for it */
bool completes(const std::unique_ptr<Chunk>& c)
{
    return c->last == Kind::present || c->last == Kind::pull;
}

void execute_chunks(size_t n, bool shown)
{
    const auto steps = plan({ g_chunks.data(), n }, shown, g_routed);
    const auto present = std::ranges::find_if(steps.rbegin(), steps.rend(), [](const Step& s) { return s.h->kind == Kind::present && s.needed; });

    g_showing = present == steps.rend() ? 0 : same_as_frame(*reinterpret_cast<const OpPresent*>(present->h));
    g_frame_has = false;

    for (const Step& s : steps)
    {
        measure::before(s);
        run(s);
        measure::after(s);
    }

    g_showing = 0;

    for (size_t i = 0; i < n; i++)
        done(std::move(g_chunks[i]));

    g_chunks.erase(g_chunks.begin(), g_chunks.begin() + static_cast<std::ptrdiff_t>(n));
}

/* (a video's frame wakes it: the game shows nothing while one plays) */
void render()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    while (g_run)
    {
        if (auto c = take(std::chrono::milliseconds(patience)))
        {
            g_chunks.push_back(std::move(c));

            /* the rest of the frame comes */
            if (!completes(g_chunks.back()) && g_chunks.size() < most_chunks)
                continue;
        }
        else if (g_chunks.empty())
        {
            if (g.device && video::frame() && device_ready(patience))
                show(nullptr);

            continue;
        }

        bool shown = false;

        if (g_chunks.back()->last == Kind::present)
        {
            /* (without a device the frame tries to make one) */
            shown = !g.device || device_ready(patience);

            while (more_waiting())
                g_chunks.push_back(take({}));
        }

        /* what comes after the last frame's end waits for the rest of its own */
        const auto after = std::ranges::find_if(g_chunks.rbegin(), g_chunks.rend(), completes).base();

        execute_chunks(after == g_chunks.begin() ? g_chunks.size() : static_cast<size_t>(after - g_chunks.begin()), shown);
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
