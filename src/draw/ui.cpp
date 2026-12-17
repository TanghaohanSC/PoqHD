/*
 * The UI at its own size over the world (docs/architecture.md, 7).
 *
 * The game paints its UI into the screen buffer with the world: every
 * top-level window (a CDialogBox in CUIWinManager's z-order list) paints
 * itself into its own buffer and copies that onto the screen; a translucent
 * window (CChooseDialog: the dialogue's options) first copies the screen under
 * it into a scratch buffer, darkens it there and pastes it back; tooltips
 * (CToolTipManager's, the NPC speech box among them) and the cursor with a
 * dragged item (XMOUSE) draw straight into the screen after the windows.
 *
 * All of it is left as it is. While a window, a tooltip or the cursor is
 * painted, the operations into the screen take its route (ops.hpp), so the
 * GPU draws them at present onto the frame, at the UI size around an anchor
 * by the third of the screen the window rests in (left, centre, right; top,
 * middle, bottom: windows in one region keep their arrangement). A window's
 * scratch darkening is routed with the window, where it shows; the paste back
 * is not drawn. A hover tooltip of a scaled window is shown by the real mouse
 * at that window's scale; the cursor at the real mouse. A point over a scaled
 * window is mapped back into the window's own rectangle before the game reads
 * it. Full-screen windows are not routed.
 */
#include "follow.hpp"
#include "draw.hpp"
#include "gfx3d.hpp"

#include <algorithm>
#include <cstring>

#define TC __attribute__((thiscall))

namespace draw::ui
{

namespace
{

/* POQ.exe build 8087562 */
constexpr DWORD rva_mgr_instance = 0x555B5C;        /* CUIWinManager* */
constexpr DWORD rva_mgr_paint = 0x1855A0;           /* CUIWinManager::Paint(device, pass), ret 8 */
constexpr DWORD rva_device_paint_slot = 0x1FF670;   /* CGfxRenderDevice vtable + 28h: Paint(dst, x, y, w, h, sx, sy, flags, clip) */
constexpr DWORD rva_device_paint_thunk = 0x7E41;
constexpr DWORD rva_tips_paint_slot = 0x2006A4;     /* CToolTipManager vtable + 0Ch: Paint(device, pass), ret 8 */
constexpr DWORD rva_tips_paint_thunk = 0x4831;
constexpr DWORD rva_dlg_isshow = 0x7072;
constexpr DWORD rva_dlg_style = 0x2E00;
constexpr DWORD rva_xmouse_thunk = 0x65EB;          /* XMOUSE::Paint(DBUF* dst), ret 4 */
constexpr DWORD rva_xmouse = 0xA05E0;
constexpr DWORD rva_invalidate_thunk = 0x4381;     /* CUIObject::Invalidate(const GRECT*, BOOL), ret 8 */
constexpr DWORD rva_invalidate = 0x181590;

/* the windows' Paint(device, pass) (vtable + D8h): CDialogBox's, and the two that override it */
constexpr struct
{
    DWORD thunk, target;
} dlg_paint_at[] = {
    { 0x426E, 0x189F00 },   /* CDialogBox */
    { 0x8611, 0x165A40 },   /* CChooseDialog: its background darkened first */
    { 0x40CA, 0x103840 },   /* CTalkDialog */
};

/* CDialogBox */
constexpr int dlg_x = 0x114, dlg_y = 0x118, dlg_w = 0x11C, dlg_h = 0x120;
constexpr int dlg_shown = 0x170;
constexpr int dlg_rest_x = 0x174, dlg_rest_y = 0x178;   /* where it rests (it slides in from there) */
constexpr int dlg_device = 0x18C;
constexpr int dev_dbuf = 0x04;                          /* CGfxRenderDevice: its DBUF */

/* CToolTipManager: its tooltips (a list: +0 next, +8 the tooltip); a tooltip's Paint(device, pass) at vtable + D4h */
constexpr int tips_list = 0x20;
constexpr int tips_device = 0x18;     /* its scratch (screen size): what is under a tooltip darkened in it */
constexpr int tip_paint = 0xD4;

constexpr int max_windows = 32;
constexpr int max_scratch = 8;
constexpr Route route_drop = 255;   /* never in a frame's list: not drawn */
constexpr int hover_near = 48;      /* how near the mapped mouse a tooltip is the hover's */

using MgrPaint = int(TC*)(BYTE* self, BYTE* dev, int pass);
using DevPaint = int(TC*)(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip);
using TipPaint = int(TC*)(BYTE* self, BYTE* dev, int pass);
using XmousePaint = int(TC*)(BYTE* self, BYTE* dst);
using DlgGet = int(TC*)(BYTE* self);
using Invalidate = void(TC*)(BYTE* self, const void* rect, BOOL parent);

BYTE* g_base;
bool g_on;
MgrPaint g_mgr_paint;
DevPaint g_device_paint;
TipPaint g_tips_paint;
XmousePaint g_xmouse_paint;
MgrPaint g_dlg_paint[3];
DlgGet g_isshow, g_style;
Invalidate g_invalidate;

/* where a piece of UI is shown: p -> p x k + o */
struct Place
{
    float k = 1, ox = 0, oy = 0;
};

struct Window
{
    BYTE* dlg;
    Route route;
    int x, y, w, h;
    Place at;
};

/* the frame being painted (game thread) */
struct Frame
{
    Window win[max_windows];
    int n;
    Buf screen;                 /* the screen's GPU buffer */
    BYTE* screen_dev;
    bool in_mgr;
    int cur = -1;               /* the window being painted */

