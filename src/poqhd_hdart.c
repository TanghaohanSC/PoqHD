/*
 * PoqHD redrawn art: the menus' pictures (backgrounds, buttons, animation
 * frames) replaced by high resolution versions shipped in PoqHD\hdart.
 *
 * - Every picture the game creates from its resources while the 800x600
 *   menus are shown (CreateXBmp) is drawn onto a blank canvas and hashed; if a
 *   redrawn version exists (PoqHD\hdart\<hash>.png), the picture and its
 *   original pixels are remembered and the PNG is decoded in the background.
 * - Wherever such a picture is painted (SBMP/RTBMP Paint), the place is
 *   recorded on the destination surface; blits carry the records along, the
 *   frame copy to the primary hands them to the frame shown.
 * - The renderer draws the redrawn picture over the upscaled frame, per screen
 *   pixel only where the frame still shows the original picture's pixel: what
 *   the game drew over it (text, highlights, other pictures) stays as it is.
 * - <hash>_wide.png: a full screen background extended to the sides, drawn in
 *   the letterbox bars (instead of the blurred fill) while it is shown.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "core.h"
#include "poqhd.h"
#include "lodepng.h"

typedef int(__cdecl* CREATEXBMPPROC)(void* data, BYTE** paper);
typedef BYTE*(__cdecl* CREATESBMPPROC)(int w, int h);
typedef int(__attribute__((thiscall))* PAINTSHORTPROC)(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip);
typedef int(__attribute__((thiscall))* PAINTLONGPROC)(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip);
typedef int(__attribute__((thiscall))* PAINTNOCLIPPROC)(BYTE* self, BYTE* dst, int x, int y, DWORD flags);
typedef void*(__attribute__((thiscall))* DTORPROC)(BYTE* self, int flags);

#define KEY565 0xF81F

static CREATEXBMPPROC g_create_xbmp;
static CREATESBMPPROC g_create_sbmp;
static BOOL g_on;

/* ---- the redrawn pictures shipped ---- */

typedef struct
{
    DWORD hash;
    BYTE wide;
} AVAIL;

static AVAIL* g_avail;
static int g_avail_n;
static char g_dir[MAX_PATH];

static POQHD_ART g_art[POQHD_MAX_ART];
static LONG g_art_n;

static int hdart_find_avail(DWORD hash)
{
    int lo = 0, hi = g_avail_n - 1;

    while (lo <= hi)
    {
        int m = (lo + hi) / 2;

        if (g_avail[m].hash == hash)
            return m;

        if (g_avail[m].hash < hash)
            lo = m + 1;
        else
            hi = m - 1;
    }

    return -1;
}

static int hdart_cmp(const void* a, const void* b)
{
    DWORD x = ((const AVAIL*)a)->hash, y = ((const AVAIL*)b)->hash;
    return x < y ? -1 : x > y;
}

static void hdart_scan()
{
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    int cap = 0;

    _snprintf(pattern, sizeof(pattern), "%s\\*.png", g_dir);
    HANDLE h = FindFirstFileA(pattern, &fd);

    if (h == INVALID_HANDLE_VALUE)
        return;

    do
    {
        unsigned hash;
        char rest[16] = { 0 };

        if (sscanf(fd.cFileName, "%8X%15s", &hash, rest) < 1)
            continue;

        BOOL wide = _stricmp(rest, "_wide.png") == 0;

        if (!wide && _stricmp(rest, ".png") != 0)
            continue;

        int i = 0;

        while (i < g_avail_n && g_avail[i].hash != hash)
            i++;

        if (i == g_avail_n)
        {
            if (g_avail_n == cap)
            {
                cap = cap ? cap * 2 : 256;
                g_avail = realloc(g_avail, cap * sizeof(AVAIL));
            }

            g_avail[g_avail_n].hash = hash;
            g_avail[g_avail_n].wide = 0;
            g_avail_n++;
        }

        if (wide)
            g_avail[i].wide = 1;
    } while (FindNextFileA(h, &fd));

    FindClose(h);
    qsort(g_avail, g_avail_n, sizeof(AVAIL), hdart_cmp);
}

