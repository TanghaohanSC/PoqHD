/*
 * PoqHD UI layer: draws the game's UI windows larger than the world.
 *
 * Every top-level window (CDialogBox in CUIWinManager's z-order list) renders
 * itself into its own buffer, which CDialogBox::Paint then blits onto the
 * screen buffer through CGfxRenderDevice::Paint. For windows that are not full
 * screen that blit is suppressed, so the screen buffer only holds the world.
 * After CUIWinManager::Paint the window buffers are snapshotted and the
 * renderer composites them on top of the world, scaled around an anchor
 * picked by which third of the screen the window is in (left/centre/right,
 * top/middle/bottom), so windows in the same region keep their arrangement.
 *
 * Tooltips (CToolTipManager, including the NPC speech box) and the cursor
 * (XMOUSE) are drawn straight into the screen buffer after the windows. What
 * they draw is captured by diffing the buffer around their paint call, undone,
 * and drawn as layers on top as well.
 *
 * Mouse coordinates over a scaled window are mapped back into the window's
 * original rectangle.
 */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "core.h"
#include "poqhd.h"

/* Poq.exe build 8087562, RVAs */
#define RVA_MGR_INSTANCE        0x555B5C    /* CUIWinManager* */
#define RVA_MGR_PAINT           0x1855A0    /* CUIWinManager::Paint(dst, pass), ret 8 */
#define RVA_DEVICE_PAINT_SLOT   0x1FF670    /* CGfxRenderDevice vtable + 28h: Paint(dst, x, y, w, h, sx, sy, flags, clip) */
#define RVA_DEVICE_PAINT_THUNK  0x007E41
#define RVA_DEVICE_STRETCH_SLOT 0x1FF674    /* CGfxRenderDevice vtable + 2Ch: StretchPaint(dst, x, y, w, h, sx, sy, sw, sh, clip), used while a window animates */
#define RVA_DEVICE_STRETCH_THUNK 0x0034EA
#define RVA_TIPS_PAINT_SLOT     0x2006A4    /* CToolTipManager vtable + 0Ch: Paint(dst, pass), ret 8 */
#define RVA_TIPS_PAINT_THUNK    0x004831
#define RVA_DLG_ISSHOW          0x007072
#define RVA_DLG_STYLE           0x002E00
#define RVA_XMOUSE_PAINT_THUNK  0x0065EB    /* XMOUSE::Paint(DBUF* dst), ret 4 */
#define RVA_XMOUSE_PAINT        0x0A05E0

/* CDialogBox */
#define DLG_X           0x114
#define DLG_Y           0x118
#define DLG_W           0x11C
#define DLG_H           0x120
#define DLG_DEVICE      0x18C
/* CGfxRenderDevice -> DBUF; DBUF clip rect (left, top, right, bottom), pitch, pixels */
#define DEV_DBUF        0x04
#define DBUF_CLIP       0x04
#define DBUF_PITCH      0x5C
#define DBUF_HEIGHT     0x60
#define DBUF_PIXELS     0x68

#define MAX_LAYERS      POQHD_MAX_UI_LAYERS
#define MAX_TIPS        8
#define MAX_GLYPHS      2048
#define CURSOR_BOX      256
#define TIP_CELL        16

typedef int(__fastcall* MGRPAINTPROC)(void* self, void* edx, void* dst, int pass);
typedef int(__fastcall* DEVPAINTPROC)(
    void* self, void* edx, void* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip);
typedef int(__fastcall* DEVSTRETCHPROC)(
    void* self, void* edx, void* dst, int x, int y, int w, int h, int sx, int sy, int sw, int sh, void* clip);
