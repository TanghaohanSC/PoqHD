/*
 * PoqHD frame pacing.
 *
 * The game runs its logic in fixed 16 ms ticks (62.5 Hz) and draws one frame
 * per tick. On a 60 Hz display 2.5 frames a second are never shown, on 120 Hz
 * every 25th frame is shown once instead of twice: scrolling hitches about
 * every 0.4 s. frame_pacing picks how this is handled:
 *
 *   0  standard: as it was, the newest frame is shown at each refresh,
 *   1  variable refresh (G-Sync / FreeSync): frames are presented the moment
 *      they are done (DXGI tearing support), the display refreshes in step
 *      with the game at 62.5 Hz,
 *   2  locked to the display: the clock of the game's main loop advances 16 ms
 *      per refresh (per 2 refreshes on 120 Hz, ...), so every frame is shown
 *      for the same time. The game runs at refresh / 62.5 speed (60 Hz: 96%);
 *      offered only when that is within 6%.
 *
 * The main loop (0xAD9F50) loads timeGetTime once into edi and uses it for the
 * tick base, the tick test and its own profiling, nothing else: replacing that
 * single load gives the loop its own clock without touching any other timing
 * (music, animations, network).
 */
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include <math.h>
#include <stdio.h>
#include "core.h"
#include "poqhd.h"

#define RVA_LOOP_CLOCK      0x49F71     /* mov edi, [timeGetTime IAT] */
#define RVA_TIMEGETTIME_IAT 0x557DB8
#define RVA_TICK_BASE       0x262808    /* time of the last tick, advanced 16 ms per tick */

#define TICK_MS 16.0
#define TICK_HZ 62.5

static CRITICAL_SECTION g_cs;
static BOOL g_hooked;
static volatile DWORD* g_tick_base;

/* vblank tracking (lock mode), guarded by g_cs */
static LONGLONG g_qpc_freq;
static LONGLONG g_vb_qpc;           /* predicted time of the last vblank */
static double g_vb_period;          /* in qpc units, 0 = not measured yet */
static LONGLONG g_vb_count;
static int g_vb_good;               /* consecutive vblanks that matched the prediction */
static double g_refresh_hz;

/* the loop clock: v = anchor_v + progress since the anchor */
static int g_clock_mode = -1;       /* 0 real time, 2 vblank locked */
static double g_anchor_v;
static DWORD g_anchor_real;
static double g_anchor_vb;
static double g_last_v;
static int g_lock_n;                /* refreshes per tick */

/* refreshes per tick for a refresh rate, 0 when locking would change the speed by more than 6% */
static int lock_divider(double hz)
{
    if (hz < 30)
        return 0;

    int n = (int)floor(hz / TICK_HZ + 0.5);

    if (n < 1)
        n = 1;

    return fabs(hz / n / TICK_HZ - 1.0) <= 0.06 ? n : 0;
}

/* continuous vblank count now; needs g_cs and a measured period */
static double vblank_now()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    double f = (now.QuadPart - g_vb_qpc) / g_vb_period;

    /* the vblank thread is late or stopped (minimized, display off): do not run ahead */
    if (f > 2.0)
        f = 2.0;

    return g_vb_count + f;
}

static BOOL lock_ready()
{
    return g_poqhd.frame_pacing == 2 && g_vb_period > 0 && g_vb_good >= 30 && g_lock_n > 0;
}

