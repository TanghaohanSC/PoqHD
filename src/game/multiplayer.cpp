#include "game/multiplayer.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"

#include <commctrl.h>

namespace multiplayer
{

namespace
{

using CreateDialogs = BYTE __cdecl(HWND main);
CreateDialogs* g_create_dialogs;

char __cdecl activated()
{
    log_line("multiplayer: closed (the publisher's service is gone), not asked");
    return 0;
}

/* the animation control within a window */
BOOL CALLBACK close_animation(HWND child, LPARAM found)
{
    wchar_t name[32];

    if (!GetClassNameW(child, name, ARRAYSIZE(name)) || lstrcmpiW(name, ANIMATE_CLASSW) != 0)
        return TRUE;

    SendMessageW(child, ACM_OPENW, 0, 0);
    *reinterpret_cast<bool*>(found) = true;
    return FALSE;
}

BOOL CALLBACK close_animations(HWND window, LPARAM found)
{
    EnumChildWindows(window, close_animation, found);
    return !*reinterpret_cast<bool*>(found);
}

BYTE __cdecl create_dialogs(HWND main)
{
    BYTE result = g_create_dialogs(main);
    bool found = false;

    EnumThreadWindows(GetCurrentThreadId(), close_animations, reinterpret_cast<LPARAM>(&found));

    if (!found)
        log_line("multiplayer: its animation was not found");

    return result;
}

}

void init()
{
    HMODULE game = reinterpret_cast<HMODULE>(exe);

    if (patch::import(game, "UIWndEx.dll", MAKEINTRESOURCEA(7), activated))
        g_create_dialogs = patch::import(game, "UIWndEx.dll", MAKEINTRESOURCEA(1), create_dialogs);
    else
        log_line("multiplayer: not as expected, left as the game's");
}

}