/* background decode of a redrawn picture */
static DWORD WINAPI hdart_load(LPVOID param)
{
    POQHD_ART* a = param;
    char path[MAX_PATH];
    unsigned w, h;
    BYTE* px = NULL;

    _snprintf(path, sizeof(path), "%s\\%08X%s.png", g_dir, (unsigned)a->hash, a->wide ? "_wide" : "");

    if (lodepng_decode32_file(&px, &w, &h, path) == 0 && px && w > 0 && h > 0)
    {
        /* the original picture's part: the middle of a wide one, at the redrawn scale */
        int hd_w = a->wide ? (int)((double)a->w * h / a->h + 0.5) : (int)w;

        a->hd = px;
        a->hd_w = (int)w;
        a->hd_h = (int)h;
        a->u0 = a->wide ? (float)(w - hd_w) / 2.0f / w : 0.0f;
        a->us = (float)hd_w / w;
        InterlockedExchange(&a->state, POQHD_ART_DECODED);
    }
    else
    {
        free(px);
        poqhd_log("hdart: %s can not be read\n", path);
        InterlockedExchange(&a->state, POQHD_ART_FAILED);
    }

    return 0;
}

POQHD_ART* poqhd_art(int i)
{
    return i >= 0 && i < g_art_n ? &g_art[i] : NULL;
}

/* ---- pictures of the game that have a redrawn version ---- */

#define PAPER_SLOTS 4096

typedef struct
{
    BYTE* paper;
    int art;
} PAPER;

static PAPER g_paper[PAPER_SLOTS];
static CRITICAL_SECTION g_cs;

static DWORD hdart_slot(BYTE* p)
{
    return ((DWORD)p >> 4) * 2654435761u >> 20;
}

static int hdart_paper_art(BYTE* p)
{
    if (!p)
        return -1;

    DWORD h = hdart_slot(p);

    for (int i = 0; i < PAPER_SLOTS; i++)
    {
        PAPER* s = &g_paper[(h + i) & (PAPER_SLOTS - 1)];

        if (s->paper == p)
            return s->art;

        if (!s->paper)
            return -1;
    }

    return -1;
}

static void hdart_paper_set(BYTE* p, int art)
{
    DWORD h = hdart_slot(p);

    for (int i = 0; i < PAPER_SLOTS; i++)
    {
        PAPER* s = &g_paper[(h + i) & (PAPER_SLOTS - 1)];

        if (s->paper == p || !s->paper || s->paper == (BYTE*)1)
        {
            s->paper = p;
            s->art = art;
            return;
        }
    }
}

static void hdart_paper_remove(BYTE* p)
{
    DWORD h = hdart_slot(p);

    for (int i = 0; i < PAPER_SLOTS; i++)
    {
        PAPER* s = &g_paper[(h + i) & (PAPER_SLOTS - 1)];

        if (s->paper == p)
        {
            s->paper = (BYTE*)1;    /* tombstone */
            return;
        }

        if (!s->paper)
            return;
    }
}

/* the picture's pixels on a canvas of its size, colour key where it is transparent; caller frees */
static WORD* hdart_pixels(BYTE* paper, int w, int h)
{
    BYTE* canvas = g_create_sbmp(w, h);

    if (!canvas)
        return NULL;

    WORD* px = *(WORD**)(canvas + 0x68);
    WORD* copy = malloc((size_t)w * h * 2);

    if (px && copy)
    {
        for (int i = 0; i < w * h; i++)
            px[i] = KEY565;

        ((PAINTSHORTPROC)(*(void***)paper)[0x10 / 4])(paper, canvas, 0, 0, 0, NULL);
        memcpy(copy, px, (size_t)w * h * 2);
    }
    else
    {
        free(copy);
        copy = NULL;
    }

    ((DTORPROC)(*(void***)canvas)[0])(canvas, 1);
    return copy;
}

DWORD poqhd_art_hash(const WORD* px, int w, int h)
{
    DWORD hash = 2166136261u;
    const BYTE* p = (const BYTE*)px;

    for (int i = 0; i < w * h * 2; i++)
        hash = (hash ^ p[i]) * 16777619u;

    hash = (hash ^ (DWORD)w) * 16777619u;
    return (hash ^ (DWORD)h) * 16777619u;
}