typedef int(__fastcall* TIPSPAINTPROC)(void* self, void* edx, BYTE* dst, int pass);
typedef int(__fastcall* XMOUSEPAINTPROC)(void* self, void* edx, BYTE* dst);
typedef int(__fastcall* DLGGETPROC)(void* self, void* edx);
typedef BYTE* (__fastcall* DBUFPREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef int(__fastcall* DBUFUNPREPAREPROC)(BYTE* self, void* edx);

static BYTE* g_base;
static BOOL g_enabled;
static MGRPAINTPROC g_mgr_paint_tramp;
static DEVPAINTPROC g_dev_paint_orig;
static DEVSTRETCHPROC g_dev_stretch_orig;
static TIPSPAINTPROC g_tips_paint_orig;
static XMOUSEPAINTPROC g_xmouse_paint_orig;
static DLGGETPROC g_dlg_isshow;
static DLGGETPROC g_dlg_style;
static CRITICAL_SECTION g_cs;

static POQHD_UI_LAYER g_layers[MAX_LAYERS];
static int g_layer_count;

/* tooltip layers captured during the current CUIWinManager::Paint */
static POQHD_UI_LAYER g_tips[MAX_TIPS];
static int g_tip_count;

/* blits done by tooltips into the screen: their own buffer and its offset on screen */
typedef struct { BYTE* dbuf; int tx, ty; } TIPBLIT;
static TIPBLIT g_tip_blits[16];
static int g_tip_blit_count;
static BOOL g_in_tips;
static BYTE* g_tip_owners[16];
static int g_tip_owner_count;

/* devices whose blit to the screen is suppressed this frame */
static void* g_devices[MAX_LAYERS];
static int g_device_count;

static POQHD_UI_CURSOR g_cursor;
static POQHD_GLYPH g_glyph_buf[MAX_GLYPHS];

/*
 * Translucent window backgrounds: the window manager darkens the screen
 * under a window with DBUF::DeclineByPixelShade at the window's own (unscaled)
 * rectangle. While the windows are painted those calls are caught, attached
 * to the window and drawn by the renderer under the scaled layer instead.
 */
typedef void(__fastcall* DECLINEPROC)(BYTE* self, void* edx, int x, int y, int w, int h);
static DECLINEPROC g_decline_orig;
static BOOL g_in_mgr_paint;
static BYTE* g_paint_dlgs[MAX_LAYERS];
static int g_paint_n;
static RECT g_dims[MAX_LAYERS][8];
static int g_dim_counts[MAX_LAYERS];
static float g_dim_rgb[MAX_LAYERS][3];

/*
 * How the window manager draws a translucent background (seen in the dialogue
 * options window): the screen under the window is copied into a scratch
 * device, darkened there with DeclineByPixelShade and pasted back at the
 * window's unscaled rectangle. The copy names the window, the darkening is
 * measured and recorded for its layer, and the paste back is dropped.
 */
typedef struct
{
    void* dev;          /* scratch device */
    int layer;          /* index into g_paint_dlgs */
    RECT r;             /* the copied area, window coordinates */
} SCRATCH;

static void* g_mgr_dst;
static SCRATCH g_scratch[8];
static int g_scratch_n;/* UI layering only applies at the patched in-game resolution, not in the 800x600 menus */
static BOOL poqhd_ui_active()
{
    return
        g_enabled &&
        g_poqhd.ui_scale > 1.0f &&
        (int)g_ddraw.width == g_poqhd.width &&
        (int)g_ddraw.height == g_poqhd.height;
}

BOOL poqhd_ui_layered()
{
    return poqhd_ui_active();
}

static BYTE* poqhd_dbuf_pixels(BYTE* dbuf)
{
    return ((DBUFPREPAREPROC)(*(void***)dbuf)[0x44 / 4])(dbuf, NULL, NULL);
}

static void poqhd_dbuf_release(BYTE* dbuf)
{
    ((DBUFUNPREPAREPROC)(*(void***)dbuf)[0x48 / 4])(dbuf, NULL);
}

static DWORD poqhd_fnv(DWORD h, const void* data, size_t len)
{
    const BYTE* p = data;

    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * 16777619u;

    return h;
}

static void poqhd_ui_anchor(POQHD_UI_LAYER* l, int sw, int sh)
{
    /*
     * Anchor on the screen edge or centre of the third the window's resting
     * rectangle is in. The transform is fixed by the resting position and
     * applied to the current one, so sliding windows move continuously.
     */
    float cx = l->tx + l->rw / 2.0f, cy = l->ty + l->rh / 2.0f;

    l->ax = cx < sw / 3.0f ? 0 : cx > sw * 2 / 3.0f ? (float)sw : sw / 2.0f;
    l->ay = cy < sh / 3.0f ? 0 : cy > sh * 2 / 3.0f ? (float)sh : sh / 2.0f;

    float k = g_poqhd.ui_scale;

    l->dw = l->rw * k;
    l->dh = l->rh * k;

    /* keep the resting rectangle on screen */
    float rx = l->ax + (l->tx - l->ax) * k, ry = l->ay + (l->ty - l->ay) * k;
    float shift_x = 0, shift_y = 0;

    if (rx + l->dw > sw) shift_x = sw - l->dw - rx;
    if (ry + l->dh > sh) shift_y = sh - l->dh - ry;
    if (rx + shift_x < 0) shift_x = -rx;
    if (ry + shift_y < 0) shift_y = -ry;

    l->dx = l->ax + (l->x - l->ax) * k + shift_x;
    l->dy = l->ay + (l->y - l->ay) * k + shift_y;
}

static void poqhd_layer_free(POQHD_UI_LAYER* l)
{
    free(l->pixels);
    free(l->glyphs);
    free(l->recs);
    l->pixels = NULL;
    l->glyphs = NULL;
    l->recs = NULL;
}

/* copies glyphs and hashes pixels + glyphs into the layer's serial */
static void poqhd_layer_finish(POQHD_UI_LAYER* l, int glyph_count)
{
    l->glyph_count = glyph_count;
    l->glyphs = glyph_count ? malloc(sizeof(POQHD_GLYPH) * glyph_count) : NULL;

    if (l->glyphs)
        memcpy(l->glyphs, g_glyph_buf, sizeof(POQHD_GLYPH) * glyph_count);
    else
        l->glyph_count = 0;

    DWORD h = 2166136261u;
    h = poqhd_fnv(h, l->pixels, (size_t)l->w * l->h * 2);
    h = poqhd_fnv(h, g_glyph_buf, sizeof(POQHD_GLYPH) * l->glyph_count);
    h = poqhd_fnv(h, &l->w, sizeof(int) * 2);
    l->serial = h | 1;
}

/* collects the visible, non full screen top-level windows in z-order (bottom first) */
static int poqhd_ui_collect(BYTE** dlgs, int max)
{
    BYTE* mgr = *(BYTE**)(g_base + RVA_MGR_INSTANCE);

    if (!mgr)
        return 0;

    BYTE* head = *(BYTE**)(mgr + 0x1C);
    int n = 0;

    for (BYTE* node = *(BYTE**)head; node && node != head && n < max; node = *(BYTE**)node)
    {
        BYTE* dlg = *(BYTE**)(node + 8);

        if (!dlg || !*(BYTE**)(dlg + DLG_DEVICE) || !*(int*)(dlg + 0x170))
            continue;

        int w = *(int*)(dlg + DLG_W), h = *(int*)(dlg + DLG_H);

        if (w <= 0 || h <= 0 || (w >= (int)g_ddraw.width * 9 / 10 && h >= (int)g_ddraw.height * 8 / 10))
            continue;

        if (!g_dlg_isshow(dlg, NULL) || (g_dlg_style(dlg, NULL) & 0x200))
            continue;

        dlgs[n++] = dlg;
    }

    return n;
}

static int __fastcall poqhd_mgr_paint(void* self, void* edx, void* dst, int pass)
{
    if (!poqhd_ui_active())
    {
        g_device_count = 0;
        return g_mgr_paint_tramp(self, edx, dst, pass);
    }

    BYTE* dlgs[MAX_LAYERS];
    int n = poqhd_ui_collect(dlgs, MAX_LAYERS - MAX_TIPS);

    g_device_count = 0;

    for (int i = 0; i < n; i++)
        g_devices[g_device_count++] = *(void**)(dlgs[i] + DLG_DEVICE);

    if (pass & 2)
    {
        for (int i = 0; i < g_tip_count; i++)
            poqhd_layer_free(&g_tips[i]);

        g_tip_count = 0;
    }

    memcpy(g_paint_dlgs, dlgs, sizeof(BYTE*) * n);
    memset(g_dim_counts, 0, sizeof(g_dim_counts));
    g_paint_n = n;
    g_mgr_dst = dst;
    g_scratch_n = 0;
    g_in_mgr_paint = TRUE;

    int ret = g_mgr_paint_tramp(self, edx, dst, pass);

    g_in_mgr_paint = FALSE;

    if (!(pass & 2))
        return ret;

    POQHD_UI_LAYER next[MAX_LAYERS];
    BYTE* owners[MAX_LAYERS + 16];
    int count = 0;

    for (int i = 0; i < n; i++)
        owners[i] = *(BYTE**)(*(BYTE**)(dlgs[i] + DLG_DEVICE) + DEV_DBUF);

    for (int i = 0; i < g_tip_owner_count; i++)
        owners[n + i] = g_tip_owners[i];

    poqhd_text_retain(owners, n + g_tip_owner_count);

    for (int i = 0; i < n; i++)
    {
        BYTE* dlg = dlgs[i];
        BYTE* dbuf = *(BYTE**)(*(BYTE**)(dlg + DLG_DEVICE) + DEV_DBUF);

        if (!dbuf || dbuf[0x40] != 16)
            continue;

        BYTE* src = poqhd_dbuf_pixels(dbuf);
        int pitch = *(int*)(dbuf + DBUF_PITCH);

        POQHD_UI_LAYER* l = &next[count];
        memset(l, 0, sizeof(*l));
        l->key = dlg;
        l->interactive = TRUE;
        l->x = *(int*)(dlg + DLG_X);
        l->y = *(int*)(dlg + DLG_Y);
        l->rw = *(int*)(dlg + DLG_W);
        l->rh = *(int*)(dlg + DLG_H);
        l->tx = *(int*)(dlg + 0x174);
        l->ty = *(int*)(dlg + 0x178);

        /* while animating the rectangle changes and the full buffer is stretched into it */
        if (*(int*)(dlg + 0x198) && (*(DWORD*)(dlg + 0x19C) & 0x10))
        {
            l->w = min(*(int*)(dlg + 0x17C), pitch / 2);
            l->h = min(*(int*)(dlg + 0x180), *(int*)(dbuf + DBUF_HEIGHT));
        }
        else
        {
            l->w = min(l->rw, pitch / 2);
            l->h = min(l->rh, *(int*)(dbuf + DBUF_HEIGHT));
        }

        if (!src || l->w <= 0 || l->h <= 0 || l->rw <= 0 || l->rh <= 0 || !(l->pixels = malloc((size_t)l->w * l->h * 2)))
        {
            if (src)
                poqhd_dbuf_release(dbuf);

            continue;
        }

        for (int y = 0; y < l->h; y++)
            memcpy(l->pixels + y * l->w, src + y * pitch, (size_t)l->w * 2);

        poqhd_dbuf_release(dbuf);
        poqhd_ui_anchor(l, g_ddraw.width, g_ddraw.height);

        if (poqhd_gpu_draw())
            l->recs = poqhd_hdart_buffer_records(dbuf);

        int glyphs = poqhd_text_take(dbuf, 0, 0, l->w, l->h, l->pixels, l->w, 0, g_glyph_buf, MAX_GLYPHS);

        l->dim_count = g_dim_counts[i];
        memcpy(l->dims, g_dims[i], sizeof(l->dims));
        memcpy(l->dim_rgb, g_dim_rgb[i], sizeof(l->dim_rgb));

        poqhd_layer_finish(l, glyphs);
        count++;
    }

    /* tooltips on top */
    for (int i = 0; i < g_tip_count && count < MAX_LAYERS; i++)
    {
        next[count++] = g_tips[i];
        memset(&g_tips[i], 0, sizeof(g_tips[i]));
    }

    g_tip_count = 0;

    EnterCriticalSection(&g_cs);

    for (int j = 0; j < g_layer_count; j++)
        poqhd_layer_free(&g_layers[j]);

    memcpy(g_layers, next, sizeof(POQHD_UI_LAYER) * count);
    g_layer_count = count;

    LeaveCriticalSection(&g_cs);

    return ret;
}

static void __fastcall poqhd_decline(BYTE* self, void* edx, int x, int y, int w, int h)
{
    if (g_in_mgr_paint && poqhd_ui_active() && self && self[0x40] == 16 && w > 0 && h > 0)
    {
        for (int s = 0; s < g_scratch_n; s++)
        {
            SCRATCH* sc = &g_scratch[s];
            BYTE* sb = *(BYTE**)((BYTE*)sc->dev + DEV_DBUF);
            int i = sc->layer;

            if (sb != self || g_dim_counts[i] >= 8)
                continue;

            int bw = *(int*)(self + 0x0C), bh = *(int*)(self + 0x10);

            if (x < 0 || y < 0 || x >= bw || y >= bh)
                break;

            /* how much it darkens: run it on one white pixel of the scratch buffer */
            BYTE* px = poqhd_dbuf_pixels(self);

            if (!px)
                break;

            WORD* p = (WORD*)(px + y * *(int*)(self + DBUF_PITCH)) + x;
            WORD save = *p;

            *p = 0xFFFF;
            poqhd_dbuf_release(self);
            g_decline_orig(self, edx, x, y, 1, 1);
            px = poqhd_dbuf_pixels(self);
            p = (WORD*)(px + y * *(int*)(self + DBUF_PITCH)) + x;

            WORD r = *p;
            *p = save;
            poqhd_dbuf_release(self);

            g_dim_rgb[i][0] = (r >> 11) / 31.0f;
            g_dim_rgb[i][1] = ((r >> 5) & 63) / 63.0f;
            g_dim_rgb[i][2] = (r & 31) / 31.0f;
            SetRect(&g_dims[i][g_dim_counts[i]++], sc->r.left + x, sc->r.top + y, sc->r.left + x + w, sc->r.top + y + h);
            return;
        }

        /* the topmost window that contains the rectangle, not on the window's own buffer */
        for (int i = g_paint_n - 1; i >= 0; i--)
        {
            BYTE* dlg = g_paint_dlgs[i];
            BYTE* own = *(BYTE**)(*(BYTE**)(dlg + DLG_DEVICE) + DEV_DBUF);
            int dx = *(int*)(dlg + DLG_X), dy = *(int*)(dlg + DLG_Y);
            int dw = *(int*)(dlg + DLG_W), dh = *(int*)(dlg + DLG_H);

            if (self == own)
                break;

            if (x < dx || y < dy || x + w > dx + dw || y + h > dy + dh)
                continue;

            int bw = *(int*)(self + 0x0C), bh = *(int*)(self + 0x10);

            if (g_dim_counts[i] >= 8 || x < 0 || y < 0 || x >= bw || y >= bh)
                break;

            /* how much it darkens: run it on one white pixel */
            BYTE* px = poqhd_dbuf_pixels(self);

            if (!px)
                break;

            WORD* p = (WORD*)(px + y * *(int*)(self + DBUF_PITCH)) + x;
            WORD save = *p;

            *p = 0xFFFF;
            poqhd_dbuf_release(self);
            g_decline_orig(self, edx, x, y, 1, 1);
            px = poqhd_dbuf_pixels(self);
            p = (WORD*)(px + y * *(int*)(self + DBUF_PITCH)) + x;

            WORD r = *p;
            *p = save;
            poqhd_dbuf_release(self);

            g_dim_rgb[i][0] = (r >> 11) / 31.0f;
            g_dim_rgb[i][1] = ((r >> 5) & 63) / 63.0f;
            g_dim_rgb[i][2] = (r & 31) / 31.0f;
            SetRect(&g_dims[i][g_dim_counts[i]++], x - dx, y - dy, x - dx + w, y - dy + h);
            return;
        }
    }

    g_decline_orig(self, edx, x, y, w, h);
}

static int __fastcall poqhd_dev_paint(
    void* self, void* edx, void* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    if (g_in_mgr_paint && poqhd_ui_active() && dst)
    {
        if (self == g_mgr_dst && dst != g_mgr_dst)
        {
            /* screen -> scratch: remember if it copies (part of) a layered window's area */
            for (int i = g_paint_n - 1; i >= 0; i--)
            {
                BYTE* dlg = g_paint_dlgs[i];
                int dx = *(int*)(dlg + DLG_X), dy = *(int*)(dlg + DLG_Y);
                int dw = *(int*)(dlg + DLG_W), dh = *(int*)(dlg + DLG_H);

                if (sx >= dx && sy >= dy && sx + w <= dx + dw && sy + h <= dy + dh)
                {
                    if (g_scratch_n < 8)
                    {
                        SCRATCH* s = &g_scratch[g_scratch_n++];
                        s->dev = dst;
                        s->layer = i;
                        SetRect(&s->r, sx - dx, sy - dy, sx - dx + w, sy - dy + h);
                    }

                    break;
                }
            }
        }
        else if (dst == g_mgr_dst)
        {
            /* scratch -> screen: the darkened copy, drawn by the renderer under the scaled window instead */
            for (int i = 0; i < g_scratch_n; i++)
            {
                if (g_scratch[i].dev == self)
                    return 1;
            }
        }
    }

    if (poqhd_ui_active())
    {
        for (int i = 0; i < g_device_count; i++)
        {
            if (g_devices[i] == self)
                return 1;
        }
    }

    if (g_in_tips && g_tip_blit_count < 16 && self)
    {
        BYTE* src = *(BYTE**)((BYTE*)self + DEV_DBUF);

        if (src && src[0x40] == 16)
        {
            TIPBLIT* b = &g_tip_blits[g_tip_blit_count++];
            b->dbuf = src;
            b->tx = x - sx;
            b->ty = y - sy;
        }
    }

    return g_dev_paint_orig(self, edx, dst, x, y, w, h, sx, sy, flags, clip);
}

static int __fastcall poqhd_dev_stretch(
    void* self, void* edx, void* dst, int x, int y, int w, int h, int sx, int sy, int sw, int sh, void* clip)
{
    if (poqhd_ui_active())
    {
        for (int i = 0; i < g_device_count; i++)
        {
            if (g_devices[i] == self)
                return 1;
        }
    }

    return g_dev_stretch_orig(self, edx, dst, x, y, w, h, sx, sy, sw, sh, clip);
}

/*
 * Tooltips: diff the dirty rect of the screen buffer around the paint, split
 * the change into connected regions (one per tooltip), turn each into a layer
 * and undo it in the screen buffer.
 */
static int __fastcall poqhd_tips_paint(void* self, void* edx, BYTE* dst, int pass)
{
    if (!poqhd_ui_active() || !(pass & 2) || !dst)
        return g_tips_paint_orig(self, edx, dst, pass);

    BYTE* dbuf = *(BYTE**)(dst + DEV_DBUF);

    if (!dbuf || dbuf[0x40] != 16)
        return g_tips_paint_orig(self, edx, dst, pass);

    int sw = g_ddraw.width, sh = g_ddraw.height;
    int* clip = (int*)(dbuf + DBUF_CLIP);
    int x0 = max(clip[0], 0), y0 = max(clip[1], 0);
    int x1 = min(clip[2], sw), y1 = min(clip[3], sh);
    int pitch = *(int*)(dbuf + DBUF_PITCH);
    BYTE* pixels = poqhd_dbuf_pixels(dbuf);

    if (!pixels || x1 <= x0 || y1 <= y0 || pitch < x1 * 2)
    {
        if (pixels)
            poqhd_dbuf_release(dbuf);

        return g_tips_paint_orig(self, edx, dst, pass);
    }

    int w = x1 - x0, h = y1 - y0;
    static WORD* before;
    static int before_size;

    if (before_size < w * h)
    {
        free(before);
        before = malloc((size_t)w * h * 2);
        before_size = before ? w * h : 0;
    }

    if (!before)
    {
        poqhd_dbuf_release(dbuf);
        return g_tips_paint_orig(self, edx, dst, pass);
    }

    for (int y = 0; y < h; y++)
        memcpy(before + y * w, pixels + (y0 + y) * pitch + x0 * 2, (size_t)w * 2);

    DWORD seq = poqhd_text_seq();

    g_tip_blit_count = 0;
    g_in_tips = TRUE;

    /* GPU drawing: what the tooltips draw is their records, not the screen's */
    if (poqhd_gpu_draw())
        poqhd_hdart_divert(dbuf);

    int ret = g_tips_paint_orig(self, edx, dst, pass);
    POQHD_ART_LIST* tip_recs = poqhd_gpu_draw() ? poqhd_hdart_divert_end() : NULL;

    g_in_tips = FALSE;

    g_tip_owner_count = 0;

    for (int i = 0; i < g_tip_blit_count; i++)
        g_tip_owners[g_tip_owner_count++] = g_tip_blits[i].dbuf;



    /* changed cells */
    int gw = (w + TIP_CELL - 1) / TIP_CELL, gh = (h + TIP_CELL - 1) / TIP_CELL;
    BYTE* grid = calloc((size_t)gw * gh, 1);
    BOOL any = FALSE;

    for (int y = 0; grid && y < h; y++)
    {
        WORD* p = (WORD*)(pixels + (y0 + y) * pitch) + x0;
        WORD* b = before + y * w;

        for (int x = 0; x < w; x++)
        {
            if (p[x] != b[x])
            {
                grid[(y / TIP_CELL) * gw + x / TIP_CELL] = 1;
                any = TRUE;
            }
        }
    }

    /* connected regions of changed cells (8-neighbourhood) */
    int* stack = any ? malloc(sizeof(int) * gw * gh) : NULL;

    for (int c = 0; stack && c < gw * gh && g_tip_count < MAX_TIPS; c++)
    {
        if (grid[c] != 1)
            continue;

        int cx0 = gw, cy0 = gh, cx1 = -1, cy1 = -1, sp = 0;
        stack[sp++] = c;
        grid[c] = 2;

        while (sp)
        {
            int cur = stack[--sp], gx = cur % gw, gy = cur / gw;

            if (gx < cx0) cx0 = gx;
            if (gx > cx1) cx1 = gx;
            if (gy < cy0) cy0 = gy;
            if (gy > cy1) cy1 = gy;

            for (int dy = -1; dy <= 1; dy++)
            {
                for (int dx = -1; dx <= 1; dx++)
                {
                    int nx = gx + dx, ny = gy + dy;

                    if (nx >= 0 && ny >= 0 && nx < gw && ny < gh && grid[ny * gw + nx] == 1)
                    {
                        grid[ny * gw + nx] = 2;
                        stack[sp++] = ny * gw + nx;
                    }
                }
            }
        }

        POQHD_UI_LAYER* l = &g_tips[g_tip_count];
        memset(l, 0, sizeof(*l));
        l->key = (void*)(DWORD)(1 + g_tip_count);
        l->x = x0 + cx0 * TIP_CELL;
        l->y = y0 + cy0 * TIP_CELL;
        l->w = min((cx1 + 1) * TIP_CELL, w) - cx0 * TIP_CELL;
        l->h = min((cy1 + 1) * TIP_CELL, h) - cy0 * TIP_CELL;
        l->rw = l->w;
        l->rh = l->h;
        l->tx = l->x;
        l->ty = l->y;

        if (!(l->pixels = malloc((size_t)l->w * l->h * 2)))
            continue;

        for (int y = 0; y < l->h; y++)
        {
            WORD* p = (WORD*)(pixels + (l->y + y) * pitch) + l->x;
            WORD* b = before + (l->y - y0 + y) * w + (l->x - x0);
            WORD* out = l->pixels + y * l->w;

            for (int x = 0; x < l->w; x++)
                out[x] = p[x] != b[x] ? (p[x] == 0xF81F ? 0xF81E : p[x]) : 0xF81F;
        }

        poqhd_ui_anchor(l, sw, sh);
        l->recs = poqhd_hdart_list_part(tip_recs, l->x, l->y, l->w, l->h);

        int glyphs = poqhd_text_take(
            dbuf, l->x, l->y, l->w, l->h, l->pixels, l->w, seq ? seq : 1, g_glyph_buf, MAX_GLYPHS);

        /* text the tooltip painted into its own buffer, persistent, mapped through the blit offset */
        for (int b = 0; b < g_tip_blit_count; b++)
        {
            TIPBLIT* tb = &g_tip_blits[b];

            /* the screen buffer was taken above, and each buffer only once: a second pass would see the erased glyphs and drop them */
            BOOL seen = tb->dbuf == dbuf;

            for (int p = 0; p < b && !seen; p++)
                seen = g_tip_blits[p].dbuf == tb->dbuf && g_tip_blits[p].tx == tb->tx && g_tip_blits[p].ty == tb->ty;

            if (seen)
                continue;

            glyphs += poqhd_text_take(
                tb->dbuf, l->x - tb->tx, l->y - tb->ty, l->w, l->h, l->pixels, l->w, seq ? seq : 1,
                g_glyph_buf + glyphs, MAX_GLYPHS - glyphs);
        }

        poqhd_layer_finish(l, glyphs);
        g_tip_count++;
    }

    /* undo: the world layer must not contain the tooltips */
    if (any)
    {
        for (int y = 0; y < h; y++)
            memcpy(pixels + (y0 + y) * pitch + x0 * 2, before + y * w, (size_t)w * 2);
    }

    free(stack);
    free(grid);
    free(tip_recs);
    poqhd_dbuf_release(dbuf);

    return ret;
}

/*
 * The game draws its cursor (and a dragged item) into the screen buffer at the
 * mouse position it was given, which over a scaled window is the remapped one.
 * Capture what it draws by diffing a box around that point, undo it, and let
 * the renderer draw the sprite at the real mouse position on top of the UI.
 */
static int __fastcall poqhd_xmouse_paint(void* self, void* edx, BYTE* dst)
{
    if (!poqhd_ui_active() || !dst || dst[0x40] != 16)
        return g_xmouse_paint_orig(self, edx, dst);

    POINT pt;

    if (!fake_GetCursorPos(&pt))
        return g_xmouse_paint_orig(self, edx, dst);

    BYTE* pixels = poqhd_dbuf_pixels(dst);
    int pitch = *(int*)(dst + DBUF_PITCH);
    int bw = min(pitch / 2, (int)g_ddraw.width), bh = min(*(int*)(dst + DBUF_HEIGHT), (int)g_ddraw.height);

    if (bh <= 0)
        bh = g_ddraw.height;

    if (!pixels)
        return g_xmouse_paint_orig(self, edx, dst);

    int x0 = max(pt.x - CURSOR_BOX / 2, 0), y0 = max(pt.y - CURSOR_BOX / 2, 0);
    int x1 = min(pt.x + CURSOR_BOX / 2, bw), y1 = min(pt.y + CURSOR_BOX / 2, bh);
    int w = x1 - x0, h = y1 - y0;

    if (w <= 0 || h <= 0)
    {
        poqhd_dbuf_release(dst);
        return g_xmouse_paint_orig(self, edx, dst);
    }

    static WORD before[CURSOR_BOX * CURSOR_BOX];

    for (int y = 0; y < h; y++)
        memcpy(before + y * CURSOR_BOX, pixels + (y0 + y) * pitch + x0 * 2, (size_t)w * 2);

    /* GPU drawing: what the cursor draws is its records, not the screen's */
    if (poqhd_gpu_draw())
        poqhd_hdart_divert(dst);

    int ret = g_xmouse_paint_orig(self, edx, dst);
    POQHD_ART_LIST* recs = poqhd_gpu_draw() ? poqhd_hdart_divert_end() : NULL;

    /* bounding box of what changed */
    int minx = w, miny = h, maxx = -1, maxy = -1;

    for (int y = 0; y < h; y++)
    {
        WORD* p = (WORD*)(pixels + (y0 + y) * pitch) + x0;

        for (int x = 0; x < w; x++)
        {
            if (p[x] != before[y * CURSOR_BOX + x])
            {
                if (x < minx) minx = x;
                if (x > maxx) maxx = x;
                if (y < miny) miny = y;
                if (y > maxy) maxy = y;
            }
        }
    }

    EnterCriticalSection(&g_cs);

    if (maxx >= 0)
    {
        POQHD_UI_CURSOR* c = &g_cursor;
        int cw = maxx - minx + 1, ch = maxy - miny + 1;

        if (c->w != cw || c->h != ch)
        {
            free(c->pixels);
            c->pixels = malloc((size_t)cw * ch * sizeof(DWORD));
            c->w = c->pixels ? cw : 0;
            c->h = c->pixels ? ch : 0;
        }

        if (c->pixels)
        {
            BOOL changed = c->ox != x0 + minx - pt.x || c->oy != y0 + miny - pt.y;

            c->ox = x0 + minx - pt.x;
            c->oy = y0 + miny - pt.y;

            for (int y = 0; y < ch; y++)
            {
                WORD* p = (WORD*)(pixels + (y0 + miny + y) * pitch) + x0 + minx;
                WORD* b = before + (miny + y) * CURSOR_BOX + minx;
                DWORD* out = c->pixels + y * cw;

                for (int x = 0; x < cw; x++)
                {
                    DWORD v = 0;

                    if (p[x] != b[x])
                    {
                        DWORD r = (p[x] >> 11) & 0x1F, g = (p[x] >> 5) & 0x3F, bl = p[x] & 0x1F;
                        v = 0xFF000000 | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((bl << 3) | (bl >> 2));
                    }

                    if (out[x] != v)
                    {
                        out[x] = v;
                        changed = TRUE;
                    }
                }
            }

            if (changed)
                c->serial++;
        }

        free(c->recs);
        c->recs = poqhd_hdart_list_part(recs, x0 + minx, y0 + miny, cw, ch);

        /* undo, the world layer must not contain the cursor */
        for (int y = 0; y < h; y++)
            memcpy(pixels + (y0 + y) * pitch + x0 * 2, before + y * CURSOR_BOX, (size_t)w * 2);
    }
    else if (g_cursor.w)
    {
        g_cursor.w = g_cursor.h = 0;
        g_cursor.serial++;
    }

    LeaveCriticalSection(&g_cs);
    free(recs);

    poqhd_dbuf_release(dst);

    return ret;
}

/* ---------- renderer / input side ---------- */

void poqhd_ui_lock() { EnterCriticalSection(&g_cs); }
void poqhd_ui_unlock() { LeaveCriticalSection(&g_cs); }

int poqhd_ui_layers(POQHD_UI_LAYER** layers)
{
    *layers = g_layers;
    return poqhd_ui_active() ? g_layer_count : 0;
}

POQHD_UI_CURSOR* poqhd_ui_cursor()
{
    return poqhd_ui_active() && g_xmouse_paint_orig && g_cursor.w > 0 ? &g_cursor : NULL;
}

/* maps a logical (world scale) point over a scaled window back into the window's original rectangle */
void poqhd_ui_map_mouse(int* x, int* y)
{
    if (!poqhd_ui_active())
        return;

    EnterCriticalSection(&g_cs);

    for (int i = g_layer_count - 1; i >= 0; i--)
    {
        POQHD_UI_LAYER* l = &g_layers[i];

        if (!l->interactive)
            continue;

        if (*x >= l->dx && *x < l->dx + l->dw && *y >= l->dy && *y < l->dy + l->dh)
        {
            int nx = l->x + (int)((*x - l->dx) / g_poqhd.ui_scale);
            int ny = l->y + (int)((*y - l->dy) / g_poqhd.ui_scale);

            *x = min(max(nx, l->x), l->x + l->rw - 1);
            *y = min(max(ny, l->y), l->y + l->rh - 1);
            break;
        }
    }

    LeaveCriticalSection(&g_cs);
}

static BOOL poqhd_patch_slot(DWORD rva, DWORD thunk_rva, void* hook, void** orig)
{
    void** slot = (void**)(g_base + rva);
    DWORD old_protect;

    if (*slot != g_base + thunk_rva)
        return FALSE;

    *orig = *slot;
    VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect);
    *slot = hook;
    VirtualProtect(slot, 4, old_protect, &old_protect);
    return TRUE;
}

