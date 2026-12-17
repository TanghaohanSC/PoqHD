/*
 * PoqHD DirectDraw layer: the COM objects.
 *
 * Surfaces live in system memory. What the game calls (measured over menus,
 * loading and play): DirectDrawCreate, QueryInterface to IDirectDraw7,
 * SetCooperativeLevel, SetDisplayMode, CreateSurface, CreateClipper, GetCaps,
 * RestoreDisplayMode; on surfaces Blt, BltFast, Lock/Unlock, IsLost,
 * GetPixelFormat, GetSurfaceDesc, SetColorKey, SetClipper; Clipper SetHWnd.
 * Everything else exists with the right signature and answers sensibly.
 */
#include <initguid.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "core.h"
#include "draw.h"
#include "poqhd.h"

#define DD_STUB DDERR_UNSUPPORTED

struct CLIPPER
{
    void* lpVtbl;
    LONG ref;
    HWND hwnd;
};

typedef struct
{
    void* lpVtbl;
    LONG ref;
} DDOBJ;

static void* g_dd1_vtbl[23];       /* IDirectDraw, up to WaitForVerticalBlank */
static void* g_dd7_vtbl[30];
static void* g_dds_vtbl[49];

BOOL dd_is_surface(void* p)
{
    return p && !IsBadReadPtr(p, sizeof(SURFACE)) && ((SURFACE*)p)->lpVtbl == g_dds_vtbl;
}

static void* g_ddc_vtbl[9];

static int g_surface_log;

/* -------------------------------------------------------------------------
 * pixel formats
 */

static void dd_pixel_format(DDPIXELFORMAT* pf, int bpp)
{
    memset(pf, 0, sizeof(*pf));
    pf->dwSize = sizeof(*pf);
    pf->dwFlags = DDPF_RGB;
    pf->dwRGBBitCount = bpp;

    if (bpp == 16)
    {
        pf->dwRBitMask = 0xF800;
        pf->dwGBitMask = 0x07E0;
        pf->dwBBitMask = 0x001F;
    }
    else if (bpp == 32)
    {
        pf->dwRBitMask = 0xFF0000;
        pf->dwGBitMask = 0x00FF00;
        pf->dwBBitMask = 0x0000FF;
    }
}

/* fills a DDSURFACEDESC or DDSURFACEDESC2 (both start the same) */
static void dd_describe(SURFACE* s, DDSURFACEDESC2* d)
{
    DWORD size = d->dwSize == sizeof(DDSURFACEDESC) ? sizeof(DDSURFACEDESC) : sizeof(DDSURFACEDESC2);

    memset(d, 0, size);
    d->dwSize = size;
    d->dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_LPSURFACE;
    d->dwWidth = s->width;
    d->dwHeight = s->height;
    d->lPitch = s->pitch;
    d->lpSurface = s->surface;
    d->ddsCaps.dwCaps = s->caps;
    dd_pixel_format(&d->ddpfPixelFormat, s->bpp);

    if (s->has_colorkey)
    {
        d->dwFlags |= DDSD_CKSRCBLT;
        d->ddckCKSrcBlt.dwColorSpaceLowValue = s->colorkey;
        d->ddckCKSrcBlt.dwColorSpaceHighValue = s->colorkey;
    }
}

/* -------------------------------------------------------------------------
 * blitter: each copy and fill between the game's 16 bit surfaces followed on
 * the GPU (src/draw); carried out in the surfaces too, as DirectDraw does it,
 * where the game draws (the reference the development check compares with).
 * The primary only presents: a copy to it is the game's frame, shown from the
 * source's GPU buffer.
 */

/*
 * src's s to dst's d: both clipped to their surfaces (unscaled, s along with
 * d); a stretched copy clipped as it is drawn. FALSE: nothing of it is on
 * either.
 */
static BOOL dd_clip(SURFACE* dst, RECT* d, SURFACE* src, RECT* s)
{
    int dw = d->right - d->left, dh = d->bottom - d->top;
    int sw = s->right - s->left, sh = s->bottom - s->top;

    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0)
        return FALSE;

    if (dw != sw || dh != sh)
    {
        RECT all = { 0, 0, dst->width, dst->height }, c;

        return IntersectRect(&c, &all, d);
    }

    int l = max(max(0, -s->left), -d->left), t = max(max(0, -s->top), -d->top);
    int r = min(min(src->width - s->left, dst->width - d->left), sw), b = min(min(src->height - s->top, dst->height - d->top), sh);

    if (r <= l || b <= t)
        return FALSE;

    SetRect(s, s->left + l, s->top + t, s->left + r, s->top + b);
    SetRect(d, d->left + l, d->top + t, d->left + r, d->top + b);
    return TRUE;
}

#if POQHD_GAME_DRAWS
static WORD* dd_px(SURFACE* s, int x, int y)
{
    return (WORD*)(s->surface + y * s->pitch) + x;
}

static void dd_fill(SURFACE* dst, const RECT* r, WORD colour)
{
    for (int y = r->top; y < r->bottom; y++)
    {
        WORD* row = dd_px(dst, 0, y);

        for (int x = r->left; x < r->right; x++)
            row[x] = colour;
    }
}

