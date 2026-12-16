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
#include <emmintrin.h>
#include <stdio.h>
#include <string.h>
#include "core.h"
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

static void* g_dd1_vtbl[22];
static void* g_dd7_vtbl[30];
static void* g_dds_vtbl[49];

BOOL dd_is_surface(void* p)
{
    return p && !IsBadReadPtr(p, sizeof(SURFACE)) && ((SURFACE*)p)->lpVtbl == g_dds_vtbl;
}
static void* g_ddc_vtbl[9];

static int g_surface_log;

/* live surfaces, to find one from a pixel pointer handed out by Lock */
#define MAX_SURFACES 512
static SURFACE* g_surfaces[MAX_SURFACES];
static CRITICAL_SECTION g_surfaces_cs;
static BOOL g_surfaces_init;

static void dd_register(SURFACE* s, BOOL add)
{
    if (!g_surfaces_init)
    {
        InitializeCriticalSection(&g_surfaces_cs);
        g_surfaces_init = TRUE;
    }

    EnterCriticalSection(&g_surfaces_cs);

    for (int i = 0; i < MAX_SURFACES; i++)
    {
        if (add ? !g_surfaces[i] : g_surfaces[i] == s)
        {
            g_surfaces[i] = add ? s : NULL;
            break;
        }
    }

    LeaveCriticalSection(&g_surfaces_cs);
}

SURFACE* core_surface_from_bits(const void* p)
{
    SURFACE* found = NULL;

    if (!g_surfaces_init)
        return NULL;

    EnterCriticalSection(&g_surfaces_cs);

    for (int i = 0; i < MAX_SURFACES && !found; i++)
    {
        SURFACE* s = g_surfaces[i];

        if (s && (const BYTE*)p >= s->surface && (const BYTE*)p < s->surface + (size_t)s->pitch * s->height)
            found = s;
    }

    LeaveCriticalSection(&g_surfaces_cs);
    return found;
}

/* light records for a 16 bit surface, one WORD per pixel of its pitch */
BOOL core_surface_light_alloc(SURFACE* s)
{
    if (s->lt_expect)
        return TRUE;

    if (s->bpp != 16)
        return FALSE;

    size_t n = (size_t)(s->pitch / 2) * s->height;

    s->lt_expect = malloc(n * 2);
    s->lt_unlit = malloc(n * 2);
    s->lt_level = malloc(n * 2);

    if (!s->lt_expect || !s->lt_unlit || !s->lt_level)
    {
        free(s->lt_expect);
        free(s->lt_unlit);
        free(s->lt_level);
        s->lt_expect = s->lt_unlit = s->lt_level = NULL;
        return FALSE;
    }

    for (size_t i = 0; i < n; i++)
        s->lt_level[i] = LIGHT_NONE;

    return TRUE;
}

/* the renderer must not GPU light pixels of the primary written by anything but the frame copy */
static void dd_gl_invalidate(SURFACE* s, const RECT* rc)
{
    if (!s->primary || !s->gl || !s->gl_valid)
        return;

    if (!rc)
    {
        s->gl_valid = FALSE;
        return;
    }

    RECT r = { 0, 0, s->width, s->height };
    IntersectRect(&r, &r, rc);

    for (int y = r.top; y < r.bottom; y++)
        for (int x = r.left; x < r.right; x++)
            s->gl[y * s->width + x] = (DWORD)LIGHT_NONE << 16;
}
/*
 * The same for the frame's records: the game drawing on the primary itself
 * (not the frame copy) changes the latest frame, whose records were taken with
 * it; there they no longer say what is drawn. All of it: no records (the GPU
 * shows the frame as it is); a part: the frame shows through there.
 */