/* redirects the executable's import of fn (found by its current address) */
static void* poqhd_patch_import(void* fn, void* hook)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(g_base + ((IMAGE_DOS_HEADER*)g_base)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

    if (!fn || !dir->VirtualAddress)
        return NULL;

    for (IMAGE_IMPORT_DESCRIPTOR* d = (void*)(g_base + dir->VirtualAddress); d->Name; d++)
    {
        for (void** slot = (void**)(g_base + d->FirstThunk); *slot; slot++)
        {
            if (*slot == fn)
            {
                DWORD old_protect;
                VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect);
                *slot = hook;
                VirtualProtect(slot, 4, old_protect, &old_protect);
                return fn;
            }
        }
    }

    return NULL;
}

void poqhd_ui_init()
{
    /* installed even at scale 1: the F11 menu may raise it later (poqhd_ui_active checks) */
    g_base = (BYTE*)GetModuleHandleA(NULL);
    InitializeCriticalSection(&g_cs);

    BYTE* paint = g_base + RVA_MGR_PAINT;
    BYTE* xthunk = g_base + RVA_XMOUSE_PAINT_THUNK;
    static const BYTE prologue[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08 };

    if (memcmp(paint, prologue, 6) != 0 ||
        *(void**)(g_base + RVA_DEVICE_PAINT_SLOT) != g_base + RVA_DEVICE_PAINT_THUNK ||
        *(void**)(g_base + RVA_TIPS_PAINT_SLOT) != g_base + RVA_TIPS_PAINT_THUNK ||
        *(void**)(g_base + RVA_DEVICE_STRETCH_SLOT) != g_base + RVA_DEVICE_STRETCH_THUNK ||
        xthunk[0] != 0xE9 || xthunk + 5 + *(int*)(xthunk + 1) != g_base + RVA_XMOUSE_PAINT)
    {
        poqhd_log("ui: signature mismatch, UI scaling disabled\n");
        return;
    }

    g_dlg_isshow = (DLGGETPROC)(g_base + RVA_DLG_ISSHOW);
    g_dlg_style = (DLGGETPROC)(g_base + RVA_DLG_STYLE);

    /* trampoline: original prologue + jmp back */
    BYTE* tramp = VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

    if (!tramp)
        return;

    memcpy(tramp, prologue, 6);
    tramp[6] = 0xE9;
    *(int*)(tramp + 7) = (int)((paint + 6) - (tramp + 11));
    g_mgr_paint_tramp = (MGRPAINTPROC)tramp;

    DWORD old_protect;
    VirtualProtect(paint, 5, PAGE_EXECUTE_READWRITE, &old_protect);
    paint[0] = 0xE9;
    *(int*)(paint + 1) = (int)((BYTE*)poqhd_mgr_paint - (paint + 5));
    VirtualProtect(paint, 5, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), paint, 5);

    poqhd_patch_slot(RVA_DEVICE_PAINT_SLOT, RVA_DEVICE_PAINT_THUNK, (void*)poqhd_dev_paint, (void**)&g_dev_paint_orig);
    poqhd_patch_slot(RVA_DEVICE_STRETCH_SLOT, RVA_DEVICE_STRETCH_THUNK, (void*)poqhd_dev_stretch, (void**)&g_dev_stretch_orig);
    poqhd_patch_slot(RVA_TIPS_PAINT_SLOT, RVA_TIPS_PAINT_THUNK, (void*)poqhd_tips_paint, (void**)&g_tips_paint_orig);

    g_xmouse_paint_orig = (XMOUSEPAINTPROC)(g_base + RVA_XMOUSE_PAINT);
    VirtualProtect(xthunk + 1, 4, PAGE_EXECUTE_READWRITE, &old_protect);
    *(int*)(xthunk + 1) = (int)((BYTE*)poqhd_xmouse_paint - (xthunk + 5));
    VirtualProtect(xthunk + 1, 4, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), xthunk, 5);

    HMODULE gfx = poqhd_gfx_module();

    g_decline_orig = (DECLINEPROC)poqhd_patch_import(
        gfx ? (void*)GetProcAddress(gfx, "?DeclineByPixelShade@DBUF@@QAEXHHHH@Z") : NULL, (void*)poqhd_decline);

    g_enabled = TRUE;
    poqhd_log("ui: layered UI enabled, scale %.2f%s\n", g_poqhd.ui_scale, g_decline_orig ? ", window backgrounds" : "");
}