/* src's s copied to dst's d, as dd_clip left them; stretched by nearest pixels, as DirectDraw's emulation does */
static void dd_copy(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s, BOOL keyed, WORD key)
{
    int dw = d->right - d->left, dh = d->bottom - d->top;
    int sw = s->right - s->left, sh = s->bottom - s->top;

    if (dw != sw || dh != sh)
    {
        RECT all = { 0, 0, dst->width, dst->height }, c;

        IntersectRect(&c, &all, d);

        /* the source read before it is written: the game zooms its back buffer onto itself */
        WORD* copy = NULL;
        int cpitch = src->pitch / 2;
        const WORD* base = (const WORD*)src->surface;

        if (src == dst)
        {
            if (!(copy = malloc((size_t)src->pitch * src->height)))
                return;

            memcpy(copy, src->surface, (size_t)src->pitch * src->height);
            base = copy;
        }

        for (int y = c.top; y < c.bottom; y++)
        {
            int sy = s->top + (int)((LONGLONG)(y - d->top) * sh / dh);

            if (sy < 0 || sy >= src->height)
                continue;

            WORD* row = dd_px(dst, 0, y);

            for (int x = c.left; x < c.right; x++)
            {
                int sx = s->left + (int)((LONGLONG)(x - d->left) * sw / dw);

                if (sx < 0 || sx >= src->width)
                    continue;

                WORD v = base[sy * cpitch + sx];

                if (!keyed || v != key)
                    row[x] = v;
            }
        }

        free(copy);
        return;
    }

    BOOL backwards = src == dst && s->top < d->top;

    for (int i = 0; i < dh; i++)
    {
        int y = backwards ? dh - 1 - i : i;
        WORD* to = dd_px(dst, d->left, d->top + y);
        const WORD* from = dd_px(src, s->left, s->top + y);

        if (!keyed)
        {
            memmove(to, from, (size_t)dw * 2);
            continue;
        }

        for (int x = 0; x < dw; x++)
            if (from[x] != key)
                to[x] = from[x];
    }
}
#endif

/* a copy to dst (s: the source's rectangle, NULL: all of it) */
static void dd_blit(SURFACE* dst, const RECT* dst_rect, SURFACE* src, const RECT* src_rect, BOOL keyed, DWORD key)
{
    RECT d = { 0, 0, dst->width, dst->height }, s = { 0, 0, src->width, src->height };

    if (dst_rect)
        d = *dst_rect;

    if (src_rect)
        s = *src_rect;

    if (dst->primary)
    {
        static BOOL told;

        if (!told && (keyed || d.left || d.top || d.right != dst->width || d.bottom != dst->height))
        {
            told = TRUE;
            poqhd_log("ddraw: a copy to the primary that is not the whole frame (%ld,%ld %ldx%ld%s), shown as the frame\n", d.left,
                d.top, d.right - d.left, d.bottom - d.top, keyed ? ", keyed" : "");
        }

        draw_frame(src, &s);
#ifdef POQHD_DEV
        poqhd_dev_frame();
#endif
        return;
    }

    if (dst->bpp != 16 || src->bpp != 16 || !dd_clip(dst, &d, src, &s))
        return;

#if POQHD_GAME_DRAWS
    dd_copy(dst, &d, src, &s, keyed, (WORD)key);
#else
    (void)key;
#endif
    draw_blt(dst, &d, src, &s, keyed);
}

/* -------------------------------------------------------------------------
 * IDirectDrawSurface7
 */

static HRESULT WINAPI dds_QueryInterface(SURFACE* This, REFIID riid, void** obj)
{
    if (!obj)
        return E_POINTER;

    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IDirectDrawSurface) ||
        IsEqualGUID(riid, &IID_IDirectDrawSurface2) || IsEqualGUID(riid, &IID_IDirectDrawSurface3) ||
        IsEqualGUID(riid, &IID_IDirectDrawSurface4) || IsEqualGUID(riid, &IID_IDirectDrawSurface7))
    {
        InterlockedIncrement(&This->ref);
        *obj = This;
        return S_OK;
    }

    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI dds_AddRef(SURFACE* This)
{
    return InterlockedIncrement(&This->ref);
}

static ULONG WINAPI ddc_Release(CLIPPER* This);

static ULONG WINAPI dds_Release(SURFACE* This)
{
    LONG ref = InterlockedDecrement(&This->ref);

    if (ref == 0)
    {
        if (This->primary)
        {
            EnterCriticalSection(&g_ddraw.cs);

            if (g_ddraw.primary == This)
                g_ddraw.primary = NULL;

            LeaveCriticalSection(&g_ddraw.cs);
        }

        if (This->clipper)
            ddc_Release(This->clipper);

        draw_surface_gone(This);
        VirtualFree(This->surface, 0, MEM_RELEASE);
        free(This);
    }

    return ref;
}

static HRESULT WINAPI dds_Blt(SURFACE* This, LPRECT dst_rect, SURFACE* src, LPRECT src_rect, DWORD flags, LPDDBLTFX fx)
{
    POQHD_TRACE("dd.Blt", src, This, dst_rect ? dst_rect->left : 0, dst_rect ? dst_rect->top : 0,
        dst_rect ? dst_rect->right - dst_rect->left : (int)This->width, dst_rect ? dst_rect->bottom - dst_rect->top : (int)This->height, flags);

    if ((flags & (DDBLT_COLORFILL | DDBLT_KEYSRCOVERRIDE)) && !fx)
        return DDERR_INVALIDPARAMS;

    if (flags & DDBLT_COLORFILL)
    {
        RECT all = { 0, 0, This->width, This->height }, d = all;

        if (This->bpp == 16 && (!dst_rect || IntersectRect(&d, &all, dst_rect)))
        {
#if POQHD_GAME_DRAWS
            dd_fill(This, &d, (WORD)fx->dwFillColor);
#endif
            draw_fill(This, &d, fx->dwFillColor);
        }

        return DD_OK;
    }

    if (!src)
        return DDERR_INVALIDPARAMS;

    if (flags & DDBLT_KEYSRCOVERRIDE)
        dd_blit(This, dst_rect, src, src_rect, TRUE, fx->ddckSrcColorkey.dwColorSpaceLowValue);
    else
        dd_blit(This, dst_rect, src, src_rect, (flags & DDBLT_KEYSRC) && src->has_colorkey, src->colorkey);

    return DD_OK;
}
static HRESULT WINAPI dds_BltBatch(SURFACE* This, void* batch, DWORD count, DWORD flags) { return DD_STUB; }

