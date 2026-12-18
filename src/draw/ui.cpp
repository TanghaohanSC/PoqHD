/*
 * The UI at its own size over the world (docs/architecture.md, 7).
 *
 * The game paints its UI into the screen buffer with the world: every
 * top-level window (a CDialogBox in CUIWinManager's z-order list) paints
 * itself into its own buffer and copies that onto the screen; tooltips
 * (CToolTipManager's, the NPC speech box among them) and the cursor with a
 * dragged item (XMOUSE) draw straight into the screen after the windows. What
 * is translucent (CChooseDialog, the dialogue's options; a tooltip) first
 * copies the screen under it into a scratch buffer, darkens it there and
 * pastes it back.
 *
 * All of it is left as it is. While a window, a tooltip or the cursor is
 * painted, the operations into the screen take its route (ops.hpp), so the
 * GPU draws them at present onto the frame, at the UI size around an anchor
 * by the third of the screen the window rests in (left, centre, right; top,
 * middle, bottom: windows in one region keep their arrangement). The
 * darkening has a route of its own right under the piece's: it darkens the
 * frame, whatever is there, and the copy and the paste back are not drawn. A
 * hover tooltip of a scaled window is shown by the real mouse
 * at that window's scale; the cursor at the real mouse. A point over a scaled
 * window is mapped back into the window's own rectangle before the game reads
 * it. Full-screen windows are not routed.
 *
 * A window that slides in begins just off the screen, the game's: shown
 * larger around an anchor that is not the edge it comes from, that is far off
 * the screen shown, and for a while nothing is seen (the character's window,
 * which rests left of the middle: eleven frames at 1.5). It begins just off
 * the screen as shown.
 */
#include "draw/draw.hpp"
#include "draw/follow.hpp"
#include "draw/gfx3d.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "game/menus.hpp"
#include "game/resolution.hpp"
#include "window/window.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <optional>
#include <vector>