    struct
    {
        BYTE* dev;
        Buf buf;
    } scratch[max_scratch];
    int scratch_n;

    Layer over[max_layers];
    int over_n;
    int next_route = 1;
};

Frame g_f;

/* for the mouse (any thread) */
SRWLOCK g_lock = SRWLOCK_INIT;
Window g_hit[max_windows];
int g_hit_n;

struct
{
    bool on;                    /* over a scaled window */
    float rx, ry;               /* where the mouse really is */
    int mx, my;                 /* where the game is told it is */
    float k;                    /* the window's scale */
} g_hover;

int screen_w()
{
    return static_cast<int>(g_ddraw.width);
}

int screen_h()
{
    return static_cast<int>(g_ddraw.height);
}

/* the UI windows' scale: in a game the UI size's at the in-game resolution; in the menus (a page) the same at its height */
float scale_now()
{
    return g_poqhd.menu ? poqhd_ui_scale_for(g_poqhd.ui_size, screen_h()) : g_poqhd.ui_scale;
}

/* in a game at the in-game resolution, and in the menus */
bool active()
{
    return g_on && scale_now() > 1.0f &&
        (g_poqhd.menu || (screen_w() == g_poqhd.width && screen_h() == g_poqhd.height));
}

Route route_new()
{
    return g_f.next_route < route_drop ? static_cast<Route>(g_f.next_route++) : 0;
}

void over_add(Route r, Place p)
{
    if (r && g_f.over_n < max_layers)
        g_f.over[g_f.over_n++] = { r, {}, p.k, p.ox, p.oy };
}

/*
 * A rectangle w x h shown at the UI size: around the screen's edge or
 * centre in each direction, by the third its resting place (rx, ry) is in; as
 * large as fits if larger than the screen; its resting place kept on screen.
 * The transform is fixed by the resting place, so a sliding window moves on.
 */
Place anchor(int w, int h, int rx, int ry)
{
    float sw = static_cast<float>(screen_w()), sh = static_cast<float>(screen_h());
    float cx = rx + w / 2.0f, cy = ry + h / 2.0f;
    float ax = cx < sw / 3 ? 0 : cx > sw * 2 / 3 ? sw : sw / 2;
    float ay = cy < sh / 3 ? 0 : cy > sh * 2 / 3 ? sh : sh / 2;
    float k = scale_now();

    if (w > 0 && h > 0)
        k = std::max(1.0f, std::min({ k, sw / w, sh / h }));

    float px = ax + (rx - ax) * k, py = ay + (ry - ay) * k, dw = w * k, dh = h * k;
    float shift_x = 0, shift_y = 0;

    if (px + dw > sw)
        shift_x = sw - dw - px;

    if (py + dh > sh)
        shift_y = sh - dh - py;

    if (px + shift_x < 0)
        shift_x = -px;

    if (py + shift_y < 0)
        shift_y = -py;

    return { k, ax * (1 - k) + shift_x, ay * (1 - k) + shift_y };
}

BYTE* dbuf_of(BYTE* dev)
{
    return dev ? *reinterpret_cast<BYTE**>(dev + dev_dbuf) : nullptr;
}

/* the top-level windows open (dlg_shown; hidden ones among them) that have a buffer, bottom first */
template <class F>
void each_window(F f)
{
    BYTE* mgr = *reinterpret_cast<BYTE**>(g_base + rva_mgr_instance);
    BYTE* head = mgr ? *reinterpret_cast<BYTE**>(mgr + 0x1C) : nullptr;

    for (BYTE* node = head ? *reinterpret_cast<BYTE**>(head) : nullptr; node && node != head; node = *reinterpret_cast<BYTE**>(node))
    {
        BYTE* dlg = *reinterpret_cast<BYTE**>(node + 8);

        if (dlg && *reinterpret_cast<BYTE**>(dlg + dlg_device) && *reinterpret_cast<int*>(dlg + dlg_shown) && !f(dlg))
            return;
    }
}

/* a window's buffer: drawn again when asked, as sharp as it is shown (at another scale: drawn again now) */
void hold(BYTE* dlg, float k)
{
    BYTE* dbuf = dbuf_of(*reinterpret_cast<BYTE**>(dlg + dlg_device));

    follow::remade(dbuf);

    if (follow::scale(dbuf, k) && g_invalidate)
        g_invalidate(dlg, nullptr, FALSE);
}

/* the visible top-level windows that are not full screen, bottom first */
void collect()
{
    g_f.n = 0;

    each_window([](BYTE* dlg) {
        int x = *reinterpret_cast<int*>(dlg + dlg_x), y = *reinterpret_cast<int*>(dlg + dlg_y);
        int w = *reinterpret_cast<int*>(dlg + dlg_w), h = *reinterpret_cast<int*>(dlg + dlg_h);

        if (w <= 0 || h <= 0 || (w >= screen_w() * 9 / 10 && h >= screen_h() * 8 / 10) || !g_isshow(dlg) || (g_style(dlg) & 0x200))
        {
            follow::remade(dbuf_of(*reinterpret_cast<BYTE**>(dlg + dlg_device)));
            return true;
        }

        Window& win = g_f.win[g_f.n++];

        win = { dlg, route_new(), x, y, w, h,
            anchor(w, h, *reinterpret_cast<int*>(dlg + dlg_rest_x), *reinterpret_cast<int*>(dlg + dlg_rest_y)) };

        hold(dlg, win.at.k);

        return g_f.n < max_windows;
    });
    AcquireSRWLockExclusive(&g_lock);
    std::memcpy(g_hit, g_f.win, sizeof(Window) * g_f.n);
    g_hit_n = g_f.n;
    ReleaseSRWLockExclusive(&g_lock);
}

int TC mgr_paint(BYTE* self, BYTE* dev, int pass)
{
    if (!dev || !(pass & 2))
        return g_mgr_paint(self, dev, pass);

    if (!active())
    {
        /* the UI at the world's scale */
        each_window([](BYTE* dlg) {
            hold(dlg, 1.0f);
            return true;
        });

        return g_mgr_paint(self, dev, pass);
    }

    g_f.screen_dev = dev;
    g_f.screen = follow::dst_of(dbuf_of(dev));
    g_f.scratch_n = 0;
    g_f.cur = -1;
    collect();
    g_f.in_mgr = true;

    int r = g_mgr_paint(self, dev, pass);

    g_f.in_mgr = false;
    return r;
}

/* a window's paint: what it draws onto the screen goes with it */
int window_paint(MgrPaint orig, BYTE* dlg, BYTE* dev, int pass)
{
    if (!g_f.in_mgr || !(pass & 2) || g_f.cur >= 0 || dev != g_f.screen_dev || !g_f.screen)
        return orig(dlg, dev, pass);

    int i = 0;

    while (i < g_f.n && g_f.win[i].dlg != dlg)
        i++;

    if (i == g_f.n || !g_f.win[i].route)
        return orig(dlg, dev, pass);

    g_f.cur = i;
    route(g_f.screen, g_f.win[i].route);

    int r = orig(dlg, dev, pass);

    route(g_f.screen, 0);

    for (int s = 0; s < g_f.scratch_n; s++)
        route(g_f.scratch[s].buf, 0);

    g_f.scratch_n = 0;
    g_f.cur = -1;
    over_add(g_f.win[i].route, g_f.win[i].at);
    return r;
}

template <int I>
int TC dlg_paint(BYTE* dlg, BYTE* dev, int pass)
{
    return window_paint(g_dlg_paint[I], dlg, dev, pass);
}

/*
 * Within a window's paint: the screen copied into a scratch buffer, the copy
 * carried out on the scratch's GPU buffer (what the window draws from the
 * scratch reads it); what it then does there shown with the window, where its
 * copy came from; and the scratch pasted back (not drawn: the window's route
 * has the darkening).
 */
int TC device_paint(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    if (g_f.cur < 0 || !dst)
        return g_device_paint(self, dst, x, y, w, h, sx, sy, flags, clip);

    if (self == g_f.screen_dev && dst != g_f.screen_dev)
    {
        int r = g_device_paint(self, dst, x, y, w, h, sx, sy, flags, clip);
        Buf b = follow::dst_of(dbuf_of(dst));
        Route rs = b && g_f.scratch_n < max_scratch ? route_new() : 0;

        if (rs)
        {
            const Place& at = g_f.win[g_f.cur].at;

            g_f.scratch[g_f.scratch_n++] = { dst, b };
            route(b, rs);
            over_add(rs, { at.k, (sx - x) * at.k + at.ox, (sy - y) * at.k + at.oy });
        }

        return r;
    }

    if (dst == g_f.screen_dev)
    {
        for (int s = 0; s < g_f.scratch_n; s++)
        {
            if (g_f.scratch[s].dev != self)
                continue;

            route(g_f.screen, route_drop);

            int r = g_device_paint(self, dst, x, y, w, h, sx, sy, flags, clip);

            route(g_f.screen, g_f.win[g_f.cur].route);
            return r;
        }
    }

    return g_device_paint(self, dst, x, y, w, h, sx, sy, flags, clip);
}

/* a tooltip's place: by the third of the screen it is in, or a hover one's by the real mouse */
Place tip_place(Rect16 e)
{
    int x = e.x0, y = e.y0, w = e.x1 - e.x0, h = e.y1 - e.y0;
    float sw = static_cast<float>(screen_w()), sh = static_cast<float>(screen_h());

    AcquireSRWLockShared(&g_lock);
    auto hv = g_hover;
    ReleaseSRWLockShared(&g_lock);

    if (hv.on && hv.mx >= x - hover_near && hv.mx < x + w + hover_near && hv.my >= y - hover_near && hv.my < y + h + hover_near)
    {
        float dx = std::clamp(hv.rx + (x - hv.mx) * hv.k, 0.0f, std::max(0.0f, sw - w * hv.k));
        float dy = std::clamp(hv.ry + (y - hv.my) * hv.k, 0.0f, std::max(0.0f, sh - h * hv.k));

        return { hv.k, dx - x * hv.k, dy - y * hv.k };
    }

    return anchor(w, h, x, y);
}

/* CToolTipManager::Paint, as the game has it, each tooltip on its route */
int TC tips_paint(BYTE* self, BYTE* dev, int pass)
{
    /* made anew for each tooltip */
    follow::remade(dbuf_of(*reinterpret_cast<BYTE**>(self + tips_device)));

    Buf screen = active() && dev ? follow::dst_of(dbuf_of(dev)) : 0;

    if (!screen)
        return g_tips_paint(self, dev, pass);

    for (BYTE* node = *reinterpret_cast<BYTE**>(self + tips_list); node;)
    {
        BYTE* tip = *reinterpret_cast<BYTE**>(node + 8);

        node = *reinterpret_cast<BYTE**>(node);

        if (!tip)
            continue;

        Route r = route_new();

        route(screen, r);
        reinterpret_cast<TipPaint>((*reinterpret_cast<void***>(tip))[tip_paint / 4])(tip, dev, pass);
        route(screen, 0);

        if (Rect16 e = r ? route_extent(r) : Rect16{}; !e.empty())
            over_add(r, tip_place(e));
    }

    return 1;
}

/* the cursor (with an item dragged), drawn where the game is told the mouse is: shown where it is, at the UI size */
int TC xmouse_paint(BYTE* self, BYTE* dst)
{
    Buf screen = active() && dst ? follow::dst_of(dst) : 0;
    Route r = screen ? route_new() : 0;

    if (!r)
        return g_xmouse_paint(self, dst);

    route(screen, r);

    int ret = g_xmouse_paint(self, dst);

    route(screen, 0);

    AcquireSRWLockShared(&g_lock);
    auto hv = g_hover;
    ReleaseSRWLockShared(&g_lock);

    float k = scale_now();

    if (!route_extent(r).empty())
        over_add(r, { k, hv.rx - hv.mx * k, hv.ry - hv.my * k });

    return ret;
}

}

/* every window drawn again at its next paint, a hidden one when shown (the game has no such call: each window's Invalidate) */
void repaint()
{
    if (g_invalidate)
        each_window([](BYTE* dlg) {
            g_invalidate(dlg, nullptr, FALSE);
            return true;
        });
}

/* the frame's list of routes (OpPresent's over), and a new frame begun (game thread) */
Blob frame()
{
    Blob b = 0;

    if (g_f.over_n)
    {
        if (auto* o = static_cast<Over*>(blob_new(sizeof(int) + sizeof(Layer) * g_f.over_n, &b)))
        {
            o->n = g_f.over_n;
            std::memcpy(o->layer, g_f.over, sizeof(Layer) * g_f.over_n);
        }
    }

    g_f.over_n = 0;
    g_f.next_route = 1;
    routes_clear();
    return b;
}

void init()
{
    g_base = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));

    BYTE* paint = g_base + rva_mgr_paint;
    static const BYTE prologue[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08 };
    bool ok = std::memcmp(paint, prologue, 6) == 0 &&
        *reinterpret_cast<void**>(g_base + rva_device_paint_slot) == g_base + rva_device_paint_thunk &&
        *reinterpret_cast<void**>(g_base + rva_tips_paint_slot) == g_base + rva_tips_paint_thunk &&
        poqhd_jump_target(g_base + rva_xmouse_thunk) == g_base + rva_xmouse;

    for (const auto& d : dlg_paint_at)
        ok = ok && poqhd_jump_target(g_base + d.thunk) == g_base + d.target;

    if (!ok)
    {
        poqhd_log("ui: POQ.exe not as expected, the UI is not shown at its own size\n");
        return;
    }

    if (poqhd_jump_target(g_base + rva_invalidate_thunk) == g_base + rva_invalidate)
        g_invalidate = reinterpret_cast<Invalidate>(g_base + rva_invalidate_thunk);

    g_isshow = reinterpret_cast<DlgGet>(g_base + rva_dlg_isshow);
    g_style = reinterpret_cast<DlgGet>(g_base + rva_dlg_style);
    g_mgr_paint = reinterpret_cast<MgrPaint>(poqhd_patch_detour(paint, prologue, 6, reinterpret_cast<void*>(mgr_paint)));

    if (!g_mgr_paint)
        return;

    g_device_paint = reinterpret_cast<DevPaint>(poqhd_patch_ptr(g_base + rva_device_paint_slot, reinterpret_cast<void*>(device_paint)));
    g_tips_paint = reinterpret_cast<TipPaint>(poqhd_patch_ptr(g_base + rva_tips_paint_slot, reinterpret_cast<void*>(tips_paint)));
    g_xmouse_paint = reinterpret_cast<XmousePaint>(poqhd_patch_rel32(g_base + rva_xmouse_thunk, reinterpret_cast<void*>(xmouse_paint)));

    void* hook[] = { reinterpret_cast<void*>(dlg_paint<0>), reinterpret_cast<void*>(dlg_paint<1>), reinterpret_cast<void*>(dlg_paint<2>) };

    for (int i = 0; i < 3; i++)
        g_dlg_paint[i] = reinterpret_cast<MgrPaint>(poqhd_patch_rel32(g_base + dlg_paint_at[i].thunk, hook[i]));

    g_on = true;
    poqhd_log("ui: shown at its own size (%.2f in a game)\n", g_poqhd.ui_scale);
}

}