static HRESULT WINAPI dds_BltFast(SURFACE* This, DWORD x, DWORD y, SURFACE* src, LPRECT src_rect, DWORD flags)
{
    POQHD_TRACE("dd.BltFast", src, This, (int)x, (int)y, src_rect ? src_rect->right - src_rect->left : 0, src_rect ? src_rect->bottom - src_rect->top : 0, flags);
    if (!src)
        return DDERR_INVALIDPARAMS;

    RECT s = { 0, 0, src->width, src->height };

    if (src_rect)
        s = *src_rect;

    RECT d = { (LONG)x, (LONG)y, (LONG)x + (s.right - s.left), (LONG)y + (s.bottom - s.top) };

    dd_blit(This, &d, src, &s, (flags & DDBLTFAST_SRCCOLORKEY) && src->has_colorkey, src->colorkey);
    return DD_OK;
}
static HRESULT WINAPI dds_AddAttachedSurface(SURFACE* This, void* s) { return DD_STUB; }
static HRESULT WINAPI dds_AddOverlayDirtyRect(SURFACE* This, LPRECT r) { return DD_STUB; }
static HRESULT WINAPI dds_DeleteAttachedSurface(SURFACE* This, DWORD f, void* s) { return DD_STUB; }
static HRESULT WINAPI dds_EnumAttachedSurfaces(SURFACE* This, void* ctx, void* cb) { return DD_OK; }
static HRESULT WINAPI dds_EnumOverlayZOrders(SURFACE* This, DWORD f, void* ctx, void* cb) { return DD_OK; }

/* the game never flips: it copies its frame to the primary */
static HRESULT WINAPI dds_Flip(SURFACE* This, void* target, DWORD flags) { return DD_OK; }

static HRESULT WINAPI dds_GetAttachedSurface(SURFACE* This, LPDDSCAPS2 caps, void** out)
{
    if (out)
        *out = NULL;

    return DDERR_NOTFOUND;
}

static HRESULT WINAPI dds_GetBltStatus(SURFACE* This, DWORD f) { return DD_OK; }

/* the first DWORD only: the surface's older interfaces, the same object, take a DDSCAPS of just that */
static HRESULT WINAPI dds_GetCaps(SURFACE* This, LPDDSCAPS2 caps)
{
    if (!caps)
        return DDERR_INVALIDPARAMS;

    caps->dwCaps = This->caps;
    return DD_OK;
}

static HRESULT WINAPI dds_GetClipper(SURFACE* This, CLIPPER** out)
{
    if (!out)
        return DDERR_INVALIDPARAMS;

    *out = This->clipper;

    if (!This->clipper)
        return DDERR_NOCLIPPERATTACHED;

    InterlockedIncrement(&This->clipper->ref);
    return DD_OK;
}

static HRESULT WINAPI dds_GetColorKey(SURFACE* This, DWORD flags, LPDDCOLORKEY key)
{
    if (!key)
        return DDERR_INVALIDPARAMS;

    if (!This->has_colorkey)
        return DDERR_NOCOLORKEY;

    key->dwColorSpaceLowValue = key->dwColorSpaceHighValue = This->colorkey;
    return DD_OK;
}

/*
 * GDI access through a DIB copy. The game's uses, its own screenshot (replaced
 * by ours: core.c) and a debug overlay, are not reached: what GDI draws is not
 * followed, logged if it is.
 */
typedef struct
{
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old;
    BYTE* bits;
} SURFACEDC;

static HRESULT WINAPI dds_GetDC(SURFACE* This, HDC* out)
{
    if (!out)
        return DDERR_INVALIDPARAMS;

    if (This->dc)
        return DDERR_DCALREADYCREATED;

    static BOOL told;

    if (!told)
    {
        told = TRUE;
        poqhd_log("ddraw: GDI on a %dx%d surface: not followed\n", (int)This->width, (int)This->height);
    }

    struct { BITMAPINFOHEADER h; DWORD masks[3]; } bi;
    memset(&bi, 0, sizeof(bi));
    bi.h.biSize = sizeof(bi.h);
    bi.h.biWidth = This->pitch / (This->bpp / 8);
    bi.h.biHeight = -This->height;
    bi.h.biPlanes = 1;
    bi.h.biBitCount = (WORD)This->bpp;
    bi.h.biCompression = BI_BITFIELDS;
    bi.masks[0] = This->bpp == 16 ? 0xF800 : 0xFF0000;
    bi.masks[1] = This->bpp == 16 ? 0x07E0 : 0x00FF00;
    bi.masks[2] = This->bpp == 16 ? 0x001F : 0x0000FF;

    SURFACEDC* sdc = calloc(1, sizeof(*sdc));

    if (!sdc)
        return DDERR_OUTOFMEMORY;

    sdc->dc = CreateCompatibleDC(NULL);
    sdc->bmp = CreateDIBSection(sdc->dc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, (void**)&sdc->bits, NULL, 0);

    if (!sdc->bmp)
    {
        DeleteDC(sdc->dc);
        free(sdc);
        return DDERR_GENERIC;
    }

    sdc->old = SelectObject(sdc->dc, sdc->bmp);
    memcpy(sdc->bits, This->surface, (size_t)This->pitch * This->height);
    *out = sdc->dc;
    This->dc = sdc;
    return DD_OK;
}

