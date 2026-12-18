#include "game/typing.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "draw/draw.hpp"
#include "window/window.hpp"

#include <imm.h>

#include <algorithm>
#include <iterator>

namespace typing
{

namespace
{

/* POQ.exe (build 8087562) */
constexpr DWORD focus_at = 0x555B54;            /* the window of the UI that has the keyboard (CUIObject::SetFocus, 0x183200) */
constexpr DWORD focus_control = 0x1415;         /* CUIObject: the control in it that has, null: none (the UI's keys go to it, 0x19DB60) */
constexpr DWORD focus_control_at = 0x180FC0;
constexpr DWORD edit_vtable = 0x1FFA08;         /* CEditBox: every text of the UI, most only shown */
constexpr DWORD combo_vtable = 0x2007DC;        /* CCombo: an edit box with a list */
constexpr DWORD edit_char_thunk = 0x31A7;       /* CEditBox::OnChar, its slot and where it is */
constexpr DWORD edit_char = 0x18D710;
constexpr int char_slot = 0xB8;
constexpr DWORD is_shown = 0x7072;              /* CUIObject: shown, with all it is in */
constexpr DWORD is_shown_at = 0xFB080;

/* CUIObject */
constexpr int object_style = 0x04, object_parent = 0x0C;
constexpr int object_x = 0x114, object_y = 0x118, object_w = 0x11C, object_h = 0x120;

/* an edit box's styles that take no text of an input method: only shown, off, digits, a password */
constexpr DWORD style_no_text = 0x1000 | 0x10000 | 0x80000 | 0x100000;

using Shown = int __thiscall(BYTE* self);
using Control = BYTE* __thiscall(BYTE* self);

bool g_known;
HWND g_hwnd;                    /* the window the input method was last set for */
bool g_on;
RECT g_box;                     /* where its window was last placed by (the window's client area) */

/* the edit box that takes text now; null: none */
BYTE* box()
{
    BYTE* window = at<BYTE*>(exe, focus_at);
    BYTE* control = window ? exe_function<Control>(focus_control)(window) : nullptr;

    if (!control || (at<BYTE*>(control) != exe + edit_vtable && at<BYTE*>(control) != exe + combo_vtable))
        return nullptr;

    bool takes = !(at<DWORD>(control, object_style) & style_no_text) && exe_function<Shown>(is_shown)(control);

    return takes ? control : nullptr;
}

/* an edit box in the window's client area */
RECT place_of(BYTE* edit)
{
    POINT p = {};
    BYTE* top = edit;

    for (BYTE* o = edit; o; o = at<BYTE*>(o, object_parent))
    {
        p.x += at<int>(o, object_x);
        p.y += at<int>(o, object_y);
        top = o;
    }

    /* its corners on the game's screen, as its window is shown there; then on the real one */
    POINT from = window::game_to_screen(draw::ui::point_shown(top, p));
    POINT to = window::game_to_screen(draw::ui::point_shown(top, { p.x + at<int>(edit, object_w), p.y + at<int>(edit, object_h) }));

    ScreenToClient(g_hwnd, &from);
    ScreenToClient(g_hwnd, &to);
    return { from.x, from.y, to.x, to.y };
}

/* the input method's window under the box, what is typed as tall as the box's text, what it offers not over it */
void place(const RECT& r)
{
    HIMC context = ImmGetContext(g_hwnd);

    if (!context)
        return;

    COMPOSITIONFORM text = { .dwStyle = CFS_POINT, .ptCurrentPos = { r.left, r.bottom } };
    CANDIDATEFORM offers = { .dwIndex = 0, .dwStyle = CFS_EXCLUDE, .ptCurrentPos = { r.left, r.bottom }, .rcArea = r };
    LOGFONTW font = { .lfHeight = r.top - r.bottom, .lfCharSet = DEFAULT_CHARSET };

    g_config.text_font.copy(font.lfFaceName, std::size(font.lfFaceName) - 1);
    ImmSetCompositionFontW(context, &font);
    ImmSetCompositionWindow(context, &text);
    ImmSetCandidateWindow(context, &offers);
    ImmReleaseContext(g_hwnd, context);
}

}

void follow()
{
    HWND hwnd = window::handle();

    /* (a window's input context is its own thread's to set, and the UI is that thread's) */
    if (!g_known || !hwnd || GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId())
        return;

    BYTE* edit = box();
    bool on = edit != nullptr;

    if (hwnd != g_hwnd || on != g_on)
    {
        /* the window's own input context, or none */
        ImmAssociateContextEx(hwnd, nullptr, on ? IACE_DEFAULT : 0);
        g_hwnd = hwnd;
        g_on = on;
        g_box = {};
    }

    if (!on)
        return;

    if (RECT r = place_of(edit); !EqualRect(&r, &g_box))
    {
        place(r);
        g_box = r;
    }
}

std::string composed(HWND hwnd)
{
    HIMC context = ImmGetContext(hwnd);

    if (!context)
        return {};

    std::wstring text(std::max(ImmGetCompositionStringW(context, GCS_RESULTSTR, nullptr, 0), 0L) / sizeof(wchar_t), 0);

    ImmGetCompositionStringW(context, GCS_RESULTSTR, text.data(), static_cast<DWORD>(text.size() * sizeof(wchar_t)));
    ImmReleaseContext(hwnd, context);
    return encode(text, code_page_gbk);
}

void init()
{
    g_known = at<BYTE*>(exe, edit_vtable + char_slot) == exe + edit_char_thunk && patch::jump_target(exe + edit_char_thunk) == exe + edit_char
        && patch::jump_target(exe + focus_control) == exe + focus_control_at && patch::jump_target(exe + is_shown) == exe + is_shown_at;

    if (!g_known)
        log_line("typing: POQ.exe not as expected, the input method left on as the game has it");
}

}
