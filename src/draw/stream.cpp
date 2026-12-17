/*
 * The operation stream's chunks: filled on the game thread, handed to the
 * render thread in order, given back to be filled again. The game thread
 * waits when the render thread is far behind (as a GPU's queue holds back a
 * program that draws faster than it).
 */
#include "ops.hpp"

#include "draw.h"

#include <algorithm>
#include <cstdlib>

namespace draw
{

namespace
{

constexpr int max_waiting = 256;    /* chunks handed over, not executed: 64 MB */

SRWLOCK g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_ready = CONDITION_VARIABLE_INIT;      /* a chunk handed over */
CONDITION_VARIABLE g_room = CONDITION_VARIABLE_INIT;       /* one executed */
Chunk* g_head;                      /* handed over, oldest first */
Chunk* g_tail;
int g_waiting;
bool g_woken;                       /* draw_wake: take() returns at once */
Chunk* g_pool;                      /* given back */
Chunk* g_fill;                      /* being filled (game thread) */
u32 g_seq = 1;
volatile LONG g_done;
Route g_route[max_buffers];         /* where operations into a buffer go (game thread) */
u32 g_changes[max_buffers];         /* operations put into a buffer (game thread) */
Head* g_last;                       /* the last operation put with a route: its extent not counted yet */
Rect16 g_extent[max_routes];

Rect16 unite(Rect16 a, Rect16 b)
{
    if (a.empty())
        return b;

    if (b.empty())
        return a;

    return { std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
}

Rect16 meet(Rect16 a, Rect16 b)
{
    return { std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1) };
}

/* the last routed operation, filled by now, counted */
void settle()
{
    if (g_last)
        g_extent[g_last->route] = unite(g_extent[g_last->route], extent(g_last));

    g_last = nullptr;
}

Chunk* chunk_new()
{
    AcquireSRWLockExclusive(&g_lock);
    Chunk* c = g_pool;

    if (c)
        g_pool = c->next;

    ReleaseSRWLockExclusive(&g_lock);

    if (!c)
        c = static_cast<Chunk*>(std::malloc(sizeof(Chunk)));

    if (c)
    {
        c->next = nullptr;
        c->seq = g_seq;
        c->used = 0;
    }

    return c;
}

}

void* put(Kind kind, Buf dst, size_t bytes)
{
    bytes = (bytes + 7) & ~size_t(7);

    if (bytes > chunk_bytes || bytes > 0xFFFF)
        return nullptr;

    settle();

    if (g_fill && g_fill->used + bytes > chunk_bytes)
        flush();

    if (!g_fill && !(g_fill = chunk_new()))
        return nullptr;

    auto* h = reinterpret_cast<Head*>(g_fill->data + g_fill->used);

    h->kind = kind;
    h->route = draws(kind) ? g_route[dst] : 0;
    h->size = static_cast<u16>(bytes);
    h->dst = dst;
    h->pad2 = 0;
    g_changes[dst]++;
    g_fill->used += static_cast<u32>(bytes);
    g_last = h->route ? h : nullptr;
    return h;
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

    for (Rect16& e : g_extent)
        e = {};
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

    default:
        return {};
    }
}

void flush()
{
    settle();

    Chunk* c = g_fill;

    if (!c || !c->used)
        return;

    g_fill = nullptr;
    g_seq++;
    AcquireSRWLockExclusive(&g_lock);

    while (g_waiting >= max_waiting)
        SleepConditionVariableSRW(&g_room, &g_lock, INFINITE, 0);

    if (g_tail)
        g_tail->next = c;
    else
        g_head = c;

    g_tail = c;
    g_waiting++;
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_ready);
}

u32 seq_now()
{
    return g_fill ? g_fill->seq : g_seq;
}

u32 seq_done()
{
    return static_cast<u32>(g_done);
}

/* woken by done() (g_room: the game thread is its only waiter) */
bool wait_done(u32 seq, DWORD ms)
{
    DWORD start = GetTickCount();

    AcquireSRWLockExclusive(&g_lock);

    while (seq_done() < seq)
    {
        DWORD spent = GetTickCount() - start;

        if (spent >= ms)
            break;

        SleepConditionVariableSRW(&g_room, &g_lock, ms - spent, 0);
    }

    bool done = seq_done() >= seq;

    ReleaseSRWLockExclusive(&g_lock);
    return done;
}

u32 changes(Buf b)
{
    return g_changes[b];
}

Chunk* take(DWORD ms)
{
    AcquireSRWLockExclusive(&g_lock);

    if (!g_head && ms && !g_woken)
        SleepConditionVariableSRW(&g_ready, &g_lock, ms, 0);

    g_woken = false;

    Chunk* c = g_head;

    if (c)
    {
        g_head = c->next;

        if (!g_head)
            g_tail = nullptr;
    }

    ReleaseSRWLockExclusive(&g_lock);
    return c;
}

void done(Chunk* c)
{
    InterlockedExchange(&g_done, static_cast<LONG>(c->seq));
    AcquireSRWLockExclusive(&g_lock);
    c->next = g_pool;
    g_pool = c;
    g_waiting--;
    ReleaseSRWLockExclusive(&g_lock);
    WakeConditionVariable(&g_room);
}

bool more_waiting()
{
    AcquireSRWLockShared(&g_lock);
    bool more = g_head != nullptr;
    ReleaseSRWLockShared(&g_lock);
    return more;
}

/* blobs: in this process, a table of allocations (a shared heap's offsets if the executor moves out) */
namespace
{

constexpr int max_blobs = 4096;

SRWLOCK g_blob_lock = SRWLOCK_INIT;
void* g_blob[max_blobs];        /* [0] unused: blob 0 is none */
int g_blob_free[max_blobs];
int g_blob_free_n;
int g_blob_n = 1;

}

void* blob_new(size_t bytes, Blob* b)
{
    void* p = std::malloc(bytes ? bytes : 1);

    *b = 0;

    if (!p)
        return nullptr;

    AcquireSRWLockExclusive(&g_blob_lock);
    int i = g_blob_free_n ? g_blob_free[--g_blob_free_n] : g_blob_n < max_blobs ? g_blob_n++ : 0;

    if (i)
        g_blob[i] = p;

    ReleaseSRWLockExclusive(&g_blob_lock);

    if (!i)
    {
        std::free(p);
        return nullptr;
    }

    *b = static_cast<Blob>(i);
    return p;
}

const void* blob_get(Blob b)
{
    AcquireSRWLockShared(&g_blob_lock);
    const void* p = b && b < static_cast<Blob>(max_blobs) ? g_blob[b] : nullptr;
    ReleaseSRWLockShared(&g_blob_lock);
    return p;
}

void blob_free(Blob b)
{
    if (!b || b >= static_cast<Blob>(max_blobs))
        return;

    AcquireSRWLockExclusive(&g_blob_lock);
    void* p = g_blob[b];

    g_blob[b] = nullptr;

    if (p)
        g_blob_free[g_blob_free_n++] = static_cast<int>(b);

    ReleaseSRWLockExclusive(&g_blob_lock);
    std::free(p);
}

}

extern "C" void draw_wake()
{
    AcquireSRWLockExclusive(&draw::g_lock);
    draw::g_woken = true;
    ReleaseSRWLockExclusive(&draw::g_lock);
    WakeAllConditionVariable(&draw::g_ready);
}