static int __cdecl hdart_create_xbmp(void* data, BYTE** paper)
{
    int r = g_create_xbmp(data, paper);

    /* the menus run at 800x600; the world's sprites are not looked at */
    if (!r || !paper || !*paper || g_ddraw.width > 800)
        return r;

    BYTE* p = *paper;
    int w = *(int*)(p + 0xC), h = *(int*)(p + 0x10);

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || p[0x40] != 16)
        return r;

    WORD* px = hdart_pixels(p, w, h);

    if (!px)
        return r;

    DWORD hash = poqhd_art_hash(px, w, h);
    int avail = hdart_find_avail(hash);

    if (avail < 0)
    {
        free(px);
        return r;
    }

    EnterCriticalSection(&g_cs);

    /* the same picture loaded again: one entry */
    int art = 0;

    while (art < g_art_n && g_art[art].hash != hash)
        art++;

    if (art == g_art_n && g_art_n < POQHD_MAX_ART)
    {
        POQHD_ART* a = &g_art[art];

        a->hash = hash;
        a->w = w;
        a->h = h;
        a->orig = px;
        a->wide = g_avail[avail].wide;
        px = NULL;
        InterlockedExchange(&a->state, POQHD_ART_LOADING);
        InterlockedIncrement(&g_art_n);

        HANDLE t = CreateThread(NULL, 0, hdart_load, a, 0, NULL);

        if (t)
            CloseHandle(t);
        else
            a->state = POQHD_ART_FAILED;
    }

    if (art < g_art_n)
        hdart_paper_set(p, art);

    LeaveCriticalSection(&g_cs);
    free(px);
    return r;
}

/* ---- where the pictures are painted ---- */

static PAINTSHORTPROC g_sbmp_paint, g_rtbmp_paint;
static PAINTLONGPROC g_sbmp_paint_long, g_rtbmp_paint_long;
static PAINTNOCLIPPROC g_sbmp_noclip, g_rtbmp_noclip;
static DTORPROC g_sbmp_dtor, g_rtbmp_dtor;
static PAINTSHORTPROC g_imp_paint;
static PAINTLONGPROC g_imp_paint_long;
static PAINTNOCLIPPROC g_imp_noclip;
static void* g_sbmp_vtbl;
static void* g_rtbmp_vtbl;

/* the ddraw surface behind a CDD destination */
static SURFACE* hdart_dst_surface(BYTE* dst)
{
    if (!dst || IsBadReadPtr(dst, 0x78))
        return NULL;

    SURFACE* s = *(SURFACE**)(dst + 0x74);
    return dd_is_surface(s) ? s : NULL;
}

static void hdart_rect_and(RECT* r, int x0, int y0, int x1, int y1)
{
    r->left = max(r->left, x0);
    r->top = max(r->top, y0);
    r->right = min(r->right, x1);
    r->bottom = min(r->bottom, y1);
}

/*
 * Records of the game's own offscreen buffers (SBMP canvases the menus are
 * composed on before they go to the screen), by buffer.
 */
#define BUFFER_SLOTS 1024

typedef struct
{
    BYTE* buf;
    POQHD_ART_LIST* list;
} BUFFER;

static BUFFER g_buffer[BUFFER_SLOTS];

static POQHD_ART_LIST** hdart_buffer_list(BYTE* buf, BOOL create)
{
    DWORD h = ((DWORD)buf >> 4) * 2654435761u >> 22;

    for (int i = 0; i < BUFFER_SLOTS; i++)
    {
        BUFFER* s = &g_buffer[(h + i) & (BUFFER_SLOTS - 1)];

        if (s->buf == buf)
            return &s->list;

        if (!s->buf)
        {
            if (!create)
                return NULL;

            s->buf = buf;
            s->list = NULL;
            return &s->list;
        }
    }

    return NULL;
}

static void hdart_buffer_remove(BYTE* buf)
{
    POQHD_ART_LIST** l = hdart_buffer_list(buf, FALSE);

    if (l)
    {
        free(*l);
        *l = NULL;
        /* the slot stays taken by this address; a new buffer there starts empty */
    }
}

