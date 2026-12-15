/*
 * PoqHD memory log: a 32-bit game, everything has to fit in its 2 GB (4 GB once
 * poqhd_laa.c has set the flag) of address space. Once a minute the log gets the committed memory,
 * the address space in use and the largest free block (big allocations such
 * as surfaces fail when it gets small, long before the 2 GB are used up), to
 * see over a long session whether anything keeps growing.
 */
#include <windows.h>
#include "core.h"
#include "poqhd.h"

/* psapi.h is not in this SDK: PROCESS_MEMORY_COUNTERS_EX */
typedef struct
{
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivateUsage;
} MEMCOUNTERS;

BOOL WINAPI K32GetProcessMemoryInfo(HANDLE, MEMCOUNTERS*, DWORD);

static DWORD WINAPI memlog_thread(LPVOID param)
{
    DWORD start = GetTickCount();
    SIZE_T first_private = 0, peak_private = 0;

    for (;;)
    {
        MEMCOUNTERS pmc;
        memset(&pmc, 0, sizeof(pmc));
        pmc.cb = sizeof(pmc);
        K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));

        /* walk the address space: used, free, largest free block */
        SIZE_T used = 0, free_total = 0, largest = 0;
        MEMORY_BASIC_INFORMATION mbi;
        BYTE* p = NULL;

        while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi))
        {
            if (mbi.State == MEM_FREE)
            {
                free_total += mbi.RegionSize;

                if (mbi.RegionSize > largest)
                    largest = mbi.RegionSize;
            }
            else
            {
                used += mbi.RegionSize;
            }

            BYTE* next = (BYTE*)mbi.BaseAddress + mbi.RegionSize;

            if (next <= p)
                break;

            p = next;
        }

        if (!first_private)
            first_private = pmc.PrivateUsage;

        if (pmc.PrivateUsage > peak_private)
            peak_private = pmc.PrivateUsage;

        poqhd_log("memory: %u min, private %u MB (start %u, peak %u), address space used %u MB, free %u MB, largest free block %u MB%s\n",
            (unsigned)((GetTickCount() - start) / 60000),
            (unsigned)(pmc.PrivateUsage >> 20), (unsigned)(first_private >> 20), (unsigned)(peak_private >> 20),
            (unsigned)(used >> 20), (unsigned)(free_total >> 20), (unsigned)(largest >> 20),
            largest < (64 << 20) ? "  <- low" : "");

        Sleep(60000);
    }

    return 0;
}

void poqhd_memlog_init()
{
    HANDLE thread = CreateThread(NULL, 0, memlog_thread, NULL, 0, NULL);

    if (thread)
    {
        SetThreadPriority(thread, THREAD_PRIORITY_LOWEST);
        CloseHandle(thread);
    }
}