static HRESULT WINAPI dds_ReleaseDC(SURFACE* This, HDC dc)
{
    SURFACEDC* sdc = This->dc;

    if (!sdc || sdc->dc != dc)
        return DDERR_INVALIDPARAMS;

    GdiFlush();
    memcpy(This->surface, sdc->bits, (size_t)This->pitch * This->height);
    SelectObject(sdc->dc, sdc->old);
    DeleteObject(sdc->bmp);
    DeleteDC(sdc->dc);
    free(sdc);
    This->dc = NULL;
    return DD_OK;
}

static HRESULT WINAPI dds_GetFlipStatus(SURFACE* This, DWORD f) { return DD_OK; }
static HRESULT WINAPI dds_GetOverlayPosition(SURFACE* This, LPLONG x, LPLONG y) { return DD_STUB; }
static HRESULT WINAPI dds_GetPalette(SURFACE* This, void** p) { return DDERR_NOPALETTEATTACHED; }

static HRESULT WINAPI dds_GetPixelFormat(SURFACE* This, LPDDPIXELFORMAT pf)
{
    if (!pf)
        return DDERR_INVALIDPARAMS;

    dd_pixel_format(pf, This->bpp);
    return DD_OK;
}

static HRESULT WINAPI dds_GetSurfaceDesc(SURFACE* This, LPDDSURFACEDESC2 desc)
{
    if (!desc)
        return DDERR_INVALIDPARAMS;

    dd_describe(This, desc);
    return DD_OK;
}

static HRESULT WINAPI dds_Initialize(SURFACE* This, void* dd, void* desc) { return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI dds_IsLost(SURFACE* This) { return DD_OK; }

static HRESULT WINAPI dds_Lock(SURFACE* This, LPRECT rect, LPDDSURFACEDESC2 desc, DWORD flags, HANDLE event)
{
    POQHD_TRACE("dd.Lock", NULL, This, rect ? rect->left : 0, rect ? rect->top : 0, rect ? rect->right - rect->left : 0, rect ? rect->bottom - rect->top : 0, flags);
    if (!desc)
        return DDERR_INVALIDPARAMS;

    dd_describe(This, desc);

    if (rect)
        desc->lpSurface = This->surface + rect->top * This->pitch + rect->left * (This->bpp / 8);

    return DD_OK;
}

static HRESULT WINAPI dds_Unlock(SURFACE* This, LPRECT rect)
{
    POQHD_TRACE("dd.Unlock", NULL, This, 0, 0, 0, 0, 0);
    return DD_OK;
}

static HRESULT WINAPI dds_Restore(SURFACE* This) { return DD_OK; }

static HRESULT WINAPI dds_SetClipper(SURFACE* This, CLIPPER* clipper)
{
    if (clipper)
        InterlockedIncrement(&clipper->ref);

    if (This->clipper)
        ddc_Release(This->clipper);

    This->clipper = clipper;
    return DD_OK;
}

static HRESULT WINAPI dds_SetColorKey(SURFACE* This, DWORD flags, LPDDCOLORKEY key)
{
    if (flags & DDCKEY_SRCBLT)
    {
        This->has_colorkey = key != NULL;
        This->colorkey = key ? key->dwColorSpaceLowValue : 0;
    }

    return DD_OK;
}

static HRESULT WINAPI dds_SetOverlayPosition(SURFACE* This, LONG x, LONG y) { return DD_STUB; }
static HRESULT WINAPI dds_SetPalette(SURFACE* This, void* p) { return DD_STUB; }
static HRESULT WINAPI dds_UpdateOverlay(SURFACE* This, LPRECT a, void* b, LPRECT c, DWORD d, void* e) { return DD_STUB; }
static HRESULT WINAPI dds_UpdateOverlayDisplay(SURFACE* This, DWORD f) { return DD_STUB; }
static HRESULT WINAPI dds_UpdateOverlayZOrder(SURFACE* This, DWORD f, void* s) { return DD_STUB; }

static HRESULT WINAPI dds_GetDDInterface(SURFACE* This, void** out)
{
    if (out)
        *out = NULL;

    return DD_STUB;
}

static HRESULT WINAPI dds_PageLock(SURFACE* This, DWORD f) { return DD_OK; }
static HRESULT WINAPI dds_PageUnlock(SURFACE* This, DWORD f) { return DD_OK; }
static HRESULT WINAPI dds_SetSurfaceDesc(SURFACE* This, void* d, DWORD f) { return DD_STUB; }
static HRESULT WINAPI dds_SetPrivateData(SURFACE* This, REFGUID g, void* d, DWORD s, DWORD f) { return DD_STUB; }
static HRESULT WINAPI dds_GetPrivateData(SURFACE* This, REFGUID g, void* d, LPDWORD s) { return DD_STUB; }
static HRESULT WINAPI dds_FreePrivateData(SURFACE* This, REFGUID g) { return DD_STUB; }

static HRESULT WINAPI dds_GetUniquenessValue(SURFACE* This, LPDWORD v)
{
    if (v)
        *v = 0;

    return DD_OK;
}

static HRESULT WINAPI dds_ChangeUniquenessValue(SURFACE* This) { return DD_OK; }
static HRESULT WINAPI dds_SetPriority(SURFACE* This, DWORD p) { return DD_STUB; }
static HRESULT WINAPI dds_GetPriority(SURFACE* This, LPDWORD p) { return DD_STUB; }
static HRESULT WINAPI dds_SetLOD(SURFACE* This, DWORD l) { return DD_STUB; }
static HRESULT WINAPI dds_GetLOD(SURFACE* This, LPDWORD l) { return DD_STUB; }

/* -------------------------------------------------------------------------
 * IDirectDrawClipper
 */

static HRESULT WINAPI ddc_QueryInterface(CLIPPER* This, REFIID riid, void** obj)
{
    if (!obj)
        return E_POINTER;

    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IDirectDrawClipper))
    {
        InterlockedIncrement(&This->ref);
        *obj = This;
        return S_OK;
    }

    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI ddc_AddRef(CLIPPER* This)
{
    return InterlockedIncrement(&This->ref);
}

