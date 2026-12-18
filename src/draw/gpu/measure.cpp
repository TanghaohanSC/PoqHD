#include "draw/gpu/measure.hpp"

#include "draw/gpu/buffers.hpp"
#include "draw/gpu/paint.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "draw/pictures.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace draw::gpu::measure
{

namespace
{

/* ---- what an operation is, in words ---- */

const char* name_of(Kind k)
{
    constexpr const char* names[] = { "create", "release", "hold", "draw", "stretch", "fill", "pixels", "dim", "text", "particles", "table",
        "grid", "present", "shot", "pull", "check" };

    return names[static_cast<int>(k)];
}

std::string words(Rect16 r)
{
    return std::format("{},{}-{},{}", r.x0, r.y0, r.x1, r.y1);
}

std::string words(Buf src, Pic pic)
{
    if (src)
        return std::format("buffer {} ({} wide)", src, buffer(src).tex.w);

    const pictures::Picture* p = pic == no_pic ? nullptr : pictures::get(pic);

    return p ? std::format("picture {} {:08X} {}x{}{}", pic, p->hash, p->w, p->h, picture_redrawn(pic) ? " redrawn" : "")
             : std::format("picture {}", pic);
}

std::string words(const Mode& m)
{
    return std::format("cover {} colour {} blend {} light {} flip {} level {} c {:04X} {:04X} lv {} table {}", static_cast<int>(m.cover),
        static_cast<int>(m.colour), static_cast<int>(m.blend), static_cast<int>(m.light), m.flip, m.level, m.c0, m.c1, m.lv, m.table);
}

std::string words(const OpText& op)
{
    std::string s = std::format("at {},{} cell {} alpha {}:", op.x, op.y, op.cell, op.alpha);

    for (const Glyph& gl : std::span(reinterpret_cast<const Glyph*>(&op + 1), op.n))
        s += std::format(" {:04X}@{}+{}{}", gl.ch, gl.x, gl.adv, gl.painted & 1 ? "" : "(-)");

    return s;
}

std::string words(const Head* h)
{
    const Buffer& f = buffer(h->dst);
    std::string s = std::format("{} into {} ({}x{}, {} wide) route {} ", name_of(h->kind), h->dst, f.size.w, f.size.h, f.tex.w, h->route);

    switch (h->kind)
    {
    case Kind::draw:
    {
        auto& op = *reinterpret_cast<const OpDraw*>(h);

        return s + std::format("{} at {},{} clip {} {}", words(op.src, op.pic), op.dx, op.dy, words(op.clip), words(op.mode));
    }

    case Kind::stretch:
    {
        auto& op = *reinterpret_cast<const OpStretch*>(h);

        return s + std::format("{} {} to {} clip {} {}", words(op.src, op.pic), words(op.from), words(op.to), words(op.clip), words(op.mode));
    }

    case Kind::fill:
    {
        auto& op = *reinterpret_cast<const OpFill*>(h);

        return s + std::format("{:04X} {}", op.colour, words(op.r));
    }

    case Kind::dim:
    {
        auto& op = *reinterpret_cast<const OpDim*>(h);

        return s + std::format("kind {} level {} table {} {} map at {},{} {}x{}", static_cast<int>(op.dim), op.level, op.table, words(op.r),
            op.mx, op.my, op.mw, op.mh);
    }

    case Kind::text:
        return s + words(*reinterpret_cast<const OpText*>(h));

    case Kind::particles:
    {
        auto& op = *reinterpret_cast<const OpParticles*>(h);

        return s + std::format("{} particles clip {}", op.n, words(op.clip));
    }

    default:
        return s + words(extent(h));
    }
}

/* ---- the trace ---- */

struct
{
    int buf, frames;
    Rect16 r;
} g_trace;

void trace_begin()
{
    auto request = read_file(g_config.game / L"trace");
    int b, x0, y0, x1, y1, n = 1;

    if (!request || !take_request(g_config.game / L"trace"))
        return;

    if (std::sscanf(std::string(request->begin(), request->end()).c_str(), "%d %d %d %d %d %d", &b, &x0, &y0, &x1, &y1, &n) < 5)
        return;

    g_trace = { b, std::max(1, n), { static_cast<i16>(x0), static_cast<i16>(y0), static_cast<i16>(x1), static_cast<i16>(y1) } };
    log_line("trace: buffer {} {}, {} frames", b, words(g_trace.r), g_trace.frames);
}

void trace(const Step& s)
{
    const Head* h = s.h;
    Rect16 e = extent(h);
    const Rect16& r = g_trace.r;

    if (g_trace.frames && h->dst == g_trace.buf && e.x1 > r.x0 && e.x0 < r.x1 && e.y1 > r.y0 && e.y0 < r.y1)
        log_line("trace: {}", s.needed ? words(h) : std::format("({})", words(h)));
}

/* ---- the time ---- */

using Clock = std::chrono::steady_clock;
using Query = com_ptr<ID3D11Query>;

constexpr int stages = static_cast<int>(Stage::end);
constexpr const char* stage_names[stages] = { "operations", "scene", "layers", "the rest" };

Query query(D3D11_QUERY kind)
{
    CD3D11_QUERY_DESC desc(kind);
    Query q;

    g.device->CreateQuery(&desc, q.put());
    return q;
}

/* points in time on the GPU: read once they are all there */
struct Stamps
{
    Query reliable;                 /* the clock ran evenly between begin and end, at this rate */
    std::vector<Query> at;
    size_t n = 0;                   /* made */
    bool waiting = false;           /* ended, not read yet */

    void begin()
    {
        if (!reliable)
            reliable = query(D3D11_QUERY_TIMESTAMP_DISJOINT);

        n = 0;
        g.ctx->Begin(reliable.get());
    }

    void stamp()
    {
        if (n == at.size())
            at.push_back(query(D3D11_QUERY_TIMESTAMP));

        g.ctx->End(at[n++].get());
    }

    void end()
    {
        g.ctx->End(reliable.get());
        waiting = true;
    }

    /* the milliseconds between each and the next, once there; empty: they are worth nothing */
    std::optional<std::vector<double>> read()
    {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT rate;
        std::vector<UINT64> t(n);

        if (!waiting || g.ctx->GetData(reliable.get(), &rate, sizeof(rate), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return std::nullopt;

        for (size_t i = 0; i < n; i++)
            if (g.ctx->GetData(at[i].get(), &t[i], sizeof(t[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
                return std::nullopt;

        std::vector<double> ms;

        waiting = false;

        for (size_t i = 1; i < n && !rate.Disjoint && rate.Frequency; i++)
            ms.push_back(1000.0 * static_cast<double>(t[i] - t[i - 1]) / static_cast<double>(rate.Frequency));

        return ms;
    }
};

struct Timing
{
    Clock::time_point until = {};       /* measuring till then */
    bool on = false;

    std::array<Stamps, 4> frames;       /* the last few, until the GPU has drawn them */
    Stamps* frame = nullptr;            /* the one being made */
    std::array<double, stages> sum = {};
    double worst = 0;
    int counted = 0;

    /* one frame, operation by operation */
    enum { no, wanted, making, made } each = no;
    Stamps operations;
    std::vector<std::string> what;
};

Timing g_time;

void time_begin()
{
    if (g_time.on || !take_request(g_config.game / L"time"))
        return;

    g_time = {};
    g_time.on = true;
    g_time.until = Clock::now() + std::chrono::seconds(10);
    g_time.each = Timing::wanted;
    log_line("time: 10 s measured");
}

void read_frames()
{
    for (Stamps& s : g_time.frames)
    {
        auto ms = s.read();

        if (!ms || ms->size() != stages)
            continue;

        double all = 0;

        for (int i = 0; i < stages; i++)
        {
            g_time.sum[i] += (*ms)[i];
            all += (*ms)[i];
        }

        g_time.worst = std::max(g_time.worst, all);
        g_time.counted++;
    }
}

void read_operations()
{
    auto ms = g_time.operations.read();

    if (!ms)
        return;

    g_time.each = Timing::no;

    if (ms->empty())
        return;

    std::vector<size_t> order(ms->size());
    double all = 0;

    for (size_t i = 0; i < order.size(); i++)
    {
        order[i] = i;
        all += (*ms)[i];
    }

    std::ranges::sort(order, std::greater(), [&](size_t i) { return (*ms)[i]; });
    order.resize(std::min<size_t>(order.size(), 12));
    log_line("time: a frame of {} operations, {:.2f} ms; the dearest:", g_time.what.size() - 1, all);

    for (size_t i : order)
        log_line("time:   {:.3f} ms  {}", (*ms)[i], g_time.what[i]);
}

void report()
{
    int n = std::max(1, g_time.counted);
    double all = 0;
    std::string by;

    for (int i = 0; i < stages; i++)
    {
        all += g_time.sum[i];
        by += std::format(", {} {:.1f}", stage_names[i], g_time.sum[i] / n);
    }

    log_line("time: {:.1f} ms a frame (worst {:.1f}){}; {} frames timed", all / n, g_time.worst, by, g_time.counted);
    g_time.on = false;
}

}

void frame()
{
    if (g_trace.frames)
        g_trace.frames--;

    trace_begin();
    time_begin();
}

void stage(Stage s)
{
    Timing& t = g_time;

    if (!t.on || !g.device)
        return;

    if (s == Stage::operations && !t.frame)
    {
        /* (all still waited for: this frame is not timed) */
        auto free = std::ranges::find(t.frames, false, &Stamps::waiting);

        if (free == t.frames.end())
            return;

        t.frame = &*free;
        t.frame->begin();
        t.frame->stamp();
        return;
    }

    /* the stages passed over begin with it */
    while (t.frame && t.frame->n <= static_cast<size_t>(s))
        t.frame->stamp();

    if (s != Stage::end)
        return;

    if (t.frame)
    {
        t.frame->end();
        t.frame = nullptr;

        if (t.each == Timing::making)
        {
            t.what.push_back("the frame shown");
            t.operations.stamp();
            t.operations.end();
            t.each = Timing::made;
        }
    }

    read_frames();

    if (t.each == Timing::made)
        read_operations();

    if (Clock::now() >= t.until)
        report();
}

void before(const Step& s)
{
    trace(s);

    if (!s.needed)
        return;

    stage(Stage::operations);

    if (g_time.each == Timing::wanted && g_time.frame)
    {
        g_time.each = Timing::making;
        g_time.operations.begin();
        g_time.operations.stamp();
    }
}

void after(const Step& s)
{
    if (g_time.each != Timing::making || !s.needed || s.h->kind == Kind::present)
        return;

    g_time.what.push_back(words(s.h));
    g_time.operations.stamp();
}

void release()
{
    g_time = {};
}

}