namespace draw::ui
{

namespace
{

/* POQ.exe (build 8087562) */
constexpr DWORD manager_at = 0x555B5C;              /* CUIWinManager* */
constexpr DWORD manager_paint = 0x1855A0;           /* CUIWinManager::Paint(device, pass) */
constexpr DWORD device_paint_slot = 0x1FF670;       /* CGfxRenderDevice vtable + 28h */
constexpr DWORD device_paint_thunk = 0x7E41;
constexpr DWORD tips_paint_slot = 0x2006A4;         /* CToolTipManager vtable + 0Ch: Paint(device, pass) */
constexpr DWORD tips_paint_thunk = 0x4831;
constexpr DWORD dialog_is_shown = 0x7072;
constexpr DWORD dialog_style = 0x2E00;
constexpr DWORD cursor_thunk = 0x65EB;              /* XMOUSE::Paint(dst) */
constexpr DWORD cursor_target = 0xA05E0;
constexpr int cursor_under = 0x40, cursor_which = 0x48;     /* XMOUSE: two DBUFs for what is under it, the one in use */
constexpr DWORD invalidate_thunk = 0x4381;          /* CUIObject::Invalidate(const GRECT*, BOOL) */
constexpr DWORD invalidate_target = 0x181590;
constexpr DWORD animate_thunk = 0x6A1E;             /* CDialogBox: (step, how) it begins to slide or to zoom, in or out */
constexpr DWORD animate_target = 0x1805B0;

/* the windows' Paint(device, pass) (vtable + D8h): CDialogBox's, and the two that override it */
constexpr struct
{
    DWORD thunk, target;
} window_paint_at[] = {
    { 0x426E, 0x189F00 },   /* CDialogBox */
    { 0x8611, 0x165A40 },   /* CChooseDialog: its background darkened first */
    { 0x40CA, 0x103840 },   /* CTalkDialog */
};

/* CUIWinManager: the windows' list, of nodes: +0 next, +8 the window */
constexpr int manager_list = 0x1C;

/* CDialogBox */
constexpr int dialog_x = 0x114, dialog_y = 0x118, dialog_w = 0x11C, dialog_h = 0x120;
constexpr int dialog_open = 0x170;
constexpr int dialog_rest_x = 0x174, dialog_rest_y = 0x178;     /* where it rests (it slides in from there) */
constexpr int dialog_device = 0x18C;
constexpr int device_dbuf = 0x04;       /* CGfxRenderDevice: its DBUF */
constexpr int style_bare = 0x200;       /* it has no buffer of its own to show */

/* how a window is animated: it slides (not: it zooms) from an edge of the screen, in or, with closes, out to it */
constexpr DWORD slides = 0x40000, closes = 0x10000, at_once = 0x80000;
constexpr DWORD from_left = 1, from_right = 2, from_top = 4, from_bottom = 8;

/* CToolTipManager: its tooltips, a list as the windows', its first node here */
constexpr int tips_list = 0x20;
constexpr int tips_device = 0x18;       /* its scratch (screen size): what is under a tooltip darkened in it */
constexpr int tip_paint = 0xD4 / 4;     /* a tooltip's Paint(device, pass), its slot */

constexpr Route route_drop = 255;       /* never in a frame's list: not drawn */
constexpr int hover_near = 48;          /* how near the mapped mouse a tooltip is the hover's */

using Paint = int __thiscall(BYTE* self, BYTE* device, int pass);
using DevicePaint = int __thiscall(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip);
using CursorPaint = int __thiscall(BYTE* self, BYTE* dst);
using DialogGet = int __thiscall(BYTE* self);
using Invalidate = void __thiscall(BYTE* self, const void* rect, BOOL parent);
using Animate = int __thiscall(BYTE* self, int step, DWORD how);

bool g_on;
Paint* g_manager_paint;
Paint* g_tips_paint;
Paint* g_window_paint[std::size(window_paint_at)];
DevicePaint* g_device_paint;
CursorPaint* g_cursor_paint;
Invalidate* g_invalidate;
Animate* g_animate;

/* where a piece of UI is shown: p -> p x k + (ox, oy) */
struct Shown
{
    float k, ox, oy;
};

struct Window
{
    BYTE* dialog;
    Route route;
    Place place;
    Shown shown;
};

/* what is under a piece darkened: in a scratch buffer, whose 0, 0 is the screen's dx, dy */
struct Scratch
{
    BYTE* device;
    Buf buf;
    Route route;
    int dx, dy;
};

/* the frame being painted (game thread) */
struct Frame
{
    std::vector<Window> windows;        /* bottom first */
    BYTE* screen_device;
    Buf screen;                         /* the screen's GPU buffer */
    bool in_manager;
    Route piece;                        /* the window's or tooltip's being painted, 0: none */
    std::vector<Scratch> scratch;       /* its */
    std::vector<Layer> layers;
    int routes = 1;                     /* the next free */
};

Frame g_frame;

/* the mouse: what it is over, where it is (any thread) */
struct Hover
{
    bool on;                /* over a scaled window */
    float x, y;             /* where the mouse really is */
    int game_x, game_y;     /* where the game is told it is */
    float k;                /* the window's scale */
};

std::mutex g_mouse;         /* over both */
std::vector<Window> g_hit;  /* the windows as last shown */
Hover g_hover;

Hover hover()
{
    std::lock_guard lock(g_mouse);
    return g_hover;
}

/* in a game at the in-game resolution, and in the menus */
bool active()
{
    return g_on && scale_now() > 1.0f && (menus::shown() || window::mode() == resolution::in_game().size);
}

/* 0: all taken */
Route route_new()
{
    return g_frame.routes < route_drop ? static_cast<Route>(g_frame.routes++) : 0;
}

void show(Route r, Shown s)
{
    if (r && g_frame.layers.size() < max_layers)
        g_frame.layers.push_back({ r, {}, s.k, s.ox, s.oy });
}

/* a window or a tooltip is painted: what it draws onto the screen goes to route r */
void piece_begins(Route r)
{
    g_frame.piece = r;
    route(g_frame.screen, r);
}

/* where in the screen it has drawn */
Rect16 piece_extent()
{
    Rect16 all = route_extent(g_frame.piece);

    for (const Scratch& s : g_frame.scratch)
        if (Rect16 e = route_extent(s.route); !e.empty())
            all = unite(all, { static_cast<i16>(e.x0 + s.dx), static_cast<i16>(e.y0 + s.dy), static_cast<i16>(e.x1 + s.dx), static_cast<i16>(e.y1 + s.dy) });

    return all;
}

/* it is painted: shown there, over what it darkens */
void piece_ends(Shown at)
{
    Frame& f = g_frame;
    auto [k, ox, oy] = at;

    route(f.screen, 0);

    for (const Scratch& s : f.scratch)
    {
        route(s.buf, 0);
        show(s.route, { k, s.dx * k + ox, s.dy * k + oy });
    }

    show(f.piece, at);
    f.scratch.clear();
    f.piece = 0;
}

/*
 * A rectangle w x h shown at the UI size: around the screen's edge or centre
 * in each direction, by the third its resting place (x, y) is in; as large as
 * fits if larger than the screen; its resting place kept on screen. The
 * transform is fixed by the resting place, so a sliding window moves on.
 */
Shown anchored(Place rest)
{
    auto [sw, sh] = window::mode();
    float k = std::max(1.0f, std::min({ scale_now(), static_cast<float>(sw) / rest.w, static_cast<float>(sh) / rest.h }));

    /* one direction: the offset */
    auto offset = [k](float at, float length, float screen) {
        float middle = at + length / 2;
        float anchor = middle < screen / 3 ? 0 : middle > screen * 2 / 3 ? screen : screen / 2;
        float o = anchor * (1 - k);

        /* within the screen: its end first, then its start */
        return std::max(std::min(o, screen - (at + length) * k), -at * k);
    };

    return { k, offset(rest.x, rest.w, sw), offset(rest.y, rest.h, sh) };
}

BYTE* dbuf_of(BYTE* device)
{
    return device ? at<BYTE*>(device, device_dbuf) : nullptr;
}

/* the top-level windows open (hidden ones among them) that have a buffer, bottom first */
template <class F>
void each_window(F visit)
{
    BYTE* manager = at<BYTE*>(exe, manager_at);
    BYTE* head = manager ? at<BYTE*>(manager, manager_list) : nullptr;

    for (BYTE* node = head ? at<BYTE*>(head) : nullptr; node && node != head; node = at<BYTE*>(node))
    {
        BYTE* dialog = at<BYTE*>(node, 8);

        if (dialog && at<BYTE*>(dialog, dialog_device) && at<int>(dialog, dialog_open))
            visit(dialog);
    }
}

/* a window's buffer: drawn again when asked, as sharp as it is shown (at another scale: drawn again now) */
void hold(BYTE* dialog, float k)
{
    BYTE* dbuf = dbuf_of(at<BYTE*>(dialog, dialog_device));

    follow::remade(dbuf);

    if (follow::scale(dbuf, k) && g_invalidate)
        g_invalidate(dialog, nullptr, FALSE);
}

Place place_of(BYTE* dialog)
{
    return { at<int>(dialog, dialog_x), at<int>(dialog, dialog_y), at<int>(dialog, dialog_w), at<int>(dialog, dialog_h) };
}

/* where it rests, as large as it is */
Place rest_of(BYTE* dialog)
{
    return { at<int>(dialog, dialog_rest_x), at<int>(dialog, dialog_rest_y), at<int>(dialog, dialog_w), at<int>(dialog, dialog_h) };
}

/* a window shown at the UI size: one with a buffer of its own that does not fill the screen */
bool is_layer(BYTE* dialog, Place p)
{
    auto [sw, sh] = window::mode();
    bool whole = p.w >= sw * 9 / 10 && p.h >= sh * 8 / 10;

    return p.w > 0 && p.h > 0 && !whole && !(exe_function<DialogGet>(dialog_style)(dialog) & style_bare);
}

/* the visible top-level windows that are not full screen */
void collect()
{
    auto is_shown = exe_function<DialogGet>(dialog_is_shown);

    g_frame.windows.clear();

    each_window([&](BYTE* dialog) {
        Place p = place_of(dialog);

        if (!is_layer(dialog, p) || !is_shown(dialog))
        {
            follow::remade(dbuf_of(at<BYTE*>(dialog, dialog_device)));
            return;
        }

        Shown shown = anchored(rest_of(dialog));

        g_frame.windows.push_back({ dialog, route_new(), p, shown });
        hold(dialog, shown.k);
    });

    std::lock_guard lock(g_mouse);
    g_hit = g_frame.windows;
}

/*
 * A window begins to slide in: the game has put it just off its screen, at the
 * edge it comes from. Put where it is just off the screen as shown, a whole
 * count of steps from where it rests (the game moves it by the step until it
 * is there or past), and never farther off than the game put it.
 */
int __thiscall window_animates(BYTE* self, int step, DWORD how)
{
    int result = g_animate(self, step, how);
    Place p = place_of(self), rest = rest_of(self);

    if (!result || step <= 0 || (how & (slides | closes | at_once)) != slides || !active() || !is_layer(self, p))
        return result;

    auto [sw, sh] = window::mode();
    auto [k, ox, oy] = anchored(rest);

    /* the place nearest the rest, steps from it, that is not after (not before) the edge */
    auto before = [step](float edge, int rest) { return rest - step * static_cast<int>(std::ceil(std::max(rest - edge, 0.0f) / step)); };
    auto after = [step](float edge, int rest) { return rest + step * static_cast<int>(std::ceil(std::max(edge - rest, 0.0f) / step)); };

    if (how & from_left)
        at<int>(self, dialog_x) = std::max(p.x, before(-ox / k - p.w, rest.x));
    else if (how & from_right)
        at<int>(self, dialog_x) = std::min(p.x, after((sw - ox) / k, rest.x));
    else if (how & from_top)
        at<int>(self, dialog_y) = std::max(p.y, before(-oy / k - p.h, rest.y));
    else if (how & from_bottom)
        at<int>(self, dialog_y) = std::min(p.y, after((sh - oy) / k, rest.y));

    return result;
}

int __thiscall manager_paints(BYTE* self, BYTE* device, int pass)
{
    if (!device || !(pass & 2))
        return g_manager_paint(self, device, pass);

    if (!active())
    {
        /* the UI at the world's scale */
        each_window([](BYTE* dialog) { hold(dialog, 1.0f); });
        return g_manager_paint(self, device, pass);
    }

    g_frame.screen_device = device;
    g_frame.screen = follow::dst_of(dbuf_of(device));
    collect();
    g_frame.in_manager = true;

    int result = g_manager_paint(self, device, pass);

    g_frame.in_manager = false;
    return result;
}

/* a window's paint: what it draws onto the screen goes with it */
template <int I>
int __thiscall window_paints(BYTE* dialog, BYTE* device, int pass)
{
    Frame& f = g_frame;
    auto window = std::ranges::find(f.windows, dialog, &Window::dialog);

    if (!f.in_manager || !(pass & 2) || f.piece || device != f.screen_device || !f.screen || window == f.windows.end() || !window->route)
        return g_window_paint[I](dialog, device, pass);

    piece_begins(window->route);

    int result = g_window_paint[I](dialog, device, pass);

    piece_ends(window->shown);
    return result;
}

/*
 * Within a piece's paint: the screen copied into a scratch buffer (not drawn),
 * what is then done there shown where the copy came from; and the scratch
 * pasted back (not drawn either).
 */
int __thiscall device_paints(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    Frame& f = g_frame;
    auto paint = [&] { return g_device_paint(self, dst, x, y, w, h, sx, sy, flags, clip); };

    if (!f.piece || !dst)
        return paint();

    if (self == f.screen_device && dst != f.screen_device)
    {
        Buf b = follow::dst_of(dbuf_of(dst));
        Route r = b ? route_new() : 0;

        if (!r)
            return paint();

        route(b, route_drop);

        int result = paint();

        route(b, r);
        f.scratch.push_back({ dst, b, r, sx - x, sy - y });
        return result;
    }

    if (dst == f.screen_device && std::ranges::contains(f.scratch, self, &Scratch::device))
    {
        route(f.screen, route_drop);

        int result = paint();

        route(f.screen, f.piece);
        return result;
    }

    return paint();
}

/* where a tooltip is shown: by the third of the screen it is in, or a hover one by the real mouse */
Shown tip_shown(Place p)
{
    auto beside = [](int mouse, int at, int length) { return mouse >= at - hover_near && mouse < at + length + hover_near; };
    Hover m = hover();

    if (!m.on || !beside(m.game_x, p.x, p.w) || !beside(m.game_y, p.y, p.h))
        return anchored(p);

    auto [sw, sh] = window::mode();
    float x = std::clamp(m.x + (p.x - m.game_x) * m.k, 0.0f, std::max(0.0f, sw - p.w * m.k));
    float y = std::clamp(m.y + (p.y - m.game_y) * m.k, 0.0f, std::max(0.0f, sh - p.h * m.k));

    return { m.k, x - p.x * m.k, y - p.y * m.k };
}

/* CToolTipManager::Paint, as the game has it, each tooltip on its route */
int __thiscall tips_paint(BYTE* self, BYTE* device, int pass)
{
    /* made anew for each tooltip */
    follow::remade(dbuf_of(at<BYTE*>(self, tips_device)));

    g_frame.screen_device = device;
    g_frame.screen = active() && device ? follow::dst_of(dbuf_of(device)) : 0;

    if (!g_frame.screen)
        return g_tips_paint(self, device, pass);

    for (BYTE *node = at<BYTE*>(self, tips_list), *next; node; node = next)
    {
        BYTE* tip = at<BYTE*>(node, 8);

        next = at<BYTE*>(node);

        if (!tip)
            continue;

        piece_begins(route_new());
        call_virtual<int>(tip, tip_paint, device, pass);

        Rect16 e = g_frame.piece ? piece_extent() : Rect16{};

        piece_ends(tip_shown({ e.x0, e.y0, e.x1 - e.x0, e.y1 - e.y0 }));
    }

    return 1;
}

/*
 * The cursor (with an item dragged), drawn where the game is told the mouse
 * is: shown where it is, at the UI size. It first keeps what is under it, as
 * for a screen drawn once: nothing reads that (the game has no caller of what
 * would put it back), and it is not carried out.
 */
int __thiscall cursor_paints(BYTE* self, BYTE* dst)
{
    const Buf under = follow::dst_of(at<BYTE*>(self, cursor_under + 4 * at<int>(self, cursor_which)));
    Buf screen = active() && dst ? follow::dst_of(dst) : 0;
    Route r = screen ? route_new() : 0;

    route(under, route_drop);
    route(screen, r);

    int result = g_cursor_paint(self, dst);

    route(screen, 0);
    route(under, 0);

    if (!r)
        return result;

    if (!route_extent(r).empty())
    {
        Hover m = hover();
        float k = scale_now();

        show(r, { k, m.x - m.game_x * k, m.y - m.game_y * k });
    }

    return result;
}

}

/* in a game the UI size's at the in-game resolution; in the menus (a page) the same at its height */
float scale_now()
{
    return menus::shown() ? resolution::ui_scale(resolution::in_game().ui_size, window::mode().h) : resolution::in_game().ui_scale;
}

/* the game has no such call: each window's Invalidate */
void repaint()
{
    if (g_invalidate)
        each_window([](BYTE* dialog) { g_invalidate(dialog, nullptr, FALSE); });
}

Blob frame()
{
    Blob b = nullptr;

    if (!g_frame.layers.empty())
    {
        b = blob_new(sizeof(Over));

        auto* over = reinterpret_cast<Over*>(b);

        over->n = static_cast<int>(g_frame.layers.size());
        std::ranges::copy(g_frame.layers, over->layer);
    }

    g_frame.layers.clear();
    g_frame.routes = 1;
    routes_clear();
    return b;
}

POINT mouse_in_window(POINT p)
{
    bool scaled = active();
    std::lock_guard lock(g_mouse);

    g_hover = { false, static_cast<float>(p.x), static_cast<float>(p.y), p.x, p.y, 1 };

    if (!scaled)
        return p;

    /* where one direction of it is in a window, nothing: beside it */
    auto within = [](int mouse, int at, int length, float k, float o) -> std::optional<int> {
        float from = at * k + o;

        if (mouse < from || mouse >= from + length * k)
            return std::nullopt;

        return std::min(at + static_cast<int>((mouse - from) / k), at + length - 1);
    };

    for (auto w = g_hit.rbegin(); w != g_hit.rend(); ++w)
    {
        auto [k, ox, oy] = w->shown;
        auto x = within(p.x, w->place.x, w->place.w, k, ox), y = within(p.y, w->place.y, w->place.h, k, oy);

        if (!x || !y)
            continue;

        g_hover.on = k != 1.0f;
        g_hover.k = k;
        g_hover.game_x = *x;
        g_hover.game_y = *y;
        return { *x, *y };
    }

    return p;
}

POINT point_shown(const BYTE* window, POINT p)
{
    bool scaled = active();
    std::lock_guard lock(g_mouse);
    auto w = std::ranges::find(g_hit, window, &Window::dialog);

    if (!scaled || w == g_hit.end())
        return p;

    auto [k, ox, oy] = w->shown;

    return { std::lround(p.x * k + ox), std::lround(p.y * k + oy) };
}

void init()
{
    constexpr std::array<BYTE, 6> prologue = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08 };
    auto goes_to = [](DWORD thunk, DWORD target) { return patch::jump_target(exe + thunk) == exe + target; };

