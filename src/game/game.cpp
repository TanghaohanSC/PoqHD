#include "game/game.hpp"

#include "base/build.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "dev/dev.hpp"
#include "draw/draw.hpp"
#include "game/address_space.hpp"
#include "game/camera.hpp"
#include "game/engine.hpp"
#include "game/files.hpp"
#include "game/menus.hpp"
#include "game/multiplayer.hpp"
#include "game/pacing.hpp"
#include "game/resolution.hpp"
#include "game/scripts.hpp"
#include "game/texts.hpp"
#include "game/thumbs.hpp"
#include "game/typing.hpp"
#include "game/weather.hpp"
#include "sound/sound.hpp"

#include <wininet.h>

namespace game
{

namespace
{

/*
 * Some prompts (a save that will be written over) are Windows dialogs made
 * through MFC, 96 DPI pixels on a window that takes the monitor's: tiny on
 * one of a high DPI. Those (not the ones within a window) are made DPI
 * unaware with GDI scaling: Windows scales them, their text still sharp.
 */
using CreateDialogIndirect = HWND WINAPI(HINSTANCE instance, const DLGTEMPLATE* dialog, HWND parent, DLGPROC procedure, LPARAM param);

CreateDialogIndirect* g_create_dialog;

DWORD style_of(const DLGTEMPLATE* dialog)
{
    /* the newer form (DLGTEMPLATEEX) begins with 1, FFFFh; its style is at 0Ch */
    return at<DWORD>(dialog) == 0xFFFF0001 ? at<DWORD>(dialog, 0x0C) : dialog->style;
}

HWND WINAPI create_dialog(HINSTANCE instance, const DLGTEMPLATE* dialog, HWND parent, DLGPROC procedure, LPARAM param)
{
    if (!dialog || style_of(dialog) & WS_CHILD)
        return g_create_dialog(instance, dialog, parent, procedure, param);

    DPI_AWARENESS_CONTEXT before = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED);
    HWND hwnd = g_create_dialog(instance, dialog, parent, procedure, param);

    SetThreadDpiAwarenessContext(before);
    return hwnd;
}

/*
 * The game's crash handler (BugTrap) saves a dump (logs\), then sends it by
 * FTP to a server of the publisher's, with the player's computer and user
 * name in it. InternetOpenA is used only there: without it the dump is kept
 * and nothing is sent.
 */
HINTERNET WINAPI internet_open(const char*, DWORD, const char*, const char*, DWORD)
{
    log_line("game: a crash report was not sent");
    SetLastError(ERROR_ACCESS_DENIED);
    return nullptr;
}

}

void start()
{
    static bool started;

    if (started)
        return;

    started = true;

    /* the in-game picture's size first: the UI's and the window's depend on it */
    const bool known = resolution::init();

    draw::init();
    sound::init();
    camera::init();
    multiplayer::init();
    weather::init();
    pacing::init();

    if (known)
        menus::init();

    thumbs::init();
    typing::init();
    files::init();
    engine::init();
    scripts::init();
    texts::init();
    address_space::init();

    if constexpr (dev_build)
        dev::init();

    if (HMODULE mfc = GetModuleHandleW(L"mfc140.dll"))
        g_create_dialog = patch::import(mfc, "USER32.dll", "CreateDialogIndirectParamA", create_dialog);

    if (!g_create_dialog)
        log_line("game: Windows' prompts are not scaled (not as expected)");

    if (!patch::import(reinterpret_cast<HMODULE>(exe), "WININET.dll", "InternetOpenA", internet_open))
        log_line("game: crash reports can not be kept from being sent (not as expected)");
}

}