extern "C" float poqhd_ui_scale_now()
{
    return draw::ui::scale_now();
}

/* a point of the game's screen (the mouse): over a scaled window, where it is in the window's own rectangle */
extern "C" void poqhd_ui_map_mouse(int* x, int* y)
{
    using namespace draw::ui;

    AcquireSRWLockExclusive(&g_lock);
    g_hover = { false, static_cast<float>(*x), static_cast<float>(*y), *x, *y, 1 };

    for (int i = active() ? g_hit_n - 1 : -1; i >= 0; i--)
    {
        const Window& w = g_hit[i];
        float dx = w.x * w.at.k + w.at.ox, dy = w.y * w.at.k + w.at.oy;

        if (*x < dx || *x >= dx + w.w * w.at.k || *y < dy || *y >= dy + w.h * w.at.k)
            continue;

        g_hover.on = w.at.k != 1.0f;
        g_hover.k = w.at.k;
        *x = std::clamp(w.x + static_cast<int>((*x - dx) / w.at.k), w.x, w.x + w.w - 1);
        *y = std::clamp(w.y + static_cast<int>((*y - dy) / w.at.k), w.y, w.y + w.h - 1);
        g_hover.mx = *x;
        g_hover.my = *y;
        break;
    }

    ReleaseSRWLockExclusive(&g_lock);
}
