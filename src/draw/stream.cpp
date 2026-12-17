/*
 * The operation stream's chunks: filled on the game thread, handed to the
 * render thread in order, given back to be filled again. The game thread
 * waits when the render thread is far behind (as a GPU's queue holds back a
 * program that draws faster than it).
 */
#include "ops.hpp"

#include <cstdlib>
#include <new>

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
Chunk* g_pool;                      /* given back */
Chunk* g_fill;                      /* being filled (game thread) */
u32 g_seq = 1;
volatile LONG g_done;
Buf g_route_dst;                    /* operations into it go to g_route (game thread) */
Route g_route;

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

    if (g_fill && g_fill->used + bytes > chunk_bytes)
        flush();

    if (!g_fill && !(g_fill = chunk_new()))
        return nullptr;

    auto* h = reinterpret_cast<Head*>(g_fill->data + g_fill->used);

    h->kind = kind;
    h->route = dst && dst == g_route_dst ? g_route : 0;
    h->size = static_cast<u16>(bytes);
    h->dst = dst;
    h->pad2 = 0;
    g_fill->used += static_cast<u32>(bytes);
    return h;
}

void route(Buf dst, Route r)
{
    g_route_dst = r ? dst : 0;
    g_route = r;
}

void flush()
{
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

Chunk* take(DWORD ms)
{
    AcquireSRWLockExclusive(&g_lock);

    if (!g_head && ms)
        SleepConditionVariableSRW(&g_ready, &g_lock, ms, 0);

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
