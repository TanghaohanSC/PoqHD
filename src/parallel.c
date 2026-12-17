/*
 * PoqHD: a small worker pool for splitting per-row pixel work across cores.
 * The calling thread takes a share too and returns when every row is done.
 */
#include <windows.h>
#include <string.h>
#include <emmintrin.h>
#include "core.h"

#define MAX_WORKERS 15

typedef struct
{
    HANDLE start;
    int begin, end;
} WORKER;

static WORKER g_workers[MAX_WORKERS];
static int g_worker_count;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;   /* the pool made by the first caller, whichever thread */
static HANDLE g_done;
static LONG g_pending;
static PARALLELFN g_fn;
static void* g_ctx;
static CRITICAL_SECTION g_cs;      /* one job at a time */

static DWORD WINAPI parallel_worker(LPVOID param)
{
    WORKER* w = param;

    for (;;)
    {
        WaitForSingleObject(w->start, INFINITE);
        g_fn(g_ctx, w->begin, w->end);

        if (InterlockedDecrement(&g_pending) == 0)
            SetEvent(g_done);
    }
}

static BOOL CALLBACK parallel_init(INIT_ONCE* once, void* param, void** ctx)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);

    /* every logical core but one for the render thread and one for the system; the caller is one more */
    int n = (int)si.dwNumberOfProcessors - 3;
    g_worker_count = max(0, min(n, MAX_WORKERS));

    InitializeCriticalSection(&g_cs);
    g_done = CreateEventA(NULL, FALSE, FALSE, NULL);

    for (int i = 0; i < g_worker_count; i++)
    {
        g_workers[i].start = CreateEventA(NULL, FALSE, FALSE, NULL);

        HANDLE thread = CreateThread(NULL, 0, parallel_worker, &g_workers[i], 0, NULL);

        if (!thread)
        {
            g_worker_count = i;
            break;
        }

        SetThreadPriority(thread, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(thread);
    }

    return TRUE;
}

void core_parallel_for(int count, PARALLELFN fn, void* ctx)
{
    InitOnceExecuteOnce(&g_once, parallel_init, NULL, NULL);

    /* small jobs are not worth waking anyone */
    if (g_worker_count == 0 || count < 64)
    {
        fn(ctx, 0, count);
        return;
    }

    EnterCriticalSection(&g_cs);

    int parts = g_worker_count + 1;
    int chunk = (count + parts - 1) / parts;

    g_fn = fn;
    g_ctx = ctx;
    g_pending = g_worker_count;

    for (int i = 0; i < g_worker_count; i++)
    {
        g_workers[i].begin = min(count, (i + 1) * chunk);
        g_workers[i].end = min(count, (i + 2) * chunk);
        SetEvent(g_workers[i].start);
    }

    fn(ctx, 0, min(count, chunk));

    WaitForSingleObject(g_done, INFINITE);
    LeaveCriticalSection(&g_cs);
}

void core_stream_copy(void* dst, const void* src, size_t bytes)
{
    BYTE* d = dst;
    const BYTE* s = src;

    /* up to the first 16 byte boundary of the destination */
    while (bytes && ((ULONG_PTR)d & 15))
    {
        *d++ = *s++;
        bytes--;
    }

    for (; bytes >= 64; bytes -= 64, d += 64, s += 64)
    {
        __m128i a = _mm_loadu_si128((const __m128i*)s), b = _mm_loadu_si128((const __m128i*)(s + 16));
        __m128i c = _mm_loadu_si128((const __m128i*)(s + 32)), e = _mm_loadu_si128((const __m128i*)(s + 48));
        _mm_stream_si128((__m128i*)d, a);
        _mm_stream_si128((__m128i*)(d + 16), b);
        _mm_stream_si128((__m128i*)(d + 32), c);
        _mm_stream_si128((__m128i*)(d + 48), e);
    }

    memcpy(d, s, bytes);
}