static void dd_hd_invalidate(SURFACE* s, const RECT* rc)
{
    if (!s->primary || s->slot_count <= 0)
        return;

    EnterCriticalSection(&g_ddraw.cs);

    POQHD_ART_LIST* l = s->slot_latest >= 0 ? s->slot_hd[s->slot_latest] : NULL;

    if (l && l->n)
    {
        RECT r = { 0, 0, (LONG)s->width, (LONG)s->height };

        if (rc)
            IntersectRect(&r, &r, rc);

        if (r.left <= 0 && r.top <= 0 && r.right >= (LONG)s->width && r.bottom >= (LONG)s->height)
            l->n = 0;
        else if (!IsRectEmpty(&r))
            poqhd_hdart_list_other(l, s->width, s->height, r);
    }

    LeaveCriticalSection(&g_ddraw.cs);
}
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
 * blitter
 */

static DWORD dd_get(SURFACE* s, int x, int y)
{
    BYTE* p = s->surface + y * s->pitch;
    return s->bpp == 16 ? ((WORD*)p)[x] : ((DWORD*)p)[x];
}

static DWORD dd_convert(DWORD c, int from, int to)
{
    if (from == to)
        return c;

    if (from == 16)
    {
        DWORD r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
        return (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
    }

    return ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
}

typedef struct
{
    BYTE* dst;
    int dst_pitch;
    const BYTE* src;
    int src_pitch;
    int w;

    /* GPU light: the source's light records and the primary's light buffer, both from (0, 0) of the copy */
    const WORD* lt_expect;
    const WORD* lt_unlit;
    const WORD* lt_level;
    int lt_pitch;           /* in pixels */
    DWORD* gl;
    int gl_pitch;           /* in pixels */
} CONVERTJOB;

/* RGB565 rows to X8R8G8B8, the same expansion as dd_convert; 8 pixels at a time */
static void dd_convert_rows(void* ctx, int begin, int end)
{
    CONVERTJOB* j = ctx;
    const __m128i m5 = _mm_set1_epi16(0x1F), m6 = _mm_set1_epi16(0x3F);
    const __m128i none = _mm_set1_epi16((short)LIGHT_NONE), zero = _mm_setzero_si128();

    for (int y = begin; y < end; y++)
    {
        const WORD* s = (const WORD*)(j->src + y * j->src_pitch);
        DWORD* d = (DWORD*)(j->dst + y * j->dst_pitch);
        BOOL d_aligned = ((ULONG_PTR)d & 15) == 0;
        int x = 0;

        for (; x + 8 <= j->w; x += 8)
        {
            __m128i c = _mm_loadu_si128((const __m128i*)(s + x));
            __m128i r = _mm_srli_epi16(c, 11);
            __m128i g = _mm_and_si128(_mm_srli_epi16(c, 5), m6);
            __m128i b = _mm_and_si128(c, m5);

            r = _mm_or_si128(_mm_slli_epi16(r, 3), _mm_srli_epi16(r, 2));
            g = _mm_or_si128(_mm_slli_epi16(g, 2), _mm_srli_epi16(g, 4));
            b = _mm_or_si128(_mm_slli_epi16(b, 3), _mm_srli_epi16(b, 2));

            /* bytes B, G, R, 0 */
            __m128i bg = _mm_or_si128(b, _mm_slli_epi16(g, 8));

            /* the primary is only read by the renderer: past the caches */
            if (d_aligned)
            {
                _mm_stream_si128((__m128i*)(d + x), _mm_unpacklo_epi16(bg, r));
                _mm_stream_si128((__m128i*)(d + x + 4), _mm_unpackhi_epi16(bg, r));
            }
            else
            {
                _mm_storeu_si128((__m128i*)(d + x), _mm_unpacklo_epi16(bg, r));
                _mm_storeu_si128((__m128i*)(d + x + 4), _mm_unpackhi_epi16(bg, r));
            }
        }

        for (; x < j->w; x++)
        {
            DWORD c = s[x];
            DWORD r = (c >> 11) & 0x1F, g = (c >> 5) & 0x3F, b = c & 0x1F;
            d[x] = (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
        }

        if (j->gl)
        {
            const WORD* e = j->lt_expect + y * j->lt_pitch;
            const WORD* u = j->lt_unlit + y * j->lt_pitch;
            const WORD* l = j->lt_level + y * j->lt_pitch;
            DWORD* g = j->gl + y * j->gl_pitch;
            BOOL g_aligned = ((ULONG_PTR)g & 15) == 0;

            /* still exactly what the light pass wrote: let the GPU light it at full precision */
            x = 0;

            for (; x + 8 <= j->w; x += 8)
            {
                __m128i sv = _mm_loadu_si128((const __m128i*)(s + x));
                __m128i ev = _mm_loadu_si128((const __m128i*)(e + x));
                __m128i uv = _mm_loadu_si128((const __m128i*)(u + x));
                __m128i lv = _mm_loadu_si128((const __m128i*)(l + x));

                /* lit: level recorded and the pixel unchanged since */
                __m128i lit = _mm_andnot_si128(_mm_cmpeq_epi16(lv, none), _mm_cmpeq_epi16(sv, ev));
                __m128i lo = _mm_unpacklo_epi16(lit, lit), hi = _mm_unpackhi_epi16(lit, lit);
                __m128i rec_lo = _mm_unpacklo_epi16(uv, lv), rec_hi = _mm_unpackhi_epi16(uv, lv);
                __m128i off_lo = _mm_unpacklo_epi16(zero, none), off_hi = _mm_unpackhi_epi16(zero, none);

                __m128i out_lo = _mm_or_si128(_mm_and_si128(lo, rec_lo), _mm_andnot_si128(lo, off_lo));
                __m128i out_hi = _mm_or_si128(_mm_and_si128(hi, rec_hi), _mm_andnot_si128(hi, off_hi));

                if (g_aligned)
                {
                    _mm_stream_si128((__m128i*)(g + x), out_lo);
                    _mm_stream_si128((__m128i*)(g + x + 4), out_hi);
                }
                else
                {
                    _mm_storeu_si128((__m128i*)(g + x), out_lo);
                    _mm_storeu_si128((__m128i*)(g + x + 4), out_hi);
                }
            }

            for (; x < j->w; x++)
                g[x] = l[x] != LIGHT_NONE && s[x] == e[x] ? (DWORD)u[x] | ((DWORD)l[x] << 16) : (DWORD)LIGHT_NONE << 16;
        }
    }

    _mm_sfence();
}
typedef struct
{
    SURFACE* dst;
    RECT d;                 /* full destination rectangle (defines the scale) */
    const BYTE* sbase;      /* source rectangle's first pixel */
    int spitch;
    int sw, sh;
    int x0, x1, y0;         /* destination area actually written */
} STRETCHJOB;

static inline DWORD dd_lerp565(DWORD a, DWORD b, int f)    /* f 0..256 */
{
    DWORD ar = a >> 11, ag = (a >> 5) & 63, ab = a & 31;
    DWORD br = b >> 11, bg = (b >> 5) & 63, bb = b & 31;
    DWORD r = (ar * (256 - f) + br * f + 128) >> 8;
    DWORD g = (ag * (256 - f) + bg * f + 128) >> 8;
    DWORD bl = (ab * (256 - f) + bb * f + 128) >> 8;
    return (r << 11) | (g << 5) | bl;
}

static inline DWORD dd_lerp888(DWORD a, DWORD b, int f)
{
    DWORD rb = (((a & 0xFF00FF) * (256 - f) + (b & 0xFF00FF) * f + 0x800080) >> 8) & 0xFF00FF;
    DWORD g = (((a & 0x00FF00) * (256 - f) + (b & 0x00FF00) * f + 0x008000) >> 8) & 0x00FF00;
    return rb | g;
}

/* bilinear stretch, pixel centres mapped onto each other */
static void dd_stretch_rows(void* ctx, int begin, int end)
{
    STRETCHJOB* j = ctx;
    int dw = j->d.right - j->d.left, dh = j->d.bottom - j->d.top;
    int bpp = j->dst->bpp;

    for (int y = j->y0 + begin; y < j->y0 + end; y++)
    {
        /* source y in 16.8 */
        int fy = (int)((((LONGLONG)(y - j->d.top) * 2 + 1) * j->sh * 256 / (2 * dh)) - 128);
        fy = max(0, min(fy, (j->sh - 1) * 256));

        int sy0 = fy >> 8, sy1 = min(sy0 + 1, j->sh - 1), wy = fy & 255;
        const BYTE* r0 = j->sbase + sy0 * j->spitch;
        const BYTE* r1 = j->sbase + sy1 * j->spitch;
        BYTE* drow = j->dst->surface + y * j->dst->pitch;

        for (int x = j->x0; x < j->x1; x++)
        {
            int fx = (int)((((LONGLONG)(x - j->d.left) * 2 + 1) * j->sw * 256 / (2 * dw)) - 128);
            fx = max(0, min(fx, (j->sw - 1) * 256));

            int sx0 = fx >> 8, sx1 = min(sx0 + 1, j->sw - 1), wx = fx & 255;

            if (bpp == 16)
            {
                DWORD t = dd_lerp565(((const WORD*)r0)[sx0], ((const WORD*)r0)[sx1], wx);
                DWORD b = dd_lerp565(((const WORD*)r1)[sx0], ((const WORD*)r1)[sx1], wx);
                ((WORD*)drow)[x] = (WORD)dd_lerp565(t, b, wy);
            }
            else
            {
                DWORD t = dd_lerp888(((const DWORD*)r0)[sx0], ((const DWORD*)r0)[sx1], wx);
                DWORD b = dd_lerp888(((const DWORD*)r1)[sx0], ((const DWORD*)r1)[sx1], wx);
                ((DWORD*)drow)[x] = dd_lerp888(t, b, wy);
            }
        }
    }
}

/* clips dst to the surface, moving src along (unscaled copies) */
static BOOL dd_clip(SURFACE* dst, RECT* d, RECT* s)
{
    if (d->left < 0) { s->left -= d->left; d->left = 0; }
    if (d->top < 0) { s->top -= d->top; d->top = 0; }
    if (d->right > dst->width) { s->right -= d->right - dst->width; d->right = dst->width; }
    if (d->bottom > dst->height) { s->bottom -= d->bottom - dst->height; d->bottom = dst->height; }

    return d->right > d->left && d->bottom > d->top && s->right > s->left && s->bottom > s->top;
}

static void dd_fill(SURFACE* dst, RECT* rc, DWORD color)
{
    RECT r = { 0, 0, dst->width, dst->height };

    if (rc)
        IntersectRect(&r, &r, rc);

    for (int y = r.top; y < r.bottom; y++)
    {
        BYTE* row = dst->surface + y * dst->pitch;

        if (dst->bpp == 16)
        {
            for (int x = r.left; x < r.right; x++)
                ((WORD*)row)[x] = (WORD)color;
        }
        else
        {
            for (int x = r.left; x < r.right; x++)
                ((DWORD*)row)[x] = color;
        }
    }
}

static void dd_copy(SURFACE* dst, RECT* d, SURFACE* src, RECT* s, BOOL keyed, DWORD key)
{
    int dw = d->right - d->left, dh = d->bottom - d->top;
    int sw = s->right - s->left, sh = s->bottom - s->top;

    if (dw == sw && dh == sh)
    {
        if (!dd_clip(dst, d, s))
            return;

        /* source rectangle must stay inside the source too */
        if (s->left < 0 || s->top < 0 || s->right > src->width || s->bottom > src->height)
        {
            RECT sc = *s;
            IntersectRect(&sc, &sc, &(RECT) { 0, 0, src->width, src->height });
            d->left += sc.left - s->left;
            d->top += sc.top - s->top;
            d->right = d->left + (sc.right - sc.left);
            d->bottom = d->top + (sc.bottom - sc.top);
            *s = sc;

            if (d->right <= d->left || d->bottom <= d->top)
                return;
        }

        int w = d->right - d->left, h = d->bottom - d->top;

        /* the game's frame: 16 bit back buffer to the 32 bit primary, every frame */
        if (!keyed && src->bpp == 16 && dst->bpp == 32)
        {
            CONVERTJOB j = {
                dst->surface + d->top * dst->pitch + d->left * 4, dst->pitch,
                src->surface + s->top * src->pitch + s->left * 2, src->pitch, w };

            BOOL light = dst->primary && src->lt_expect && src->lt_fresh && g_poqhd.light_smooth == 2;

            if (light && !dst->gl)
            {
                dst->gl = _aligned_malloc((size_t)dst->width * dst->height * 4, 64);

                if (dst->slot_count > 0)
                    dst->slot_gl[dst->slot_latest] = dst->gl;
            }

            if (light && dst->gl)
            {
                int o = s->top * (src->pitch / 2) + s->left;

                j.lt_expect = src->lt_expect + o;
                j.lt_unlit = src->lt_unlit + o;
                j.lt_level = src->lt_level + o;
                j.lt_pitch = src->pitch / 2;
                j.gl = dst->gl + d->top * dst->width + d->left;
                j.gl_pitch = dst->width;

                /* outside the copied rectangle nothing is GPU lit */
                if (d->left || d->top || w != dst->width || h != dst->height)
                {
                    for (int i = 0; i < dst->width * dst->height; i++)
                        dst->gl[i] = (DWORD)LIGHT_NONE << 16;
                }
            }

            core_parallel_for(h, dd_convert_rows, &j);

            if (dst->primary)
                dst->gl_valid = light && dst->gl;

            src->lt_fresh = FALSE;
            return;
        }

        if (!keyed && src->bpp == dst->bpp)
        {
            int bytes = dst->bpp / 8;
            BOOL backwards = src == dst && s->top < d->top;

            for (int i = 0; i < h; i++)
            {
                int y = backwards ? h - 1 - i : i;

                memmove(dst->surface + (d->top + y) * dst->pitch + d->left * bytes,
                    src->surface + (s->top + y) * src->pitch + s->left * bytes, (size_t)w * bytes);
            }

            return;
        }

        for (int y = 0; y < h; y++)
        {
            for (int x = 0; x < w; x++)
            {
                DWORD c = dd_get(src, s->left + x, s->top + y);

                if (keyed && c == key)
                    continue;

                c = dd_convert(c, src->bpp, dst->bpp);
                BYTE* row = dst->surface + (d->top + y) * dst->pitch;

                if (dst->bpp == 16)
                    ((WORD*)row)[d->left + x] = (WORD)c;
                else
                    ((DWORD*)row)[d->left + x] = c;
            }
        }

        return;
    }

    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0)
        return;

    /*
     * Stretched without a colour key (the game's mouse wheel zoom stretches
     * the back buffer onto itself): bilinear, from a copy when source and
     * destination overlap.
     */
    if (!keyed && src->bpp == dst->bpp && s->left >= 0 && s->top >= 0 && s->right <= src->width && s->bottom <= src->height)
    {
        int bytes = src->bpp / 8;
        BYTE* copy = NULL;
        STRETCHJOB j;

        j.sbase = src->surface + s->top * src->pitch + s->left * bytes;
        j.spitch = src->pitch;

        if (src == dst)
        {
            copy = malloc((size_t)sw * sh * bytes);

            if (!copy)
                return;

            for (int y = 0; y < sh; y++)
                memcpy(copy + (size_t)y * sw * bytes, j.sbase + y * src->pitch, (size_t)sw * bytes);

            j.sbase = copy;
            j.spitch = sw * bytes;
        }

        j.dst = dst;
        j.d = *d;
        j.sw = sw;
        j.sh = sh;
        j.x0 = max(d->left, 0);
        j.x1 = min(d->right, dst->width);
        j.y0 = max(d->top, 0);

        int rows = min(d->bottom, dst->height) - j.y0;

        if (j.x1 > j.x0 && rows > 0)
            core_parallel_for(rows, dd_stretch_rows, &j);

        free(copy);
        return;
    }

    /* stretched with a colour key: nearest neighbour keeps the key exact */

    for (int y = max(d->top, 0); y < min(d->bottom, dst->height); y++)
    {
        int sy = s->top + (int)((LONGLONG)(y - d->top) * sh / dh);

        if (sy < 0 || sy >= src->height)
            continue;

        BYTE* row = dst->surface + y * dst->pitch;

        for (int x = max(d->left, 0); x < min(d->right, dst->width); x++)
        {
            int sx = s->left + (int)((LONGLONG)(x - d->left) * sw / dw);

            if (sx < 0 || sx >= src->width)
                continue;

            DWORD c = dd_get(src, sx, sy);

            if (keyed && c == key)
                continue;

            c = dd_convert(c, src->bpp, dst->bpp);

            if (dst->bpp == 16)
                ((WORD*)row)[x] = (WORD)c;
            else
                ((DWORD*)row)[x] = c;
        }
    }
}

static void dd_lock_pair(SURFACE* dst)
{
    if (dst->primary)
        EnterCriticalSection(&g_ddraw.cs);
}

static void dd_unlock_pair(SURFACE* dst)
{
    if (dst->primary)
    {
        LeaveCriticalSection(&g_ddraw.cs);
        core_signal_frame();
    }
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

            /* the renderer may still be uploading one of its slots without the lock */
            for (;;)
            {
                EnterCriticalSection(&g_ddraw.cs);
                int reading = This->slot_count > 0 ? This->slot_reading : -1;
                LeaveCriticalSection(&g_ddraw.cs);

                if (reading < 0)
                    break;

                Sleep(1);
            }
        }

        if (This->clipper)
            ddc_Release(This->clipper);

        dd_register(This, FALSE);
        DeleteCriticalSection(&This->cs);
        if (This->slot_count > 0)
        {
            for (int i = 0; i < 3; i++)
            {
                VirtualFree(This->slot_bits[i], 0, MEM_RELEASE);
                _aligned_free(This->slot_gl[i]);
            }
        }
        else
        {
            VirtualFree(This->surface, 0, MEM_RELEASE);
            _aligned_free(This->gl);
        }

        free(This->hd);

        for (int i = 0; i < 3; i++)
            free(This->slot_hd[i]);

        free(This->lt_expect);
        free(This->lt_unlit);
        free(This->lt_level);
        free(This);
    }

    return ref;
}