/* the game loop's timeGetTime */
static DWORD WINAPI pacing_clock(void)
{
    DWORD real = timeGetTime();

    EnterCriticalSection(&g_cs);

    int mode = lock_ready() ? 2 : 0;
    double v;

    if (mode != g_clock_mode)
    {
        /* switch clocks without a jump */
        g_anchor_v = g_clock_mode < 0 ? real : g_last_v;
        g_anchor_real = real;

        if (mode == 2)
        {
            /*
             * Put the next tick just after a vblank, so the frame drawn in it
             * is done by the following one: tick due at base + 16 = vblank
             * boundary + 5%.
             */
            double vb = vblank_now();
            g_anchor_vb = ceil(vb) + 0.05;
            g_anchor_v = (g_tick_base ? *g_tick_base : g_anchor_v) + TICK_MS;
        }

        g_clock_mode = mode;
        poqhd_log("pacing: clock %s\n", mode == 2 ? "locked to the display" : "real time");
    }

    if (mode == 2)
        v = g_anchor_v + (vblank_now() - g_anchor_vb) * TICK_MS / g_lock_n;
    else
        v = g_anchor_v + (DWORD)(real - g_anchor_real);

    /* never backwards (the anchor may lie a little ahead after a switch) */
    if (v < g_last_v)
        v = g_last_v;

    g_last_v = v;
    LeaveCriticalSection(&g_cs);

    return (DWORD)(LONGLONG)v;
}

/* the DXGI output showing the game window */
static IDXGIOutput* find_output(HMONITOR monitor)
{
    typedef HRESULT(WINAPI* CREATEFACTORYPROC)(REFIID, void**);
    static CREATEFACTORYPROC create;

    if (!create)
    {
        HMODULE dxgi = LoadLibraryA("dxgi.dll");
        create = dxgi ? (CREATEFACTORYPROC)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
    }

    IDXGIFactory1* factory = NULL;
    IDXGIOutput* found = NULL;

    if (!create || FAILED(create(&IID_IDXGIFactory1, (void**)&factory)))
        return NULL;

    IDXGIAdapter1* adapter;

    for (UINT a = 0; !found && IDXGIFactory1_EnumAdapters1(factory, a, &adapter) != DXGI_ERROR_NOT_FOUND; a++)
    {
        IDXGIOutput* output;

        for (UINT o = 0; !found && IDXGIAdapter1_EnumOutputs(adapter, o, &output) != DXGI_ERROR_NOT_FOUND; o++)
        {
            DXGI_OUTPUT_DESC desc;

            if (SUCCEEDED(IDXGIOutput_GetDesc(output, &desc)) && desc.Monitor == monitor)
                found = output;
            else
                IDXGIOutput_Release(output);
        }

        IDXGIAdapter1_Release(adapter);
    }

    IDXGIFactory1_Release(factory);
    return found;
}

/* follows the display's vblanks with a small phase locked loop while lock mode is selected */
static DWORD WINAPI vblank_thread(LPVOID param)
{
    IDXGIOutput* output = NULL;
    HMONITOR monitor = NULL;
    DWORD checked = 0;

    for (;;)
    {
        if (g_poqhd.frame_pacing != 2 || !g_ddraw.hwnd)
        {
            EnterCriticalSection(&g_cs);
            g_vb_good = 0;
            LeaveCriticalSection(&g_cs);
            Sleep(100);
            continue;
        }

        /* the window may move to another display */
        if (!output || GetTickCount() - checked > 2000)
        {
            HMONITOR m = MonitorFromWindow(g_ddraw.hwnd, MONITOR_DEFAULTTONEAREST);
            checked = GetTickCount();

            if (m != monitor || !output)
            {
                if (output)
                    IDXGIOutput_Release(output);

                output = find_output(m);
                monitor = m;

                EnterCriticalSection(&g_cs);
                g_vb_period = 0;
                g_vb_good = 0;
                LeaveCriticalSection(&g_cs);
            }
        }

        if (!output || FAILED(IDXGIOutput_WaitForVBlank(output)))
        {
            Sleep(100);
            continue;
        }

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);

        EnterCriticalSection(&g_cs);

        if (g_vb_period <= 0)
        {
            /* first vblank: start measuring */
            g_vb_period = -1;
            g_vb_qpc = now.QuadPart;
        }
        else if (g_vb_period < 0)
        {
            g_vb_period = (double)(now.QuadPart - g_vb_qpc);
            g_vb_qpc = now.QuadPart;
            g_vb_count++;
        }
        else
        {
            double predicted = g_vb_qpc + g_vb_period;
            double err = now.QuadPart - predicted;

            if (fabs(err) < g_vb_period * 0.25)
            {
                /* on time: follow slowly, wake-up jitter averages out */
                g_vb_qpc = (LONGLONG)(predicted + err * 0.1);
                g_vb_period += err * 0.01;
                g_vb_count++;
                g_vb_good++;
            }
            else
            {
                /* missed vblanks or a different rate: count what passed and resync */
                double passed = floor((now.QuadPart - g_vb_qpc) / g_vb_period + 0.5);

                if (passed >= 1 && passed < 10)
                    g_vb_count += (LONGLONG)passed;
                else
                    g_vb_period = (double)(now.QuadPart - g_vb_qpc), g_vb_count++;

                g_vb_qpc = now.QuadPart;
                g_vb_good = 0;
            }

            double hz = g_qpc_freq / g_vb_period;

            if (fabs(hz - g_refresh_hz) > 0.5)
            {
                g_refresh_hz = hz;
                g_lock_n = lock_divider(hz);
            }
        }

        LeaveCriticalSection(&g_cs);
    }

    return 0;
}