static void hdart_list_add(POQHD_ART_LIST** lp, int w, int h, int art, int dx, int dy, RECT r)
{
    hdart_rect_and(&r, 0, 0, w, h);

    if (r.right <= r.left || r.bottom <= r.top)
        return;

    if (!*lp)
    {
        *lp = calloc(1, sizeof(POQHD_ART_LIST));

        if (!*lp)
            return;
    }

    POQHD_ART_LIST* l = *lp;
    POQHD_ART_REC n = { (short)art, 0, (short)dx, (short)dy, (short)r.left, (short)r.top, (short)r.right, (short)r.bottom };

    /*
     * Painted again at the same place (animation frames): the newest one. A
     * large picture (background) painted over smaller ones drops them.
     */
    for (int i = 0; i < l->n; i++)
    {
        POQHD_ART_REC* o = &l->r[i];

        if ((o->x0 == n.x0 && o->y0 == n.y0 && o->x1 == n.x1 && o->y1 == n.y1) ||
            (o->x0 >= n.x0 && o->y0 >= n.y0 && o->x1 <= n.x1 && o->y1 <= n.y1 && n.x1 - n.x0 >= 400))
        {
            memmove(o, o + 1, (l->n - i - 1) * sizeof(*o));
            l->n--;
            i--;
        }
    }

    if (l->n == POQHD_MAX_ART_REC)
    {
        memmove(&l->r[0], &l->r[1], (l->n - 1) * sizeof(l->r[0]));
        l->n--;
    }

    l->r[l->n++] = n;
}

void poqhd_hdart_add(SURFACE* s, int art, int dx, int dy, RECT r)
{
    hdart_list_add(&s->hd, s->width, s->height, art, dx, dy, r);
}

/* records of src (a list) copied into dst, moved by ox, oy, only within the part r (dst coordinates) */
static void hdart_list_carry(POQHD_ART_LIST** dst, int w, int h, const POQHD_ART_LIST* src, int ox, int oy, RECT part)
{
    POQHD_ART_LIST copy = *src;

    for (int i = 0; i < copy.n; i++)
    {
        POQHD_ART_REC* o = &copy.r[i];
        RECT r = { o->x0 + ox, o->y0 + oy, o->x1 + ox, o->y1 + oy };

        hdart_rect_and(&r, part.left, part.top, part.right, part.bottom);

        if (r.right > r.left && r.bottom > r.top)
            hdart_list_add(dst, w, h, o->art, o->dx + ox, o->dy + oy, r);
    }
}

static void hdart_painted(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, const int* clip, DWORD flags, const char* op)
{
    POQHD_TRACE(op, self, dst, x - sx, y - sy, w, h, flags);

    if (!g_on || !dst || self == dst)
        return;

    int art = hdart_paper_art(self);
    POQHD_ART_LIST** from = art < 0 ? hdart_buffer_list(self, FALSE) : NULL;

    if (art < 0 && (!from || !*from || !(*from)->n))
        return;

    /* the destination: a ddraw surface, or one of the game's buffers */
    POQHD_ART_LIST** to;
    int dw, dh;
    SURFACE* s = hdart_dst_surface(dst);

    if (s)
    {
        if (s->bpp != 16)
            return;

        to = &s->hd;
        dw = s->width;
        dh = s->height;
    }
    else
    {
        if (IsBadReadPtr(dst, 0x14) || (*(void**)dst != g_sbmp_vtbl && *(void**)dst != g_rtbmp_vtbl))
            return;

        to = hdart_buffer_list(dst, TRUE);
        dw = *(int*)(dst + 0xC);
        dh = *(int*)(dst + 0x10);

        if (!to)
            return;
    }

    RECT r = { x, y, x + w, y + h };

    if (clip)
        hdart_rect_and(&r, clip[0], clip[1], clip[0] + clip[2], clip[1] + clip[3]);
    else if (s)
        hdart_rect_and(&r, *(int*)(dst + 4), *(int*)(dst + 8), *(int*)(dst + 4) + *(int*)(dst + 0xC), *(int*)(dst + 8) + *(int*)(dst + 0x10));

    if (art >= 0)
        hdart_list_add(to, dw, dh, art, x - sx, y - sy, r);
    else
        hdart_list_carry(to, dw, dh, *from, x - sx, y - sy, r);
}
static int __attribute__((thiscall)) hdart_sbmp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip)
{
    int r = g_sbmp_paint(self, dst, x, y, flags, clip);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, clip, flags, "SBMP.Paint");
    return r;
}

