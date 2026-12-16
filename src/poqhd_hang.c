/*
 * Development build only (probes are not released).
 *
 * PoqHD hang log: when the game window stops answering messages for a few
 * seconds, the call stacks of the game's main thread and of the render thread
 * are written to poqhd.log (module + offset), once per hang. A hang otherwise
 * leaves nothing behind: Windows only reports "stopped responding".
 *
 * Threads are never suspended to look at them: GetThreadContext on another
 * thread has the kernel take the context in that thread (a kernel APC) and
 * wait for it. A suspended thread whose suspender ends first (the process
 * exits while one is being looked at: ExitProcess ends every other thread)
 * stays suspended for good, and the process never ends.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <mmsystem.h>
#include <tlhelp32.h>
#include "core.h"
#include "poqhd.h"

#ifdef POQHD_DEV

#define HANG_AFTER_MS   3000

static void hang_describe(DWORD addr, char* out, int n)
{
    HMODULE mod = NULL;
    char name[MAX_PATH];

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)addr, &mod) && GetModuleFileNameA(mod, name, sizeof(name)))
    {
        char* base = strrchr(name, '\\');
        _snprintf(out, n, "%s+%X", base ? base + 1 : name, (unsigned)(addr - (DWORD)mod));
    }
    else
    {
        _snprintf(out, n, "%08X", (unsigned)addr);
    }
}

/* executable memory inside a loaded module: a likely return address */
static BOOL hang_is_code(DWORD addr)
{
    MEMORY_BASIC_INFORMATION mbi;
    HMODULE mod;

    return addr > 0x10000 && VirtualQuery((void*)addr, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT &&
        (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) &&
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)addr, &mod);
}

static void hang_log_thread(const char* what, DWORD tid)
{
    HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);

    if (!t)
        return;

    CONTEXT ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

    if (GetThreadContext(t, &ctx))
    {
        char line[2048], where[128];
        int len;

        hang_describe(ctx.Eip, where, sizeof(where));
        len = _snprintf(line, sizeof(line), "hang: %s thread %u at %s, stack:", what, (unsigned)tid, where);

        /*
         * Return addresses on the stack (frame pointers are not reliable in
         * every module). The stack is copied page by page: reading it
         * directly would fault on its guard page.
         */
        static DWORD sp[2048];
        BYTE* at = (BYTE*)ctx.Esp;
        int words = 0, found = 0;

        while (words < 2048)
        {
            SIZE_T chunk = min(4096 - ((DWORD)at & 4095), (SIZE_T)(2048 - words) * 4), got = 0;

            if (!ReadProcessMemory(GetCurrentProcess(), at, sp + words, chunk, &got) || got != chunk)
                break;

            words += (int)(chunk / 4);
            at += chunk;
        }

        for (int i = 0; i < words && found < 24 && len < (int)sizeof(line) - 80; i++)
        {
            if (hang_is_code(sp[i]))
            {
                hang_describe(sp[i], where, sizeof(where));
                len += _snprintf(line + len, sizeof(line) - len, " %s", where);
                found++;
            }
        }

        poqhd_log("%s\n", line);
    }

    CloseHandle(t);
}


/* -------------------------------------------------------------------------
 * sampling profiler (development build only): about 1000 times a second the game thread and the render
 * thread are stopped for a moment and where they are is counted; every minute
 * the busiest places are written to poqhd.log (64-byte blocks of code, the
 * module totals, and for the game thread the game code that made the call).
 */

#define PROF_SLOTS      8192
#define PROF_PERIOD_MS  60000

typedef struct { DWORD addr; DWORD count; } PROF_SLOT;

typedef struct
{
    const char* name;
    PROF_SLOT at[PROF_SLOTS];       /* where the thread was */
    PROF_SLOT caller[PROF_SLOTS];   /* the nearest return address into the game (POQ.exe) */
    DWORD samples;
} PROF_THREAD;

static PROF_THREAD g_prof[2];    /* zeroed (not stored in the file) */
static DWORD g_exe_lo, g_exe_hi;

static void prof_add(PROF_SLOT* t, DWORD addr)
{
    DWORD h = (addr * 2654435761u) >> 19;

    for (int i = 0; i < PROF_SLOTS; i++)
    {
        PROF_SLOT* s = &t[(h + i) & (PROF_SLOTS - 1)];

        if (s->addr == addr || s->addr == 0)
        {
            s->addr = addr;
            s->count++;
            return;
        }
    }
}