static ULONG WINAPI ddc_Release(CLIPPER* This)
{
    LONG ref = InterlockedDecrement(&This->ref);

    if (ref == 0)
        free(This);

    return ref;
}

static HRESULT WINAPI ddc_GetClipList(CLIPPER* This, LPRECT r, LPRGNDATA d, LPDWORD s) { return DDERR_NOCLIPLIST; }

static HRESULT WINAPI ddc_GetHWnd(CLIPPER* This, HWND* hwnd)
{
    if (!hwnd)
        return DDERR_INVALIDPARAMS;

    *hwnd = This->hwnd;
    return DD_OK;
}

static HRESULT WINAPI ddc_Initialize(CLIPPER* This, void* dd, DWORD f) { return DDERR_ALREADYINITIALIZED; }

static HRESULT WINAPI ddc_IsClipListChanged(CLIPPER* This, BOOL* changed)
{
    if (changed)
        *changed = FALSE;

    return DD_OK;
}

static HRESULT WINAPI ddc_SetClipList(CLIPPER* This, LPRGNDATA d, DWORD f) { return DD_OK; }

static HRESULT WINAPI ddc_SetHWnd(CLIPPER* This, DWORD flags, HWND hwnd)
{
    This->hwnd = hwnd;
    return DD_OK;
}

static CLIPPER* dd_new_clipper()
{
    CLIPPER* c = calloc(1, sizeof(*c));

    if (c)
    {
        c->lpVtbl = g_ddc_vtbl;
        c->ref = 1;
    }

    return c;
}

/* -------------------------------------------------------------------------
 * IDirectDraw7 (and IDirectDraw for DirectDrawCreate)
 */

static HRESULT WINAPI dd_QueryInterface(DDOBJ* This, REFIID riid, void** obj);

static ULONG WINAPI dd_AddRef(DDOBJ* This)
{
    return InterlockedIncrement(&This->ref);
}

static ULONG WINAPI dd_Release(DDOBJ* This)
{
    LONG ref = InterlockedDecrement(&This->ref);

    if (ref == 0)
        free(This);

    return ref;
}

static HRESULT WINAPI dd_Compact(DDOBJ* This) { return DD_OK; }

static HRESULT WINAPI dd_CreateClipper(DDOBJ* This, DWORD flags, CLIPPER** out, IUnknown* outer)
{
    if (!out)
        return DDERR_INVALIDPARAMS;

    *out = dd_new_clipper();
    return *out ? DD_OK : DDERR_OUTOFMEMORY;
}

static HRESULT WINAPI dd_CreatePalette(DDOBJ* This, DWORD f, LPPALETTEENTRY e, void** out, IUnknown* outer)
{
    if (out)
        *out = NULL;

    return DD_STUB;
}

static HRESULT WINAPI dd_CreateSurface(DDOBJ* This, LPDDSURFACEDESC2 desc, SURFACE** out, IUnknown* outer)
{
    if (!desc || !out)
        return DDERR_INVALIDPARAMS;

    *out = NULL;

    SURFACE* s = calloc(1, sizeof(*s));

    if (!s)
        return DDERR_OUTOFMEMORY;

    s->lpVtbl = g_dds_vtbl;
    s->ref = 1;
    s->caps = (desc->dwFlags & DDSD_CAPS) ? desc->ddsCaps.dwCaps : DDSCAPS_OFFSCREENPLAIN;

    if (s->caps & DDSCAPS_PRIMARYSURFACE)
    {
        s->primary = TRUE;
        s->width = g_ddraw.width ? g_ddraw.width : GetSystemMetrics(SM_CXSCREEN);
        s->height = g_ddraw.height ? g_ddraw.height : GetSystemMetrics(SM_CYSCREEN);
        s->bpp = g_ddraw.bpp ? g_ddraw.bpp : 32;
        s->caps |= DDSCAPS_VISIBLE | DDSCAPS_FRONTBUFFER | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    }
    else
    {
        s->width = desc->dwWidth;
        s->height = desc->dwHeight;
        s->bpp = (desc->dwFlags & DDSD_PIXELFORMAT) && desc->ddpfPixelFormat.dwRGBBitCount ?
            (int)desc->ddpfPixelFormat.dwRGBBitCount : (g_ddraw.bpp ? g_ddraw.bpp : 32);

        if (!(s->caps & DDSCAPS_SYSTEMMEMORY))
            s->caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    }

    if (desc->dwFlags & DDSD_CKSRCBLT)
    {
        s->has_colorkey = TRUE;
        s->colorkey = desc->ddckCKSrcBlt.dwColorSpaceLowValue;
    }

    /* the game's own surfaces are 16 bit; the primary only presents them */
    if (s->width <= 0 || s->height <= 0 || (s->primary ? s->bpp != 16 && s->bpp != 32 : s->bpp != 16))
    {
        poqhd_log("ddraw: CreateSurface %dx%d %dbpp caps %08X unsupported\n", s->width, s->height, s->bpp, (unsigned)s->caps);
        free(s);
        return DDERR_INVALIDPIXELFORMAT;
    }

    s->pitch = ((s->width * (s->bpp / 8)) + 15) & ~15;
    s->surface = VirtualAlloc(NULL, (SIZE_T)s->pitch * (s->height + 1), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    if (!s->surface)
    {
        free(s);
        return DDERR_OUTOFMEMORY;
    }

    if (g_surface_log < 64)
    {
        g_surface_log++;
        poqhd_log("ddraw: surface %dx%d %dbpp caps %08X%s\n", s->width, s->height, s->bpp, (unsigned)s->caps,
            s->has_colorkey ? " keyed" : "");
    }

    if (s->primary)
    {
        EnterCriticalSection(&g_ddraw.cs);
        g_ddraw.primary = s;
        LeaveCriticalSection(&g_ddraw.cs);
    }
    else
        draw_surface_made(s);

    *out = s;
    return DD_OK;
}

static HRESULT WINAPI dd_DuplicateSurface(DDOBJ* This, void* s, void** out) { return DD_STUB; }

static const int MODES[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 1024 },
    { 1600, 900 }, { 1705, 960 }, { 1920, 1080 }, { 2560, 1440 }, { 3200, 1800 }, { 3840, 2160 } };