static int __attribute__((thiscall)) hdart_rtbmp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip)
{
    int r = g_rtbmp_paint(self, dst, x, y, flags, clip);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, clip, flags, "RTBMP.Paint");
    return r;
}

static int __attribute__((thiscall)) hdart_imp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip)
{
    int r = g_imp_paint(self, dst, x, y, flags, clip);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, clip, flags, "imp.Paint");
    return r;
}

static int __attribute__((thiscall)) hdart_sbmp_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    int r = g_sbmp_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip);
    hdart_painted(self, dst, x, y, w, h, sx, sy, clip, flags, "SBMP.PaintRect");
    return r;
}

static int __attribute__((thiscall)) hdart_rtbmp_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    int r = g_rtbmp_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip);
    hdart_painted(self, dst, x, y, w, h, sx, sy, clip, flags, "RTBMP.PaintRect");
    return r;
}

static int __attribute__((thiscall)) hdart_imp_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    int r = g_imp_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip);
    hdart_painted(self, dst, x, y, w, h, sx, sy, clip, flags, "imp.PaintRect");
    return r;
}

static int __attribute__((thiscall)) hdart_sbmp_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    int r = g_sbmp_noclip(self, dst, x, y, flags);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, NULL, flags, "SBMP.NoClip");
    return r;
}

static int __attribute__((thiscall)) hdart_rtbmp_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    int r = g_rtbmp_noclip(self, dst, x, y, flags);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, NULL, flags, "RTBMP.NoClip");
    return r;
}

static int __attribute__((thiscall)) hdart_imp_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    int r = g_imp_noclip(self, dst, x, y, flags);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, NULL, flags, "imp.NoClip");
    return r;
}

static void* __attribute__((thiscall)) hdart_sbmp_dtor(BYTE* self, int flags)
{
    EnterCriticalSection(&g_cs);
    hdart_paper_remove(self);
    hdart_buffer_remove(self);
    LeaveCriticalSection(&g_cs);
    return g_sbmp_dtor(self, flags);
}

static void* __attribute__((thiscall)) hdart_rtbmp_dtor(BYTE* self, int flags)
{
    EnterCriticalSection(&g_cs);
    hdart_paper_remove(self);
    hdart_buffer_remove(self);
    LeaveCriticalSection(&g_cs);
    return g_rtbmp_dtor(self, flags);
}

/* ---- records carried by blits ---- */

void poqhd_hdart_blt(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s)
{
    if (!g_on || !src || !src->hd || !src->hd->n || dst == src)
        return;

    /* stretched copies are not followed */
    if (d->right - d->left != s->right - s->left || d->bottom - d->top != s->bottom - s->top)
        return;

    int ox = d->left - s->left, oy = d->top - s->top;
    POQHD_ART_LIST copy = *src->hd;

    for (int i = 0; i < copy.n; i++)
    {
        POQHD_ART_REC* o = &copy.r[i];
        RECT r = { o->x0, o->y0, o->x1, o->y1 };

        hdart_rect_and(&r, s->left, s->top, s->right, s->bottom);

        if (r.right <= r.left || r.bottom <= r.top)
            continue;

        OffsetRect(&r, ox, oy);
        poqhd_hdart_add(dst, o->art, o->dx + ox, o->dy + oy, r);
    }
}

/* a solid fill over the whole surface forgets everything on it */
void poqhd_hdart_fill(SURFACE* dst, const RECT* d)
{
    if (dst->hd && d->left <= 0 && d->top <= 0 && d->right >= dst->width && d->bottom >= dst->height)
        dst->hd->n = 0;
}

/* ---- setup ---- */

static void* hdart_vtbl_patch(void** vtbl, int slot, void* hook)
{
    void* orig = vtbl[slot];
    DWORD old_protect;

    VirtualProtect(&vtbl[slot], 4, PAGE_READWRITE, &old_protect);
    vtbl[slot] = hook;
    VirtualProtect(&vtbl[slot], 4, old_protect, &old_protect);
    return orig;
}