/* a return address: what is before it is a call (E8 rel32, or FF /2 with its operand) */
static BOOL prof_return_address(DWORD v)
{
    BYTE b[6];

    if (v - 6 < g_exe_lo || !ReadProcessMemory(GetCurrentProcess(), (void*)(v - 6), b, 6, NULL))
        return FALSE;

    return b[1] == 0xE8 || (b[0] == 0xFF && (b[1] & 0x38) == 0x10) || (b[3] == 0xFF && (b[4] & 0x38) == 0x10) ||
        (b[4] == 0xFF && (b[5] & 0x38) == 0x10);
}

static void prof_sample(PROF_THREAD* p, HANDLE thread)
{
    CONTEXT ctx;

    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL;

    /* the thread runs on: its stack above esp stays committed, read while it changes (a sample) */
    if (GetThreadContext(thread, &ctx))
    {
        p->samples++;
        prof_add(p->at, ctx.Eip & ~0xFu);

        if (ctx.Eip >= g_exe_lo && ctx.Eip < g_exe_hi)
        {
            prof_add(p->caller, ctx.Eip & ~0xFu);
        }
        else
        {
            /* the stack is the thread's own: committed from esp up to its base */
            NT_TIB* tib = NULL;
            DWORD* sp = (DWORD*)ctx.Esp;
            MEMORY_BASIC_INFORMATION mbi;
            DWORD found = 1;

            (void)tib;

            if (VirtualQuery(sp, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT)
            {
                DWORD* end = (DWORD*)((BYTE*)mbi.BaseAddress + mbi.RegionSize);

                for (int i = 0; i < 1024 && sp + i < end; i++)
                {
                    DWORD v;

                    if (!ReadProcessMemory(GetCurrentProcess(), sp + i, &v, 4, NULL))
                        break;

                    if (v >= g_exe_lo && v < g_exe_hi && prof_return_address(v))
                    {
                        prof_add(p->caller, v);
                        found = 0;
                        break;
                    }
                }
            }

            if (found)
                prof_add(p->caller, 0xFFFFFFFF);
        }
    }
}

static int prof_cmp(const void* a, const void* b)
{
    return ((const PROF_SLOT*)b)->count > ((const PROF_SLOT*)a)->count ? 1 :
        ((const PROF_SLOT*)b)->count < ((const PROF_SLOT*)a)->count ? -1 : 0;
}

static void prof_report_table(const char* title, PROF_SLOT* t, DWORD samples, int top)
{
    static PROF_SLOT sorted[PROF_SLOTS];
    char line[2048], where[128];
    int len;

    memcpy(sorted, t, sizeof(sorted));
    qsort(sorted, PROF_SLOTS, sizeof(PROF_SLOT), prof_cmp);

    len = _snprintf(line, sizeof(line), "%s:", title);

    for (int i = 0; i < top && sorted[i].count; i++)
    {
        if (sorted[i].addr == 0xFFFFFFFF)
            strcpy(where, "(none)");
        else
            hang_describe(sorted[i].addr, where, sizeof(where));

        len += _snprintf(line + len, sizeof(line) - len, " %s %.1f%%", where, sorted[i].count * 100.0 / samples);

        if (len > (int)sizeof(line) - 100)
            break;
    }

    poqhd_log("%s\n", line);
}

static void prof_report(PROF_THREAD* p)
{
    if (!p->samples)
        return;

    /* module totals */
    struct { HMODULE mod; DWORD count; } mods[32];
    int nmods = 0;

    for (int i = 0; i < PROF_SLOTS; i++)
    {
        HMODULE mod = NULL;

        if (!p->at[i].count)
            continue;

        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)p->at[i].addr, &mod);

        int j = 0;

        while (j < nmods && mods[j].mod != mod)
            j++;

        if (j == nmods && nmods < 32)
        {
            mods[nmods].mod = mod;
            mods[nmods].count = 0;
            nmods++;
        }

        if (j < nmods)
            mods[j].count += p->at[i].count;
    }

    char line[1024], name[MAX_PATH];
    int len = _snprintf(line, sizeof(line), "profile %s thread, %u samples, modules:", p->name, (unsigned)p->samples);

    for (int k = 0; k < nmods; k++)
    {
        int best = k;

        for (int j = k + 1; j < nmods; j++)
            if (mods[j].count > mods[best].count)
                best = j;

        if (best != k)
        {
            HMODULE m = mods[k].mod; DWORD c = mods[k].count;
            mods[k] = mods[best];
            mods[best].mod = m; mods[best].count = c;
        }

        if (mods[k].count * 200 < p->samples)
            break;

        if (!mods[k].mod || !GetModuleFileNameA(mods[k].mod, name, sizeof(name)))
            strcpy(name, "(no module)");

        char* base = strrchr(name, '\\');
        len += _snprintf(line + len, sizeof(line) - len, " %s %.1f%%", base ? base + 1 : name, mods[k].count * 100.0 / p->samples);
    }

    poqhd_log("%s\n", line);
    prof_report_table("  hot", p->at, p->samples, 25);

    if (p == &g_prof[0])
        prof_report_table("  called from game", p->caller, p->samples, 20);

    memset(p->at, 0, sizeof(p->at));
    memset(p->caller, 0, sizeof(p->caller));
    p->samples = 0;
}