/*
 * The game's frame: its whole 16 bit back buffer copied to the 32 bit
 * primary. Converted into a slot of the primary nobody reads, without holding
 * g_ddraw.cs, then made the latest; the renderer uploads it meanwhile from
 * another slot. Returns FALSE when the slots can not be used (caller copies
 * the usual way).
 */
static BOOL dd_present_frame(SURFACE* dst, SURFACE* src, const RECT* s)
{
    size_t bytes = (size_t)dst->pitch * (dst->height + 1);

    EnterCriticalSection(&g_ddraw.cs);

    if (dst->slot_count == 0)
    {
        dst->slot_bits[0] = dst->surface;
        dst->slot_gl[0] = dst->gl;
        dst->slot_bits[1] = VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        dst->slot_bits[2] = VirtualAlloc(NULL, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        dst->slot_gl[1] = dst->slot_gl[2] = NULL;
        dst->slot_latest = 0;
        dst->slot_reading = -1;
        dst->slot_count = dst->slot_bits[1] && dst->slot_bits[2] ? 3 : -1;

        if (dst->slot_count < 0)
        {
            if (dst->slot_bits[1])
                VirtualFree(dst->slot_bits[1], 0, MEM_RELEASE);

            if (dst->slot_bits[2])
                VirtualFree(dst->slot_bits[2], 0, MEM_RELEASE);
        }
    }

    if (dst->slot_count < 0)
    {
        LeaveCriticalSection(&g_ddraw.cs);
        return FALSE;
    }

    int w = 0;

    while (w == dst->slot_latest || w == dst->slot_reading)
        w++;

    LeaveCriticalSection(&g_ddraw.cs);

    CONVERTJOB j = { dst->slot_bits[w], dst->pitch, src->surface + s->top * src->pitch + s->left * 2, src->pitch, dst->width };
    BOOL light = src->lt_expect && src->lt_fresh && g_poqhd.light_smooth == 2;

    if (light && !dst->slot_gl[w])
        dst->slot_gl[w] = _aligned_malloc((size_t)dst->width * dst->height * 4, 64);

    light = light && dst->slot_gl[w];

    if (light)
    {
        int o = s->top * (src->pitch / 2) + s->left;

        j.lt_expect = src->lt_expect + o;
        j.lt_unlit = src->lt_unlit + o;
        j.lt_level = src->lt_level + o;
        j.lt_pitch = src->pitch / 2;
        j.gl = dst->slot_gl[w];
        j.gl_pitch = dst->width;
    }

    core_parallel_for(dst->height, dd_convert_rows, &j);

    /* the redrawn pictures on the frame go with it */
    if (src->hd && src->hd->n && s->left == 0 && s->top == 0)
    {
        if (!dst->slot_hd[w])
            dst->slot_hd[w] = malloc(sizeof(POQHD_ART_LIST));

        if (dst->slot_hd[w])
            *dst->slot_hd[w] = *src->hd;
    }
    else if (dst->slot_hd[w])
    {
        dst->slot_hd[w]->n = 0;
    }

    EnterCriticalSection(&g_ddraw.cs);
    dst->surface = dst->slot_bits[w];
    dst->gl = dst->slot_gl[w];
    dst->gl_valid = light;
    dst->slot_latest = w;
    LeaveCriticalSection(&g_ddraw.cs);

    src->lt_fresh = FALSE;
    return TRUE;
}

static HRESULT WINAPI dds_Blt(SURFACE* This, LPRECT dst_rect, SURFACE* src, LPRECT src_rect, DWORD flags, LPDDBLTFX fx)
{
    RECT d = { 0, 0, This->width, This->height };
    POQHD_TRACE("dd.Blt", src, This, dst_rect ? dst_rect->left : 0, dst_rect ? dst_rect->top : 0,
        dst_rect ? dst_rect->right - dst_rect->left : (int)This->width, dst_rect ? dst_rect->bottom - dst_rect->top : (int)This->height, flags);

    if (dst_rect)
        d = *dst_rect;

    /* the whole frame to the primary: triple buffered, see dd_present_frame */
    if (This->primary && src && src->bpp == 16 && This->bpp == 32 && !(flags & (DDBLT_KEYSRC | DDBLT_KEYSRCOVERRIDE | DDBLT_COLORFILL)) &&
        d.left == 0 && d.top == 0 && d.right == This->width && d.bottom == This->height)
    {
        RECT s = { 0, 0, src->width, src->height };

        if (src_rect)
            s = *src_rect;

        if (s.right - s.left == This->width && s.bottom - s.top == This->height && s.left >= 0 && s.top >= 0 &&
            s.right <= src->width && s.bottom <= src->height && dd_present_frame(This, src, &s))
        {
            core_signal_frame();
#ifdef POQHD_DEV
            poqhd_dev_frame();
#endif
            return DD_OK;
        }
    }
    dd_lock_pair(This);

    /* the frame copy (16 bit source, unkeyed) fills the GPU light buffer itself */
    if (!(src && src->bpp == 16 && This->bpp == 32 && !(flags & (DDBLT_KEYSRC | DDBLT_KEYSRCOVERRIDE | DDBLT_COLORFILL))))
    {
        dd_gl_invalidate(This, &d);
        dd_hd_invalidate(This, &d);
    }

    if (flags & DDBLT_COLORFILL)
    {
        if (fx)
            dd_fill(This, &d, fx->dwFillColor);

        poqhd_hdart_fill(This, &d, fx ? fx->dwFillColor : 0);
    }
    else if (src)
    {
        RECT s = { 0, 0, src->width, src->height };

        if (src_rect)
            s = *src_rect;

        BOOL keyed = FALSE;
        DWORD key = 0;

        if ((flags & DDBLT_KEYSRCOVERRIDE) && fx)
        {
            keyed = TRUE;
            key = fx->ddckSrcColorkey.dwColorSpaceLowValue;
        }
        else if ((flags & DDBLT_KEYSRC) && src->has_colorkey)
        {
            keyed = TRUE;
            key = src->colorkey;
        }

        dd_copy(This, &d, src, &s, keyed, key);
        poqhd_hdart_blt(This, &d, src, &s, keyed);
    }

    dd_unlock_pair(This);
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

    dd_lock_pair(This);

    if (!(src->bpp == 16 && This->bpp == 32 && !((flags & DDBLTFAST_SRCCOLORKEY) && src->has_colorkey)))
    {
        dd_gl_invalidate(This, &d);
        dd_hd_invalidate(This, &d);
    }

    dd_copy(This, &d, src, &s, (flags & DDBLTFAST_SRCCOLORKEY) && src->has_colorkey, src->colorkey);
    poqhd_hdart_blt(This, &d, src, &s, (flags & DDBLTFAST_SRCCOLORKEY) && src->has_colorkey);
    dd_unlock_pair(This);
    return DD_OK;
}

static HRESULT WINAPI dds_AddAttachedSurface(SURFACE* This, void* s) { return DD_STUB; }
static HRESULT WINAPI dds_AddOverlayDirtyRect(SURFACE* This, LPRECT r) { return DD_STUB; }
static HRESULT WINAPI dds_DeleteAttachedSurface(SURFACE* This, DWORD f, void* s) { return DD_STUB; }
static HRESULT WINAPI dds_EnumAttachedSurfaces(SURFACE* This, void* ctx, void* cb) { return DD_OK; }
static HRESULT WINAPI dds_EnumOverlayZOrders(SURFACE* This, DWORD f, void* ctx, void* cb) { return DD_OK; }

/* the game never flips; showing the primary is enough */
static HRESULT WINAPI dds_Flip(SURFACE* This, void* target, DWORD flags)
{
    if (This->primary)
        core_signal_frame();

    return DD_OK;
}

static HRESULT WINAPI dds_GetAttachedSurface(SURFACE* This, LPDDSCAPS2 caps, void** out)
{
    if (out)
        *out = NULL;

    return DDERR_NOTFOUND;
}

static HRESULT WINAPI dds_GetBltStatus(SURFACE* This, DWORD f) { return DD_OK; }

static HRESULT WINAPI dds_GetCaps(SURFACE* This, LPDDSCAPS2 caps)
{
    if (!caps)
        return DDERR_INVALIDPARAMS;

    memset(caps, 0, sizeof(*caps));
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

/* GDI access through a DIB copy (the game uses it only for its own screenshots) */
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

    EnterCriticalSection(&This->cs);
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
    LeaveCriticalSection(&This->cs);
    dd_gl_invalidate(This, NULL);
    dd_hd_invalidate(This, NULL);

    if (This->primary)
        core_signal_frame();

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
    dd_gl_invalidate(This, NULL);
    dd_hd_invalidate(This, NULL);

    if (This->primary)
        core_signal_frame();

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
    InitializeCriticalSection(&s->cs);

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

    if (s->width <= 0 || s->height <= 0 || (s->bpp != 16 && s->bpp != 32))
    {
        poqhd_log("ddraw: CreateSurface %dx%d %dbpp caps %08X unsupported\n", s->width, s->height, s->bpp, (unsigned)s->caps);
        DeleteCriticalSection(&s->cs);
        free(s);
        return DDERR_INVALIDPIXELFORMAT;
    }

    s->pitch = ((s->width * (s->bpp / 8)) + 15) & ~15;
    s->surface = VirtualAlloc(NULL, (SIZE_T)s->pitch * (s->height + 1), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    if (!s->surface)
    {
        DeleteCriticalSection(&s->cs);
        free(s);
        return DDERR_OUTOFMEMORY;
    }

    if (g_surface_log < 64)
    {
        g_surface_log++;
        poqhd_log("ddraw: surface %dx%d %dbpp caps %08X%s\n", s->width, s->height, s->bpp, (unsigned)s->caps,
            s->has_colorkey ? " keyed" : "");
    }

    dd_register(s, TRUE);

    if (s->primary)
    {
        EnterCriticalSection(&g_ddraw.cs);
        g_ddraw.primary = s;
        LeaveCriticalSection(&g_ddraw.cs);
    }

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