static void* hdart_import_patch(BYTE* base, void* fn, void* hook)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    void* found = NULL;

    if (!fn || !dir->VirtualAddress)
        return NULL;

    for (IMAGE_IMPORT_DESCRIPTOR* d = (void*)(base + dir->VirtualAddress); d->Name; d++)
    {
        for (void** slot = (void**)(base + d->FirstThunk); *slot; slot++)
        {
            if (*slot == fn)
            {
                DWORD old_protect;
                VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect);
                *slot = hook;
                VirtualProtect(slot, 4, old_protect, &old_protect);
                found = fn;
            }
        }
    }

    return found;
}

void poqhd_hdart_init()
{
    HMODULE gfx = GetModuleHandleA("Gfx3D.dll");
    BYTE* exe = (BYTE*)GetModuleHandleA(NULL);

    _snprintf(g_dir, sizeof(g_dir), "%sPoqHD\\hdart", g_config.game_path);
    hdart_scan();

    if (!g_poqhd.hdart || !g_avail_n || !gfx)
    {
        poqhd_log("hdart: %s (%d redrawn pictures)\n", !g_poqhd.hdart ? "off" : "nothing to do", g_avail_n);
        return;
    }

    void** sbmp = (void**)GetProcAddress(gfx, "??_7SBMP@@6B@");
    void** rtbmp = (void**)GetProcAddress(gfx, "??_7RTBMP@@6B@");
    void* create = (void*)GetProcAddress(gfx, "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z");

    g_create_sbmp = (CREATESBMPPROC)GetProcAddress(gfx, "?CreateSbmp@@YAPAVSBMP@@HH@Z");

    if (!sbmp || !rtbmp || !create || !g_create_sbmp)
    {
        poqhd_log("hdart: Gfx3D.dll exports not found, off\n");
        return;
    }

    InitializeCriticalSection(&g_cs);
    g_sbmp_vtbl = sbmp;
    g_rtbmp_vtbl = rtbmp;

    /* direct calls from the executable */
    void* imp_paint = (void*)GetProcAddress(gfx, "?Paint@SBMP@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z");
    void* imp_long = (void*)GetProcAddress(gfx, "?Paint@SBMP@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z");
    void* imp_noclip = (void*)GetProcAddress(gfx, "?PaintNoClip@SBMP@@UAEHPAVDBUF@@HHK@Z");

    g_imp_paint = imp_paint;
    g_imp_paint_long = imp_long;
    g_imp_noclip = imp_noclip;
    hdart_import_patch(exe, imp_paint, (void*)hdart_imp_paint);
    hdart_import_patch(exe, imp_long, (void*)hdart_imp_paint_long);
    hdart_import_patch(exe, imp_noclip, (void*)hdart_imp_noclip);

    /* virtual calls */
    g_sbmp_dtor = hdart_vtbl_patch(sbmp, 0, (void*)hdart_sbmp_dtor);
    g_sbmp_paint_long = hdart_vtbl_patch(sbmp, 0x0C / 4, (void*)hdart_sbmp_paint_long);
    g_sbmp_paint = hdart_vtbl_patch(sbmp, 0x10 / 4, (void*)hdart_sbmp_paint);
    g_sbmp_noclip = hdart_vtbl_patch(sbmp, 0x14 / 4, (void*)hdart_sbmp_noclip);
    g_rtbmp_dtor = hdart_vtbl_patch(rtbmp, 0, (void*)hdart_rtbmp_dtor);
    g_rtbmp_paint_long = hdart_vtbl_patch(rtbmp, 0x0C / 4, (void*)hdart_rtbmp_paint_long);
    g_rtbmp_paint = hdart_vtbl_patch(rtbmp, 0x10 / 4, (void*)hdart_rtbmp_paint);
    g_rtbmp_noclip = hdart_vtbl_patch(rtbmp, 0x14 / 4, (void*)hdart_rtbmp_noclip);

    g_create_xbmp = hdart_import_patch(exe, create, (void*)hdart_create_xbmp);
    g_on = g_create_xbmp != NULL;
    poqhd_log("hdart: %d redrawn pictures, %s\n", g_avail_n, g_on ? "on" : "CreateXBmp import not found, off");
}

BOOL poqhd_hdart_on()
{
    return g_on;
}