static DWORD WINAPI prof_main(LPVOID unused)
{
    HMODULE exe = GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((BYTE*)exe + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    HANDLE game = NULL, render = NULL;
    DWORD game_tid = 0, last = GetTickCount();

    g_prof[0].name = "game";
    g_prof[1].name = "render";
    g_exe_lo = (DWORD)exe;
    g_exe_hi = g_exe_lo + nt->OptionalHeader.SizeOfImage;
    timeBeginPeriod(1);

    for (;;)
    {
        Sleep(1);

        HWND hwnd = g_ddraw.hwnd;
        DWORD tid = hwnd ? GetWindowThreadProcessId(hwnd, NULL) : 0;

        if (tid && tid != game_tid)
        {
            if (game)
                CloseHandle(game);

            game = OpenThread(THREAD_GET_CONTEXT, FALSE, tid);
            game_tid = tid;
        }

        if (!render && g_ddraw.render.thread)
            DuplicateHandle(GetCurrentProcess(), g_ddraw.render.thread, GetCurrentProcess(), &render, 0, FALSE, DUPLICATE_SAME_ACCESS);

        if (game)
            prof_sample(&g_prof[0], game);

        if (render)
            prof_sample(&g_prof[1], render);

        if (GetTickCount() - last >= PROF_PERIOD_MS)
        {
            last = GetTickCount();
            prof_report(&g_prof[0]);
            prof_report(&g_prof[1]);

            /* the render thread is made again on every mode change */
            if (render)
            {
                CloseHandle(render);
                render = NULL;
            }
        }
    }
}

static DWORD WINAPI hang_main(LPVOID unused)
{
    BOOL logged = FALSE;

    for (;;)
    {
        Sleep(1000);

        HWND hwnd = g_ddraw.hwnd;
        DWORD_PTR result;

        if (!hwnd || !IsWindow(hwnd))
            continue;

        if (SendMessageTimeoutA(hwnd, WM_NULL, 0, 0, SMTO_BLOCK, HANG_AFTER_MS, &result))
        {
            if (logged)
                poqhd_log("hang: the game answers again\n");

            logged = FALSE;
            continue;
        }

        if (logged || GetLastError() != ERROR_TIMEOUT)
            continue;

        logged = TRUE;
        poqhd_log("hang: the game window has not answered for %d s\n", HANG_AFTER_MS / 1000);

        DWORD main_tid = GetWindowThreadProcessId(hwnd, NULL);
        hang_log_thread("window", main_tid);

        if (g_ddraw.render.thread)
            hang_log_thread("render", GetThreadId(g_ddraw.render.thread));
    }
}

/* ---- exit: the process still there 5 s after its window was destroyed ---- */

static DWORD WINAPI exit_watch(LPVOID unused)
{
    Sleep(5000);
    poqhd_log("exit: still running 5 s after the window was destroyed, the threads:\n");

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = { sizeof(te) };

    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId())
            hang_log_thread("exit", te.th32ThreadID);

    CloseHandle(snap);
    return 0;
}

void poqhd_exit_watch()
{
    HANDLE t = CreateThread(NULL, 0, exit_watch, NULL, 0, NULL);

    if (t)
        CloseHandle(t);
}

void poqhd_hang_init()
{
    HANDLE t = CreateThread(NULL, 0, hang_main, NULL, 0, NULL);

    if (t)
    {
        SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(t);
    }

    t = CreateThread(NULL, 0, prof_main, NULL, 0, NULL);

    if (t)
    {
        SetThreadPriority(t, THREAD_PRIORITY_TIME_CRITICAL);
        CloseHandle(t);
    }
}

#endif
