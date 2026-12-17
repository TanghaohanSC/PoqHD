#include "game/menus.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/pages.hpp"
#include "game/resolution.hpp"
#include "game/settings.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <format>
#include <ranges>

namespace menus
{

namespace
{

/* ---- the mode ---- */

constexpr DWORD screen = 0x226178;                      /* the game's screen: +4 the mode it is in */
constexpr DWORD set_mode[] = { 0x48D20, 0x4A7A0 };      /* its mode switch: to a mode, full screen or window */
constexpr DWORD create_dialog = 0xFE7A0;
constexpr DWORD credits_rect = 0x246030;
constexpr BYTE prologue[] = { 0x55, 0x8B, 0xEC, 0x6A, 0xFF };   /* push ebp; mov ebp, esp; push -1 */

constexpr Size page_size = resolution::menu_size, original_size = { 800, 600 };

using SetMode = int __thiscall(BYTE* self, int mode, int force);

std::atomic<bool> g_shown = true;
template <int I> SetMode* g_set_mode;

template <int I> int __thiscall mode_set(BYTE* self, int mode, int force)
{
    int result = g_set_mode<I>(self, mode, force);
    int now = at<int>(self, 4);
    bool menu = now < 6 || now > 8;         /* a game's: 显示模式 + 6 */

    if (g_shown.exchange(menu) != menu)
        log_line("menus: mode {}, {}", now, menu ? "menus" : "in game");

    return result;
}

/* ---- a dialog made ---- */

using CreateDialog = int __cdecl(const char* name, void** out, void* parent, int, int);

CreateDialog* g_create_dialog;
thread_local int g_creating;

int __cdecl dialog_created(const char* name, void** out, void* parent, int a, int b)
{
    dev_log("menus: dialog {}", name ? utf8(decode(name, code_page_gbk)) : "?");
    g_creating++;

    int result = g_create_dialog(name, out, parent, a, b);

    g_creating--;
    return result;
}

/* ---- the layout ---- */

/* a line of a dialog's section: name=kind,x,y,w,h,... */
struct Control
{
    std::string_view name;
    int kind, x, y, w, h;
    std::string_view rest;          /* from the comma after them */

    std::string line() const { return std::format("{}={},{},{},{},{}{}", name, kind, x, y, w, h, rest); }
};

std::optional<Control> control_of(std::string_view line)
{
    const size_t equals = line.find('=');

    if (equals == line.npos)
        return std::nullopt;

    Control c = { .name = line.substr(0, equals), .rest = line.substr(equals) };

    for (int* field : { &c.kind, &c.x, &c.y, &c.w, &c.h })
    {
        /* past the = or the comma */
        if (c.rest.empty())
            return std::nullopt;

        c.rest.remove_prefix(1);

        const size_t end = std::min(c.rest.find(','), c.rest.size());

        /* (an empty field is 0) */
        std::from_chars(c.rest.data(), c.rest.data() + end, *field);
        c.rest.remove_prefix(end);
    }

    return c;
}

/* where a control goes on the page */
void place(Control& c, const Page& page)
{
    const auto block = std::ranges::find_if(page.blocks, [&](const Block& b) { return c.x >= b.x0 && c.x < b.x1 && c.y >= b.y0 && c.y < b.y1; });

    /* in no block: where it was on the page in the middle */
    const bool found = block != page.blocks.end();

    c.x += found ? block->dx : (page_size.w - original_size.w) / 2;
    c.y += found ? block->dy : (page_size.h - original_size.h) / 2;
}

/* the settings panel's buttons, under PoqHD's section */
void place_in_panel(Control& c)
{
    if (c.y >= settings::panel::section_y)
        c.y += settings::panel::section_rows;
}

const Page* page_of(std::string_view dialog)
{
    const auto page = std::ranges::find_if(pages, [=](const Page& p) { return dialog.starts_with(p.dialog); });

    return page != std::end(pages) ? page : nullptr;
}

/*
 * The credits scroll their text in a rectangle of the page's own coordinates
 * (in POQ.exe, used only by them), over the room's right side: it moves with
 * the room.
 */
void move_credits()
{
    constexpr RECT original = { 515, 64, 719, 538 };
    constexpr Block room = credits[1];
    RECT r = at<RECT>(exe, credits_rect);

    if (!EqualRect(&r, &original))
    {
        log_line("menus: the credits' text area is not as expected, not moved");
        return;
    }

    OffsetRect(&r, room.dx, room.dy);
    patch::write_value(exe + credits_rect, r);
}

bool g_wide;            /* the menus' mode is the page's (init) */
bool g_laid_out;

}

std::optional<std::string> lay_out(std::string_view, std::string_view text)
{
    if (!g_wide)
        return std::nullopt;

    std::string out;
    const Page* page = nullptr;         /* the section's */
    bool panel = false;                 /* it is the settings panel's */
    int laid = 0;

    for (auto range : text | std::views::split('\n'))
    {
        const std::string_view line(range);
        auto control = control_of(line);

        /* a section (the file begins with a stray byte before its first) */
        if (const size_t open = line.find('['); open < 2)
        {
            const std::string_view dialog = line.substr(open + 1);

            page = page_of(dialog);
            panel = dialog.starts_with(settings::dialog);
            laid += page || panel;
        }

        if (!control || (!page && !panel))
        {
            out += line;
        }
        else if (control->name == "Dialog")
        {
            /* (a panel's size is its background's) */
            if (page)
            {
                control->w = page_size.w;
                control->h = page_size.h;
            }

            out += control->line();
        }
        else if (control->name == "m_pBackGround")
        {
            out += line;

            if (panel)
                for (const std::string& ours : settings::controls())
                    out += '\n' + gbk_of(ours) + '\r';
        }
        else if (page)
        {
            place(*control, *page);
            out += control->line();
        }
        else if (auto ours = settings::replacement(control->name))
        {
            out += gbk_of(*ours) + '\r';
        }
        else
        {
            place_in_panel(*control);
            out += control->line();
        }

        out += '\n';
    }

    /* (the text's end is no line end) */
    out.pop_back();
    log_line("menus: {} dialogs laid out for {}x{}", laid, page_size.w, page_size.h);

    if (!g_laid_out)
        move_credits();

    g_laid_out = true;
    return out;
}

bool shown()
{
    return g_shown;
}

void remake_picture()
{
    BYTE* self = exe + screen;

    if (g_set_mode<0> && !shown())
        mode_set<0>(self, at<int>(self, 4), 1);
}

bool laid_out()
{
    return g_laid_out;
}

bool creating_dialog()
{
    return g_creating > 0;
}

void init()
{
    g_wide = true;
    g_set_mode<0> = patch::detour(exe + set_mode[0], prologue, mode_set<0>);
    g_set_mode<1> = patch::detour(exe + set_mode[1], prologue, mode_set<1>);
    g_create_dialog = patch::detour(exe + create_dialog, prologue, dialog_created);
    settings::init();

    if (!g_set_mode<0> || !g_set_mode<1> || !g_create_dialog)
        log_line("menus: not as expected, which are shown is not known");
}

}