void poqhd_pacing_init()
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    BYTE* ins = base + RVA_LOOP_CLOCK;

    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpc_freq = f.QuadPart;
    InitializeCriticalSection(&g_cs);

    if (ins[0] != 0x8B || ins[1] != 0x3D || *(DWORD*)(ins + 2) != (DWORD)(base + RVA_TIMEGETTIME_IAT))
    {
        poqhd_log("pacing: main loop not recognized, frame pacing off\n");
        return;
    }

    g_tick_base = (volatile DWORD*)(base + RVA_TICK_BASE);

    /* mov edi, pacing_clock; nop */
    BYTE code[6] = { 0xBF, 0, 0, 0, 0, 0x90 };
    *(DWORD*)(code + 1) = (DWORD)pacing_clock;

    DWORD old_protect;
    VirtualProtect(ins, sizeof(code), PAGE_EXECUTE_READWRITE, &old_protect);
    memcpy(ins, code, sizeof(code));
    VirtualProtect(ins, sizeof(code), old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), ins, sizeof(code));

    HANDLE thread = CreateThread(NULL, 0, vblank_thread, NULL, 0, NULL);

    if (thread)
    {
        SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
        CloseHandle(thread);
    }

    g_hooked = TRUE;
    poqhd_log("pacing: main loop clock hooked, frame_pacing=%d\n", g_poqhd.frame_pacing);
}

/* TRUE while the game's clock follows the display (the renderer then presents on vblank) */
BOOL poqhd_pacing_locked()
{
    return g_hooked && g_clock_mode == 2;
}

/* text for the settings overlay */
void poqhd_pacing_describe(WCHAR* value, int n)
{
    double hz;
    int div;

    if (g_hooked)
    {
        EnterCriticalSection(&g_cs);
        hz = g_refresh_hz;
        div = g_lock_n;
        LeaveCriticalSection(&g_cs);
    }
    else
    {
        hz = 0;
        div = 0;
    }

    switch (g_poqhd.frame_pacing)
    {
    case 1:
        wcsncpy(value, L"可变刷新率（G-Sync/FreeSync）", n);
        break;
    case 2:
        if (!g_hooked)
            wcsncpy(value, L"锁定刷新率（不可用）", n);
        else if (hz <= 0)
            _snwprintf(value, n, L"锁定刷新率（测量中）");
        else if (!div)
            _snwprintf(value, n, L"锁定刷新率（%.0f Hz 不适用）", hz);
        else
            _snwprintf(value, n, L"锁定 %.0f Hz（速度 %.0f%%）", hz, hz / div / TICK_HZ * 100);
        break;
    default:
        wcsncpy(value, L"标准", n);
        break;
    }

    value[n - 1] = 0;
}
