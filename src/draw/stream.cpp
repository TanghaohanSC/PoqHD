/*
 * The operation stream's chunks: filled on the game thread, handed to the
 * render thread in order, given back to be filled again. The game thread
 * waits when the render thread is far behind (as a GPU's queue holds back a
 * program that draws faster than it).
 */
#include "draw/ops.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

namespace draw
{

namespace
{

constexpr size_t max_waiting = 256;     /* chunks handed over, not executed: 64 MB */

std::mutex g_lock;
std::condition_variable g_ready;        /* a chunk handed over, or wake() */
std::condition_variable g_room;         /* one executed (the game thread is its only waiter) */
std::deque<std::unique_ptr<Chunk>> g_waiting;
size_t g_unfinished;                    /* those waiting and the one being executed */
std::vector<std::unique_ptr<Chunk>> g_pool;     /* given back */
bool g_woken;
std::atomic<u32> g_done;

/* the game thread's */
std::unique_ptr<Chunk> g_fill;          /* being filled */
u32 g_seq = 1;
std::array<Route, max_buffers> g_route;     /* where operations into a buffer go */
std::array<u32, max_buffers> g_changes;     /* operations put into a buffer */
Head* g_tail;                           /* the last operation in g_fill */
Head* g_last;                           /* the last operation put with a route: its extent not counted yet */
std::array<Rect16, max_routes> g_extent;

/* the last routed operation, filled by now, counted */
void settle()
{
    if (g_last)
        g_extent[g_last->route] = unite(g_extent[g_last->route], extent(g_last));

    g_last = nullptr;
}

std::unique_ptr<Chunk> chunk_new()
{
    std::unique_ptr<Chunk> c;

    {
        std::scoped_lock lock(g_lock);

        if (!g_pool.empty())
        {
            c = std::move(g_pool.back());
            g_pool.pop_back();
        }
    }

    if (!c)
        c = std::make_unique_for_overwrite<Chunk>();

    c->seq = g_seq;
    c->used = 0;
    return c;
}

}

void* put(Kind kind, Buf dst, size_t bytes)
{
    bytes = (bytes + 7) & ~size_t(7);

    if (bytes > 0xFFFF)
        return nullptr;

    settle();

    if (g_fill && g_fill->used + bytes > chunk_bytes)
        flush();

    if (!g_fill)
        g_fill = chunk_new();

    auto* h = reinterpret_cast<Head*>(g_fill->data + g_fill->used);

    h->kind = kind;
    h->route = draws(kind) ? g_route[dst] : 0;
    h->size = static_cast<u16>(bytes);
    h->dst = dst;
    h->pad2 = 0;
    g_changes[dst]++;
    g_fill->used += static_cast<u32>(bytes);
    g_fill->last = kind;
    g_last = h->route ? h : nullptr;
    g_tail = h;
    return h;
}

Head* last(Kind kind, Buf dst)
{
    /* (a route's whose extent has been asked for since stays as it is) */
    bool open = g_tail && g_tail->kind == kind && g_tail->dst == dst && g_tail->route == g_route[dst] && (!g_tail->route || g_last == g_tail);

    return open ? g_tail : nullptr;
}

void route(Buf dst, Route r)
{
    settle();
    g_route[dst] = dst ? r : 0;
}

Rect16 route_extent(Route r)
{
    settle();
    return g_extent[r];
}

void routes_clear()
{
    settle();
    g_extent.fill({});
}

Rect16 extent(const Head* h)
{
    switch (h->kind)
    {
    case Kind::draw:
        return reinterpret_cast<const OpDraw*>(h)->clip;

    case Kind::stretch:
        return reinterpret_cast<const OpStretch*>(h)->clip;

    case Kind::fill:
        return reinterpret_cast<const OpFill*>(h)->r;

    case Kind::dim:
        return reinterpret_cast<const OpDim*>(h)->r;

    case Kind::pixels:
    {
        auto* op = reinterpret_cast<const OpPixels*>(h);
        auto* run = reinterpret_cast<const Run*>(op + 1);
        Rect16 r = {};

        for (int i = 0; i < op->n; i++)
            r = unite(r, { run[i].x, run[i].y, static_cast<i16>(run[i].x + run[i].n), static_cast<i16>(run[i].y + 1) });

        return meet(r, op->clip);
    }

    case Kind::text:
    {
        /* the characters' cells, the shadow one pixel right and down, a font's overhang */
        auto* op = reinterpret_cast<const OpText*>(h);
        auto* g = reinterpret_cast<const Glyph*>(op + 1);
        int right = 0;

        for (int i = 0; i < op->n; i++)
            right = std::max(right, g[i].x + g[i].adv);

        Rect16 r = { static_cast<i16>(op->x - 2), static_cast<i16>(op->y - 2), static_cast<i16>(op->x + right + 3),
            static_cast<i16>(op->y + op->cell + 3) };

        return op->n ? meet(r, op->clip) : Rect16{};
    }

    case Kind::particles:
        return reinterpret_cast<const OpParticles*>(h)->clip;

    default:
        return {};
    }
}

void flush()
{
    settle();
    g_tail = nullptr;

    if (!g_fill)
        return;

    g_seq++;

    {
        std::unique_lock lock(g_lock);

        g_room.wait(lock, [] { return g_unfinished < max_waiting; });
        g_waiting.push_back(std::move(g_fill));
        g_unfinished++;
    }

    g_ready.notify_one();
}

u32 seq_now()
{
    return g_seq;
}

u32 seq_done()
{
    return g_done;
}

bool wait_done(u32 seq, std::chrono::milliseconds most)
{
    std::unique_lock lock(g_lock);

    return g_room.wait_for(lock, most, [&] { return g_done >= seq; });
}

u32 changes(Buf b)
{
    return g_changes[b];
}

std::unique_ptr<Chunk> take(std::chrono::milliseconds most)
{
    std::unique_lock lock(g_lock);

    g_ready.wait_for(lock, most, [] { return g_woken || !g_waiting.empty(); });
    g_woken = false;

    if (g_waiting.empty())
        return nullptr;

    auto c = std::move(g_waiting.front());

    g_waiting.pop_front();
    return c;
}

void done(std::unique_ptr<Chunk> c)
{
    {
        std::scoped_lock lock(g_lock);

        g_done = c->seq;
        g_pool.push_back(std::move(c));
        g_unfinished--;
    }

    g_room.notify_one();
}

void wake()
{
    {
        std::scoped_lock lock(g_lock);

        g_woken = true;
    }

    g_ready.notify_one();
}

bool more_waiting()
{
    std::scoped_lock lock(g_lock);

    return !g_waiting.empty();
}

}