    bool expected = at<BYTE*>(exe, device_paint_slot) == exe + device_paint_thunk &&
        at<BYTE*>(exe, tips_paint_slot) == exe + tips_paint_thunk && goes_to(cursor_thunk, cursor_target) &&
        std::ranges::all_of(window_paint_at, [&](const auto& w) { return goes_to(w.thunk, w.target); });

    if (expected)
        g_manager_paint = patch::detour(exe + manager_paint, prologue, manager_paints);

    if (!g_manager_paint)
    {
        log_line("ui: POQ.exe not as expected, the UI is not shown at its own size");
        return;
    }

    if (goes_to(invalidate_thunk, invalidate_target))
        g_invalidate = exe_function<Invalidate>(invalidate_thunk);

    if (goes_to(animate_thunk, animate_target))
        g_animate = patch::rel32(exe + animate_thunk, window_animates);
    else
        log_line("ui: POQ.exe not as expected, a window slides in from where the game puts it");

    g_device_paint = patch::pointer(exe + device_paint_slot, device_paints);
    g_tips_paint = patch::pointer(exe + tips_paint_slot, tips_paint);
    g_cursor_paint = patch::rel32(exe + cursor_thunk, cursor_paints);

    [&]<int... I>(std::integer_sequence<int, I...>) {
        ((g_window_paint[I] = patch::rel32(exe + window_paint_at[I].thunk, window_paints<I>)), ...);
    }(std::make_integer_sequence<int, std::size(window_paint_at)>());

    g_on = true;
    log_line("ui: shown at its own size ({:.2f} in a game)", resolution::in_game().ui_scale);
}

}