static HRESULT WINAPI dd_EnumDisplayModes(DDOBJ* This, DWORD flags, LPDDSURFACEDESC2 filter, LPVOID ctx,
    LPDDENUMMODESCALLBACK2 cb)
{
    if (!cb)
        return DDERR_INVALIDPARAMS;

    static const int BPPS[] = { 16, 32 };

    for (int b = 0; b < 2; b++)
    {
        for (int i = 0; i < (int)(sizeof(MODES) / sizeof(MODES[0])); i++)
        {
            DDSURFACEDESC2 d;
            memset(&d, 0, sizeof(d));
            d.dwSize = sizeof(d);
            d.dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
            d.dwWidth = MODES[i][0];
            d.dwHeight = MODES[i][1];
            d.lPitch = MODES[i][0] * BPPS[b] / 8;
            d.dwRefreshRate = 60;
            dd_pixel_format(&d.ddpfPixelFormat, BPPS[b]);

            if (filter && (filter->dwFlags & DDSD_WIDTH) && filter->dwWidth != d.dwWidth)
                continue;

            if (filter && (filter->dwFlags & DDSD_HEIGHT) && filter->dwHeight != d.dwHeight)
                continue;

            if (cb(&d, ctx) == DDENUMRET_CANCEL)
                return DD_OK;
        }
    }

    return DD_OK;
}

static HRESULT WINAPI dd_EnumSurfaces(DDOBJ* This, DWORD f, void* d, void* ctx, void* cb) { return DD_STUB; }
static HRESULT WINAPI dd_FlipToGDISurface(DDOBJ* This) { return DD_OK; }

static HRESULT WINAPI dd_GetCaps(DDOBJ* This, LPDDCAPS drv, LPDDCAPS hel)
{
    /* the values cnc-ddraw reported, the game was tested with them */
    if (drv)
    {
        DWORD size = drv->dwSize ? drv->dwSize : sizeof(DDCAPS);

        if (size > sizeof(DDCAPS))
            size = sizeof(DDCAPS);

        memset(drv, 0, size);
        drv->dwSize = size;
        drv->dwCaps = DDCAPS_BLT | DDCAPS_PALETTE | DDCAPS_BLTCOLORFILL | DDCAPS_BLTSTRETCH | DDCAPS_CANCLIP |
            DDCAPS_CANBLTSYSMEM | DDCAPS_CANCLIPSTRETCHED | DDCAPS_COLORKEY;
        drv->dwCaps2 = DDCAPS2_NOPAGELOCKREQUIRED | DDCAPS2_WIDESURFACES;
        drv->dwCKeyCaps = DDCKEYCAPS_SRCBLT | DDCKEYCAPS_SRCBLTCLRSPACE;
        drv->dwFXCaps = DDFXCAPS_BLTMIRRORLEFTRIGHT | DDFXCAPS_BLTMIRRORUPDOWN;
        drv->dwPalCaps = DDPCAPS_8BIT | DDPCAPS_PRIMARYSURFACE;
        drv->dwVidMemTotal = 16777216;
        drv->dwVidMemFree = 16777216;
        drv->ddsOldCaps.dwCaps = DDSCAPS_BACKBUFFER | DDSCAPS_COMPLEX | DDSCAPS_FLIP | DDSCAPS_FRONTBUFFER |
            DDSCAPS_OFFSCREENPLAIN | DDSCAPS_PRIMARYSURFACE | DDSCAPS_VIDEOMEMORY | DDSCAPS_OWNDC |
            DDSCAPS_LOCALVIDMEM | DDSCAPS_NONLOCALVIDMEM;
    }

    if (hel)
    {
        DWORD size = hel->dwSize ? hel->dwSize : sizeof(DDCAPS);

        if (size > sizeof(DDCAPS))
            size = sizeof(DDCAPS);

        memset(hel, 0, size);
        hel->dwSize = size;
    }

    return DD_OK;
}

static HRESULT WINAPI dd_GetDisplayMode(DDOBJ* This, LPDDSURFACEDESC2 desc)
{
    if (!desc)
        return DDERR_INVALIDPARAMS;

    DWORD size = desc->dwSize == sizeof(DDSURFACEDESC) ? sizeof(DDSURFACEDESC) : sizeof(DDSURFACEDESC2);
    int bpp = g_ddraw.bpp ? g_ddraw.bpp : 32;

    memset(desc, 0, size);
    desc->dwSize = size;
    desc->dwFlags = DDSD_WIDTH | DDSD_HEIGHT | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
    desc->dwWidth = g_ddraw.width ? g_ddraw.width : GetSystemMetrics(SM_CXSCREEN);
    desc->dwHeight = g_ddraw.height ? g_ddraw.height : GetSystemMetrics(SM_CYSCREEN);
    desc->lPitch = desc->dwWidth * bpp / 8;
    desc->dwRefreshRate = 60;
    dd_pixel_format(&desc->ddpfPixelFormat, bpp);
    return DD_OK;
}

