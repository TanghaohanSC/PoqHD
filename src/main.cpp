/*
 * PoqHD, the ddraw.dll of 秦殇 (Prince of Qin, Steam build 8087562): loaded
 * with POQ.exe. What is needed from the start is done here, the rest once the
 * game asks for DirectDraw (src/game/game.cpp).
 */
#include "base/config.hpp"
#include "base/log.hpp"
#include "video/video.hpp"
#include "window/hooks.hpp"

#include <windows.h>
#include <timeapi.h>

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void*)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(instance);

        /* the real pixels; the window is laid out by window.cpp */
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

        /* the game paces itself with Sleep */
        timeBeginPeriod(1);
        SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);

        config_locate();
        config_load();
        log_open(g_config.game / L"poqhd.log");
        hooks::init();
        video::init();
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        dev_log("exit: ddraw.dll detached");
    }

    return TRUE;
}