static HRESULT WINAPI dd_GetFourCCCodes(DDOBJ* This, LPDWORD n, LPDWORD codes)
{
    if (n)
        *n = 0;

    return DD_OK;
}

static HRESULT WINAPI dd_GetGDISurface(DDOBJ* This, void** out)
{
    if (!out)
        return DDERR_INVALIDPARAMS;

    *out = g_ddraw.primary;

    if (!g_ddraw.primary)
        return DDERR_NOTFOUND;

    InterlockedIncrement(&g_ddraw.primary->ref);
    return DD_OK;
}

static HRESULT WINAPI dd_GetMonitorFrequency(DDOBJ* This, LPDWORD f)
{
    if (f)
        *f = 60;

    return DD_OK;
}

static HRESULT WINAPI dd_GetScanLine(DDOBJ* This, LPDWORD l) { return DDERR_UNSUPPORTED; }

static HRESULT WINAPI dd_GetVerticalBlankStatus(DDOBJ* This, LPBOOL b)
{
    if (b)
        *b = TRUE;

    return DD_OK;
}

static HRESULT WINAPI dd_Initialize(DDOBJ* This, GUID* g) { return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI dd_RestoreDisplayMode(DDOBJ* This) { return DD_OK; }

static HRESULT WINAPI dd_SetCooperativeLevel(DDOBJ* This, HWND hwnd, DWORD flags)
{
    poqhd_log("ddraw: SetCooperativeLevel(%p, %08X)\n", hwnd, (unsigned)flags);
    core_set_window(hwnd, (flags & DDSCL_EXCLUSIVE) != 0);
    return DD_OK;
}

static HRESULT WINAPI dd_SetDisplayMode7(DDOBJ* This, DWORD w, DWORD h, DWORD bpp, DWORD refresh, DWORD flags)
{
    poqhd_log("ddraw: SetDisplayMode(%u, %u, %u)\n", (unsigned)w, (unsigned)h, (unsigned)bpp);
    poqhd_size_commit((int)w, (int)h);

    if (bpp != 16 && bpp != 32)
        return DDERR_INVALIDMODE;

    core_set_mode(w, h, bpp);
    return DD_OK;
}

static HRESULT WINAPI dd_SetDisplayMode1(DDOBJ* This, DWORD w, DWORD h, DWORD bpp)
{
    return dd_SetDisplayMode7(This, w, h, bpp, 0, 0);
}

static HRESULT WINAPI dd_WaitForVerticalBlank(DDOBJ* This, DWORD f, HANDLE e) { return DD_OK; }

static HRESULT WINAPI dd_GetAvailableVidMem(DDOBJ* This, LPDDSCAPS2 caps, LPDWORD total, LPDWORD free_mem)
{
    if (total)
        *total = 256 * 1024 * 1024;

    if (free_mem)
        *free_mem = 256 * 1024 * 1024;

    return DD_OK;
}

static HRESULT WINAPI dd_GetSurfaceFromDC(DDOBJ* This, HDC dc, void** out) { return DDERR_NOTFOUND; }
static HRESULT WINAPI dd_RestoreAllSurfaces(DDOBJ* This) { return DD_OK; }
static HRESULT WINAPI dd_TestCooperativeLevel(DDOBJ* This) { return DD_OK; }

static HRESULT WINAPI dd_GetDeviceIdentifier(DDOBJ* This, LPDDDEVICEIDENTIFIER2 id, DWORD flags)
{
    if (!id)
        return DDERR_INVALIDPARAMS;

    memset(id, 0, sizeof(*id));
    strcpy(id->szDriver, "poqhd");
    strcpy(id->szDescription, "PoqHD Direct3D 11");
    return DD_OK;
}

static HRESULT WINAPI dd_StartModeTest(DDOBJ* This, LPSIZE m, DWORD n, DWORD f) { return DD_STUB; }
static HRESULT WINAPI dd_EvaluateMode(DDOBJ* This, DWORD f, DWORD* t) { return DD_STUB; }

static DDOBJ* dd_new(void** vtbl)
{
    DDOBJ* dd = calloc(1, sizeof(*dd));

    if (dd)
    {
        dd->lpVtbl = vtbl;
        dd->ref = 1;
    }

    return dd;
}

static HRESULT WINAPI dd_QueryInterface(DDOBJ* This, REFIID riid, void** obj)
{
    if (!obj)
        return E_POINTER;

    *obj = NULL;

    if (IsEqualGUID(riid, &IID_IUnknown) ||
        (IsEqualGUID(riid, &IID_IDirectDraw) && This->lpVtbl == g_dd1_vtbl) ||
        (IsEqualGUID(riid, &IID_IDirectDraw7) && This->lpVtbl == g_dd7_vtbl))
    {
        InterlockedIncrement(&This->ref);
        *obj = This;
        return S_OK;
    }

    if (IsEqualGUID(riid, &IID_IDirectDraw))
        *obj = dd_new(g_dd1_vtbl);
    else if (IsEqualGUID(riid, &IID_IDirectDraw2) || IsEqualGUID(riid, &IID_IDirectDraw4) ||
        IsEqualGUID(riid, &IID_IDirectDraw7))
        *obj = dd_new(g_dd7_vtbl);
    else
        return E_NOINTERFACE;

    return *obj ? S_OK : E_OUTOFMEMORY;
}

/* -------------------------------------------------------------------------
 * vtables
 */

static void dd_build_vtables()
{
    void* dd[] = {
        dd_QueryInterface, dd_AddRef, dd_Release, dd_Compact, dd_CreateClipper, dd_CreatePalette, dd_CreateSurface,
        dd_DuplicateSurface, dd_EnumDisplayModes, dd_EnumSurfaces, dd_FlipToGDISurface, dd_GetCaps, dd_GetDisplayMode,
        dd_GetFourCCCodes, dd_GetGDISurface, dd_GetMonitorFrequency, dd_GetScanLine, dd_GetVerticalBlankStatus,
        dd_Initialize, dd_RestoreDisplayMode, dd_SetCooperativeLevel, dd_SetDisplayMode7, dd_WaitForVerticalBlank,
        dd_GetAvailableVidMem, dd_GetSurfaceFromDC, dd_RestoreAllSurfaces, dd_TestCooperativeLevel,
        dd_GetDeviceIdentifier, dd_StartModeTest, dd_EvaluateMode };

    memcpy(g_dd7_vtbl, dd, sizeof(g_dd7_vtbl));
    memcpy(g_dd1_vtbl, dd, sizeof(g_dd1_vtbl));
    g_dd1_vtbl[21] = dd_SetDisplayMode1;

    void* dds[] = {
        dds_QueryInterface, dds_AddRef, dds_Release, dds_AddAttachedSurface, dds_AddOverlayDirtyRect, dds_Blt,
        dds_BltBatch, dds_BltFast, dds_DeleteAttachedSurface, dds_EnumAttachedSurfaces, dds_EnumOverlayZOrders,
        dds_Flip, dds_GetAttachedSurface, dds_GetBltStatus, dds_GetCaps, dds_GetClipper, dds_GetColorKey, dds_GetDC,
        dds_GetFlipStatus, dds_GetOverlayPosition, dds_GetPalette, dds_GetPixelFormat, dds_GetSurfaceDesc,
        dds_Initialize, dds_IsLost, dds_Lock, dds_ReleaseDC, dds_Restore, dds_SetClipper, dds_SetColorKey,
        dds_SetOverlayPosition, dds_SetPalette, dds_Unlock, dds_UpdateOverlay, dds_UpdateOverlayDisplay,
        dds_UpdateOverlayZOrder, dds_GetDDInterface, dds_PageLock, dds_PageUnlock, dds_SetSurfaceDesc,
        dds_SetPrivateData, dds_GetPrivateData, dds_FreePrivateData, dds_GetUniquenessValue,
        dds_ChangeUniquenessValue, dds_SetPriority, dds_GetPriority, dds_SetLOD, dds_GetLOD };

    memcpy(g_dds_vtbl, dds, sizeof(g_dds_vtbl));

    void* ddc[] = {
        ddc_QueryInterface, ddc_AddRef, ddc_Release, ddc_GetClipList, ddc_GetHWnd, ddc_Initialize,
        ddc_IsClipListChanged, ddc_SetClipList, ddc_SetHWnd };

    memcpy(g_ddc_vtbl, ddc, sizeof(g_ddc_vtbl));
}

/* -------------------------------------------------------------------------
 * exports
 */

static void dd_first_use()
{
    static BOOL done;

    if (done)
        return;

    done = TRUE;
    dd_build_vtables();

    /* every game module is loaded by now */
    core_hook_all();
    poqhd_init();
}

HRESULT WINAPI DirectDrawCreate(GUID* guid, LPDIRECTDRAW* out, IUnknown* outer)
{
    dd_first_use();

    if (!out)
        return DDERR_INVALIDPARAMS;

    *out = (LPDIRECTDRAW)dd_new(g_dd1_vtbl);
    return *out ? DD_OK : DDERR_OUTOFMEMORY;
}

HRESULT WINAPI DirectDrawCreateEx(GUID* guid, LPVOID* out, REFIID iid, IUnknown* outer)
{
    dd_first_use();

    if (!out)
        return DDERR_INVALIDPARAMS;

    *out = dd_new(g_dd7_vtbl);
    return *out ? DD_OK : DDERR_OUTOFMEMORY;
}

HRESULT WINAPI DirectDrawCreateClipper(DWORD flags, LPDIRECTDRAWCLIPPER* out, IUnknown* outer)
{
    dd_first_use();

    if (!out)
        return DDERR_INVALIDPARAMS;

    *out = (LPDIRECTDRAWCLIPPER)dd_new_clipper();
    return *out ? DD_OK : DDERR_OUTOFMEMORY;
}

HRESULT WINAPI DirectDrawEnumerateA(LPDDENUMCALLBACKA cb, LPVOID ctx)
{
    if (cb)
        cb(NULL, "Primary Display Driver", "display", ctx);

    return DD_OK;
}

HRESULT WINAPI DirectDrawEnumerateW(LPDDENUMCALLBACKW cb, LPVOID ctx)
{
    if (cb)
        cb(NULL, L"Primary Display Driver", L"display", ctx);

    return DD_OK;
}

HRESULT WINAPI DirectDrawEnumerateExA(LPDDENUMCALLBACKEXA cb, LPVOID ctx, DWORD flags)
{
    if (cb)
        cb(NULL, "Primary Display Driver", "display", ctx, NULL);

    return DD_OK;
}

HRESULT WINAPI DirectDrawEnumerateExW(LPDDENUMCALLBACKEXW cb, LPVOID ctx, DWORD flags)
{
    if (cb)
        cb(NULL, L"Primary Display Driver", L"display", ctx, NULL);

    return DD_OK;
}
