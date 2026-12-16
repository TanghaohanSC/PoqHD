/*
 * PoqHD pictures and drawing records.
 *
 * Redrawn art: the menus' pictures (backgrounds, buttons, animation frames)
 * replaced by high resolution versions shipped in PoqHD\hdart.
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
 *
 * GPU drawing (gpu_draw=1, the menus for now): every picture is remembered,
 * and every paint, fill and copy is recorded with how it is drawn (keyed,
 * opaque, 50%, ...). The renderer redoes the frame from the records on the CPU
 * at the game's resolution and compares it with the game's frame, square by
 * square; where they agree the GPU draws the records at the screen's
 * resolution (redrawn pictures where there are), elsewhere the game's frame is
 * shown as before. Drawing the records does not need them to be complete: what
 * is not recorded (text, pixels written directly) shows up as a difference.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"
#include "lodepng.h"

typedef int(__cdecl* CREATEXBMPPROC)(void* data, BYTE** paper);
typedef BYTE*(__cdecl* CREATESBMPPROC)(int w, int h);
typedef int(__attribute__((thiscall))* PAINTSHORTPROC)(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip);
typedef int(__attribute__((thiscall))* PAINTLONGPROC)(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip);
typedef int(__attribute__((thiscall))* PAINTNOCLIPPROC)(BYTE* self, BYTE* dst, int x, int y, DWORD flags);
typedef void(__attribute__((thiscall))* CLEARPROC)(BYTE* self, int c, int x, int y, int w, int h);
typedef void*(__attribute__((thiscall))* DTORPROC)(BYTE* self, int flags);
typedef BYTE*(__fastcall* DBUFPREPAREPROC)(BYTE* self, void* edx, void* rect);
typedef int(__fastcall* DBUFUNPREPAREPROC)(BYTE* self, void* edx);

#define KEY565 0xF81F

static CREATEXBMPPROC g_create_xbmp;
static CREATESBMPPROC g_create_sbmp;
static BOOL g_on;
static BOOL g_gpu;
static DWORD g_tls = TLS_OUT_OF_INDEXES;     /* set while a picture is copied for its pixels */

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
static volatile LONG g_art_n;
static size_t g_art_bytes;

#define MAX_ART_BYTES ((size_t)384 << 20)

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

/*
 * The world's redrawn pictures: one pack, PoqHD\hdart\world.pak ("PQHD",
 * version, count, then per picture hash, original width and height, offset
 * in 16 byte units and size of its PNG, sorted by hash). A picture is read when the renderer
 * wants it, by a few threads, and let go once it is on the GPU.
 */
typedef struct
{
    DWORD hash;
    WORD w, h;
    DWORD offset, size;         /* offset in 16 byte units: packs over 4 GB */
} PAK_ENTRY;

static PAK_ENTRY* g_pak;
static int g_pak_n;
static HANDLE g_pak_file = INVALID_HANDLE_VALUE;

#define LOAD_QUEUE 16384
#define LOADERS 3

static int g_load_q[LOAD_QUEUE];
static LONG g_load_head, g_load_tail;
static CRITICAL_SECTION g_load_cs;
static HANDLE g_load_sem;

static int hdart_pak_find(DWORD hash, int w, int h)
{
    int lo = 0, hi = g_pak_n - 1;

    while (lo <= hi)
    {
        int m = (lo + hi) / 2;

        if (g_pak[m].hash == hash)
            return g_pak[m].w == w && g_pak[m].h == h ? m : -1;

        if (g_pak[m].hash < hash)
            lo = m + 1;
        else
            hi = m - 1;
    }

    return -1;
}

static BOOL hdart_pak_read(void* buf, DWORD size, ULONGLONG offset)
{
    OVERLAPPED o = { 0 };
    DWORD got = 0;

    o.Offset = (DWORD)offset;
    o.OffsetHigh = (DWORD)(offset >> 32);
    return ReadFile(g_pak_file, buf, size, &got, &o) && got == size;
}

/*
 * The scale redrawn pack pictures are kept at: the screen's pixels per game
 * pixel, rounded up (1080p 2, 4K 3), at most the pack's (4).
 */
static int hdart_pak_scale()
{
    float k = g_ddraw.width ? (float)g_ddraw.render.viewport.width / g_ddraw.width : 2.0f;
    int s = (int)ceilf(k - 0.05f);

    return s < 2 ? 2 : s > 4 ? 4 : s;
}

/* RGBA reduced from sw x sh to dw x dh, each pixel the average of the area it covers */
static BYTE* hdart_reduce(const BYTE* src, int sw, int sh, int dw, int dh)
{
    float* row = calloc((size_t)dw * sh * 4, sizeof(float));
    BYTE* out = malloc((size_t)dw * dh * 4);

    if (!row || !out)
    {
        free(row);
        free(out);
        return NULL;
    }

    float fx = (float)sw / dw, fy = (float)sh / dh;

    /* across */
    for (int y = 0; y < sh; y++)
    {
        for (int x = 0; x < dw; x++)
        {
            float a = x * fx, b = a + fx, acc[4] = { 0 };

            for (int i = (int)a; i < sw && i < b; i++)
            {
                float w = min(b, i + 1.0f) - max(a, (float)i);

                for (int c = 0; c < 4; c++)
                    acc[c] += src[(y * sw + i) * 4 + c] * w;
            }

            for (int c = 0; c < 4; c++)
                row[(y * dw + x) * 4 + c] = acc[c] / fx;
        }
    }

    /* down */
    for (int y = 0; y < dh; y++)
    {
        float a = y * fy, b = a + fy;

        for (int x = 0; x < dw; x++)
        {
            float acc[4] = { 0 };

            for (int j = (int)a; j < sh && j < b; j++)
            {
                float w = min(b, j + 1.0f) - max(a, (float)j);

                for (int c = 0; c < 4; c++)
                    acc[c] += row[(j * dw + x) * 4 + c] * w;
            }

            for (int c = 0; c < 4; c++)
                out[(y * dw + x) * 4 + c] = (BYTE)min(255.0f, acc[c] / fy + 0.5f);
        }
    }

    free(row);
    return out;
}

static void hdart_pak_load(POQHD_ART* a)
{
    const PAK_ENTRY* e = &g_pak[a->pak - 1];
    BYTE* png = malloc(e->size);
    BYTE* px = NULL;
    unsigned w = 0, h = 0;

    if (png && hdart_pak_read(png, e->size, (ULONGLONG)e->offset << 4) && lodepng_decode32(&px, &w, &h, png, e->size) == 0 && px &&
        w % a->w == 0 && h % a->h == 0 && w / a->w == h / a->h)
    {
        int s = hdart_pak_scale();

        if ((int)(w / a->w) > s)
        {
            BYTE* small = hdart_reduce(px, (int)w, (int)h, a->w * s, a->h * s);

            if (small)
            {
                free(px);
                px = small;
                w = a->w * s;
                h = a->h * s;
            }
        }

        a->hd = px;
        a->hd_w = (int)w;
        a->hd_h = (int)h;
        a->u0 = 0.0f;
        a->us = 1.0f;
        InterlockedExchange(&a->state, POQHD_ART_DECODED);
    }
    else
    {
        free(px);
        poqhd_log("hdart: picture %08X in the pack can not be read\n", (unsigned)a->hash);
        InterlockedExchange(&a->state, POQHD_ART_FAILED);
    }

    free(png);
}

static DWORD WINAPI hdart_loader(LPVOID param)
{
    for (;;)
    {
        WaitForSingleObject(g_load_sem, INFINITE);
        EnterCriticalSection(&g_load_cs);
        int art = g_load_q[g_load_head++ % LOAD_QUEUE];
        LeaveCriticalSection(&g_load_cs);
        hdart_pak_load(&g_art[art]);
    }

    return 0;
}

static void hdart_pak_open()
{
    char path[MAX_PATH];
    DWORD head[3];

    _snprintf(path, sizeof(path), "%s\\world.pak", g_dir);
    g_pak_file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);

    if (g_pak_file == INVALID_HANDLE_VALUE)
        return;

    if (!hdart_pak_read(head, sizeof(head), 0) || memcmp(head, "PQHD", 4) || head[1] != 1 || !head[2] ||
        !(g_pak = malloc(head[2] * sizeof(PAK_ENTRY))) || !hdart_pak_read(g_pak, head[2] * sizeof(PAK_ENTRY), sizeof(head)))
    {
        poqhd_log("hdart: %s is not a picture pack\n", path);
        free(g_pak);
        g_pak = NULL;
        CloseHandle(g_pak_file);
        g_pak_file = INVALID_HANDLE_VALUE;
        return;
    }

    g_pak_n = (int)head[2];
    InitializeCriticalSection(&g_load_cs);
    g_load_sem = CreateSemaphoreA(NULL, 0, LOAD_QUEUE, NULL);

    for (int i = 0; i < LOADERS; i++)
    {
        HANDLE t = CreateThread(NULL, 0, hdart_loader, NULL, 0, NULL);

        if (t)
        {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(t);
        }
    }
}

void poqhd_art_hd_want(int art)
{
    POQHD_ART* a = poqhd_art(art);

    if (!a || !a->pak || InterlockedCompareExchange(&a->state, POQHD_ART_LOADING, POQHD_ART_STREAM) != POQHD_ART_STREAM)
        return;

    EnterCriticalSection(&g_load_cs);

    if (g_load_tail - g_load_head < LOAD_QUEUE)
    {
        g_load_q[g_load_tail++ % LOAD_QUEUE] = art;
        LeaveCriticalSection(&g_load_cs);
        ReleaseSemaphore(g_load_sem, 1, NULL);
        return;
    }

    LeaveCriticalSection(&g_load_cs);
    InterlockedExchange(&a->state, POQHD_ART_STREAM);    /* asked again later */
}

void poqhd_art_hd_drop(int art)
{
    POQHD_ART* a = poqhd_art(art);

    if (a && a->pak && a->state == POQHD_ART_DECODED)
    {
        free(a->hd);
        a->hd = NULL;
        InterlockedExchange(&a->state, POQHD_ART_STREAM);
    }
}

POQHD_ART* poqhd_art(int i)
{
    return i >= 0 && i < g_art_n ? &g_art[i] : NULL;
}

BOOL poqhd_gpu_draw()
{
    return g_gpu;
}

/* ---- the pictures, by their pixels ---- */

#define HASH_SLOTS 32768

static int g_by_hash[HASH_SLOTS];      /* art + 1 */
static CRITICAL_SECTION g_cs;

/*
 * The picture entry for these pixels (taken over): the same picture loaded
 * again is one entry. Without all only pictures that have a redrawn version
 * get one. Returns -1 if there is none. Under g_cs.
 */
static int hdart_art_for(WORD* px, int w, int h, BOOL all)
{
    DWORD hash = poqhd_art_hash(px, w, h);
    DWORD s = hash * 2654435761u >> 17;
    int* free_slot = NULL;

    for (int i = 0; i < HASH_SLOTS; i++)
    {
        int* e = &g_by_hash[(s + i) & (HASH_SLOTS - 1)];

        if (!*e)
        {
            free_slot = e;
            break;
        }

        POQHD_ART* a = &g_art[*e - 1];

        if (a->hash == hash && a->w == w && a->h == h)
        {
            free(px);
            return *e - 1;
        }
    }

    int avail = hdart_find_avail(hash);
    int pak = avail < 0 && g_gpu ? hdart_pak_find(hash, w, h) : -1;
    size_t bytes = (size_t)w * h * 2;

    if ((avail < 0 && pak < 0 && !all) || !free_slot || g_art_n >= POQHD_MAX_ART || g_art_bytes + bytes > MAX_ART_BYTES)
    {
        free(px);
        return -1;
    }

    int art = g_art_n;
    POQHD_ART* a = &g_art[art];
    BOOL opaque = TRUE;

    for (int i = 0; i < w * h && opaque; i++)
        opaque = px[i] != KEY565;

    a->hash = hash;
    a->w = w;
    a->h = h;
    a->orig = px;
    a->alpha = NULL;
    a->opaque = (BYTE)opaque;
    a->wide = avail >= 0 ? g_avail[avail].wide : 0;
    a->pak = pak + 1;
    a->state = avail >= 0 ? POQHD_ART_LOADING : pak >= 0 ? POQHD_ART_STREAM : POQHD_ART_ORIG;
    g_art_bytes += bytes;
    *free_slot = art + 1;
    InterlockedIncrement(&g_art_n);

    if (avail >= 0)
    {
        HANDLE t = CreateThread(NULL, 0, hdart_load, a, 0, NULL);

        if (t)
            CloseHandle(t);
        else
            a->state = POQHD_ART_FAILED;
    }

    return art;
}

/* ---- the game's pictures that have an entry ---- */

#define PAPER_SLOTS 16384

typedef struct
{
    BYTE* paper;
    int art;
    DWORD raw;                  /* its pixel memory's hash when last painted (SBMP), 0 = not taken */
    int own;                    /* its entry of its own + 1 once the game changed its pixels */
} PAPER;

static PAPER g_paper[PAPER_SLOTS];

static DWORD hdart_slot(BYTE* p)
{
    return ((DWORD)p >> 4) * 2654435761u >> 18;
}

static PAPER* hdart_paper_find(BYTE* p)
{
    if (!p)
        return NULL;

    DWORD h = hdart_slot(p);

    for (int i = 0; i < PAPER_SLOTS; i++)
    {
        PAPER* s = &g_paper[(h + i) & (PAPER_SLOTS - 1)];

        if (s->paper == p)
            return s;

        if (!s->paper)
            return NULL;
    }

    return NULL;
}

static int hdart_paper_art(BYTE* p)
{
    PAPER* s = hdart_paper_find(p);

    return s ? s->art : -1;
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
            s->raw = 0;
            s->own = 0;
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

        TlsSetValue(g_tls, (void*)1);
        ((PAINTSHORTPROC)(*(void***)paper)[0x10 / 4])(paper, canvas, 0, 0, 0, NULL);
        TlsSetValue(g_tls, NULL);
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

/*
 * A picture the game writes into after loading it (the panels: their bars,
 * the portrait): an entry of its own, not found by its pixels, whose pixels
 * are replaced when they change (version counted, the renderer puts it in
 * again). The pixels replaced are freed some changes later: the render
 * thread may still be reading them.
 */
static int hdart_art_own(WORD* px, int w, int h)
{
    size_t bytes = (size_t)w * h * 2;

    if (g_art_n >= POQHD_MAX_ART || g_art_bytes + bytes > MAX_ART_BYTES)
    {
        free(px);
        return -1;
    }

    int art = g_art_n;
    POQHD_ART* a = &g_art[art];
    BOOL opaque = TRUE;

    for (int i = 0; i < w * h && opaque; i++)
        opaque = px[i] != KEY565;

    memset(a, 0, sizeof(*a));
    a->hash = poqhd_art_hash(px, w, h);
    a->w = w;
    a->h = h;
    a->orig = px;
    a->opaque = (BYTE)opaque;
    a->state = POQHD_ART_ORIG;
    g_art_bytes += bytes;
    InterlockedIncrement(&g_art_n);
    return art;
}

static void hdart_art_replace(int art, WORD* px)
{
    static WORD* old[256];
    static int old_n;
    POQHD_ART* a = &g_art[art];
    BOOL opaque = TRUE;

    for (int i = 0; i < a->w * a->h && opaque; i++)
        opaque = px[i] != KEY565;

    free(old[old_n % 256]);
    old[old_n++ % 256] = a->orig;
    a->hash = poqhd_art_hash(px, a->w, a->h);
    a->opaque = (BYTE)opaque;
    a->orig = px;
    InterlockedIncrement(&a->version);
}

/* a fast hash of a 16 bit buffer's pixel memory, 0 if it can not be read */
static DWORD hdart_raw_hash(BYTE* paper, int w, int h)
{
    BYTE* px = ((DBUFPREPAREPROC)(*(void***)paper)[0x44 / 4])(paper, NULL, NULL);
    int pitch = *(int*)(paper + 0x5C);
    DWORD hash = 2166136261u;

    if (px && abs(pitch) >= w * 2)
    {
        for (int y = 0; y < h; y++)
        {
            const DWORD* r = (const DWORD*)(px + y * pitch);

            for (int i = 0; i < w / 2; i++)
                hash = (hash ^ r[i]) * 16777619u;

            if (w & 1)
                hash = (hash ^ ((const WORD*)r)[w - 1]) * 16777619u;
        }
    }

    if (px)
        ((DBUFUNPREPAREPROC)(*(void***)paper)[0x48 / 4])(paper, NULL);

    return px ? hash | 1 : 0;
}

/*
 * The entry of a game picture (SBMP) as it is now: the game writes into some
 * after loading them; then they get an entry of their own, kept up to date.
 */
static int hdart_paper_now(BYTE* self, int art)
{
    PAPER* p = hdart_paper_find(self);
    int w = *(int*)(self + 0xC), h = *(int*)(self + 0x10);
    DWORD raw = p ? hdart_raw_hash(self, w, h) : 0;

    if (!raw || p->raw == raw)
        return p && p->own ? p->own - 1 : art;

    WORD* px = hdart_pixels(self, w, h);

    if (!px)
        return p->own ? p->own - 1 : art;

    EnterCriticalSection(&g_cs);

    if (p->own)
        hdart_art_replace(p->own - 1, px);
    else if (poqhd_art_hash(px, w, h) == g_art[art].hash)
        free(px);       /* as it was loaded */
    else
    {
        int own = hdart_art_own(px, w, h);

        if (own >= 0)
            p->own = own + 1;
    }

    LeaveCriticalSection(&g_cs);
    p->raw = raw;
    return p->own ? p->own - 1 : art;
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

/*
 * A picture painted with its alpha channel (RTBMP flag 0x100), as this paint
 * shows it: its own entry, the picture's pixels with the alpha of this paint
 * (0..255 per pixel). The game rewrites the alpha data of some pictures (the
 * fog of war is one black strip whose alpha changes), and clipped on the
 * left Gfx3D reads the alpha shifted, so it is taken at every paint, clipped
 * as the game clips it: the visible part (cx, cy, vw, vh of the picture) is
 * painted on black and on white. Gfx3D blends 4 pixels at a time with the 8
 * bit alpha (MMX) and the rest of a run with its upper 4 bits, so it is known
 * to about a 565 step: the difference in green is 63 * (256 - alpha) / 256.
 * -1 if it can not be told.
 */
static int hdart_alpha_art(int art, BYTE* paper, int cx, int cy, int vw, int vh)
{
    POQHD_ART* a = poqhd_art(art);

    if (!a || vw <= 0 || vh <= 0 || cx < 0 || cy < 0 || cx + vw > a->w || cy + vh > a->h)
        return -1;

    int w = a->w, h = a->h;
    BYTE* black = g_create_sbmp(vw, vh);
    BYTE* white = g_create_sbmp(vw, vh);
    BYTE* levels = calloc((size_t)w * h, 1);
    BOOL ok = black && white && levels && *(WORD**)(black + 0x68) && *(WORD**)(white + 0x68);

    if (ok)
    {
        WORD* pb = *(WORD**)(black + 0x68);
        WORD* pw = *(WORD**)(white + 0x68);

        memset(pb, 0, (size_t)vw * vh * 2);
        memset(pw, 0xFF, (size_t)vw * vh * 2);

        TlsSetValue(g_tls, (void*)1);
        ((PAINTSHORTPROC)(*(void***)paper)[0x10 / 4])(paper, black, -cx, -cy, 0x100, NULL);
        ((PAINTSHORTPROC)(*(void***)paper)[0x10 / 4])(paper, white, -cx, -cy, 0x100, NULL);
        TlsSetValue(g_tls, NULL);

        for (int j = 0; j < vh && ok; j++)
        {
            for (int i = 0; i < vw && ok; i++)
            {
                WORD b = pb[j * vw + i], wh = pw[j * vw + i];
                WORD s = a->orig[(j + cy) * w + i + cx];
                int n;

                if (s == KEY565)
                    n = b == 0 && wh == 0xFFFF ? 0 : -1;
                else
                {
                    int dg = (int)((wh >> 5) & 63) - (int)((b >> 5) & 63);
                    n = dg < 0 ? -1 : 256 - (dg * 256 + 31) / 63;
                    n = n > 255 ? 255 : n < 0 ? 0 : n;
                }

                ok = n >= 0;
                levels[(j + cy) * w + i + cx] = (BYTE)n;

                if (!ok)
                    poqhd_log("gpu: alpha at %d,%d of %08X: picture %04X, on black %04X, on white %04X\n", i + cx, j + cy,
                        (unsigned)a->hash, s, b, wh);
            }
        }
    }

    if (black)
        ((DTORPROC)(*(void***)black)[0])(black, 1);

    if (white)
        ((DTORPROC)(*(void***)white)[0])(white, 1);

    if (!ok)
    {
        free(levels);
        return -1;
    }

    /* the entry of these pixels with this alpha */
    DWORD hash = a->hash;

    for (int i = 0; i < w * h; i++)
        hash = (hash ^ levels[i]) * 16777619u;

    hash ^= 0xA1FA;
    EnterCriticalSection(&g_cs);

    DWORD s = hash * 2654435761u >> 17;
    int* free_slot = NULL;
    int found = -1;

    for (int i = 0; i < HASH_SLOTS && found < 0; i++)
    {
        int* e = &g_by_hash[(s + i) & (HASH_SLOTS - 1)];

        if (!*e)
        {
            free_slot = e;
            break;
        }

        POQHD_ART* b = &g_art[*e - 1];

        if (b->hash == hash && b->w == w && b->h == h && b->alpha && b->alpha != (BYTE*)1)
            found = *e - 1;
    }

    size_t bytes = (size_t)w * h * 3;
    WORD* px = found < 0 ? malloc((size_t)w * h * 2) : NULL;

    if (found < 0 && px && free_slot && g_art_n < POQHD_MAX_ART && g_art_bytes + bytes <= MAX_ART_BYTES)
    {
        POQHD_ART* b = &g_art[g_art_n];

        memcpy(px, a->orig, (size_t)w * h * 2);
        b->hash = hash;
        b->w = w;
        b->h = h;
        b->orig = px;
        b->alpha = levels;
        b->opaque = 0;
        b->wide = 0;
        b->state = POQHD_ART_ORIG;
        g_art_bytes += bytes;
        found = g_art_n;
        *free_slot = found + 1;
        InterlockedIncrement(&g_art_n);
        levels = NULL;
        px = NULL;
    }

    LeaveCriticalSection(&g_cs);
    free(px);
    free(levels);
    return found;
}
/* a picture's entry, made from its pixels now if it has none (GPU drawing) */
static int hdart_paper_art_make(BYTE* p)
{
    int art = hdart_paper_art(p);

    if (art >= 0 || IsBadReadPtr(p, 0x44))
        return art;

    int w = *(int*)(p + 0xC), h = *(int*)(p + 0x10);

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || p[0x40] != 16)
        return -1;

    WORD* px = hdart_pixels(p, w, h);

    if (!px)
        return -1;

    EnterCriticalSection(&g_cs);
    art = hdart_art_for(px, w, h, TRUE);

    if (art >= 0)
        hdart_paper_set(p, art);

    LeaveCriticalSection(&g_cs);
    return art;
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

    EnterCriticalSection(&g_cs);
    int art = hdart_art_for(px, w, h, g_gpu);

    if (art >= 0)
        hdart_paper_set(p, art);

    LeaveCriticalSection(&g_cs);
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
static CLEARPROC g_sbmp_clear, g_sbmp_fclear, g_cdd_clear, g_cdd_fclear, g_imp_clear, g_imp_fclear;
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

/* whether the part (x0, y0)-(x1, y1) of a picture has no transparent pixel */
static BOOL hdart_art_opaque(int art, int x0, int y0, int x1, int y1)
{
    POQHD_ART* a = poqhd_art(art);

    if (!a)
        return FALSE;

    if (a->opaque)
        return TRUE;

    if (x0 < 0 || y0 < 0 || x1 > a->w || y1 > a->h || (x1 - x0) * (y1 - y0) > 65536)
        return FALSE;

    for (int y = y0; y < y1; y++)
    {
        const WORD* p = a->orig + y * a->w;

        for (int x = x0; x < x1; x++)
        {
            if (p[x] == KEY565)
                return FALSE;
        }
    }

    return TRUE;
}

/*
 * Drops the records nothing of which is seen any more: newest first, every
 * pixel drawn over without anything showing through is covered; a record
 * whose own pixels are all covered goes. A buffer redrawn tile by tile (the
 * world) is covered by many records together, never by one.
 */
static void hdart_list_prune(POQHD_ART_LIST* l, int w, int h)
{
    BYTE* cov = calloc((size_t)w * h, 1);

    if (!cov)
        return;

    int kept = l->n;

    for (int i = l->n - 1; i >= 0; i--)
    {
        POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        POQHD_ART* a = poqhd_art(r->art);
        BOOL pic = a && base != POQHD_REC_FILL && base != POQHD_REC_OTHER;
        BOOL covers = base == POQHD_REC_FILL || base == POQHD_REC_OPAQUE || base == POQHD_REC_KEYED;
        int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, w), y1 = min(r->y1, h);
        BOOL seen = FALSE;

        if (pic && (r->x0 - r->dx < 0 || r->y0 - r->dy < 0 || r->x1 - r->dx > a->w || r->y1 - r->dy > a->h))
            pic = FALSE, covers = FALSE;

        for (int y = y0; y < y1; y++)
        {
            BYTE* c = cov + y * w;
            const WORD* o = pic ? a->orig + (y - r->dy) * a->w - r->dx : NULL;

            for (int x = x0; x < x1; x++)
            {
                if (o && o[x] == KEY565 && base != POQHD_REC_OPAQUE)
                    continue;

                seen |= !c[x];

                if (covers)
                    c[x] = 1;
            }
        }

        if (!seen)
        {
            r->art = -2;    /* gone */
            kept--;
        }
    }

    int j = 0;

    for (int i = 0; i < l->n; i++)
    {
        if (l->r[i].art != -2)
            l->r[j++] = l->r[i];
    }

    l->n = j;
    free(cov);
}

/* the light of the lit records being added (game thread): set while the light functions record */
static int g_rec_light, g_rec_lv;

static void hdart_list_add(POQHD_ART_LIST** lp, int w, int h, int art, int dx, int dy, RECT r, int mode, int param, WORD color)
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
    POQHD_ART_REC n = { (short)art, (BYTE)mode, (BYTE)param, (short)dx, (short)dy,
        (short)r.left, (short)r.top, (short)r.right, (short)r.bottom, color };

    if (mode & POQHD_REC_LIT)
    {
        n.light = (BYTE)g_rec_light;
        n.lv = (short)g_rec_lv;

        if (g_rec_light && g_rec_light != POQHD_LIGHT_FIXED)
            l->grid = poqhd_light_grid_now();
    }

    if (g_gpu)
    {
        /* drawn without anything showing through: what was there before is gone */
        int base = mode & ~POQHD_REC_LIT;
        BOOL cover =
            base == POQHD_REC_FILL || (base == POQHD_REC_OPAQUE && art >= 0) ||
            (base == POQHD_REC_KEYED && hdart_art_opaque(art, r.left - dx, r.top - dy, r.right - dx, r.bottom - dy));

        if (cover)
        {
            for (int i = 0; i < l->n; i++)
            {
                POQHD_ART_REC* o = &l->r[i];

                if (o->x0 >= n.x0 && o->y0 >= n.y0 && o->x1 <= n.x1 && o->y1 <= n.y1)
                {
                    memmove(o, o + 1, (l->n - i - 1) * sizeof(*o));
                    l->n--;
                    i--;
                }
            }

            if (n.x0 == 0 && n.y0 == 0 && n.x1 == w && n.y1 == h)
                l->overflow = FALSE;
        }
    }
    else
    {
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
    }

    if (l->n == POQHD_MAX_ART_REC && g_gpu)
        hdart_list_prune(l, w, h);

    if (l->n == POQHD_MAX_ART_REC)
    {
        memmove(&l->r[0], &l->r[1], (l->n - 1) * sizeof(l->r[0]));
        l->n--;
        l->overflow = TRUE;
    }

    l->r[l->n++] = n;
}

void poqhd_hdart_add(SURFACE* s, int art, int dx, int dy, RECT r, int mode, int param, WORD color)
{
    hdart_list_add(&s->hd, s->width, s->height, art, dx, dy, r, mode, param, color);
}

/*
 * Records of src (a list) copied into dst, moved by ox, oy, only within the
 * part r (dst coordinates). mode: how src is drawn there, keyed, opaque or
 * lit (POQHD_REC_LIT: every pixel, through the scene's light); any other way
 * is one record of a kind the GPU does not draw.
 */
/*
 * A game buffer (SBMP) with records of what was painted into it may also
 * have been written into directly (the panels: bars, numbers). When it is
 * painted out its pixels are compared with its records redone; what differs
 * becomes a patch picture of its own, drawn over the records (so what they
 * draw keeps its redrawn version). Where the records show something the
 * buffer does not (written over with its key colour), the buffer is taken
 * whole instead (*whole). Checked again only when its pixels or its records
 * changed. -1: no patch.
 */
#define PATCH_SLOTS 1024
#define PATCH_MAX_PIXELS 262144

typedef struct
{
    BYTE* paper;
    DWORD raw;
    int n;
    int art;                    /* its patch entry + 1, 0 none yet */
    BOOL on, whole;
} BUFPATCH;

static BUFPATCH g_patch[PATCH_SLOTS];

static int hdart_buffer_patch(BYTE* self, const POQHD_ART_LIST* l, BOOL* whole)
{
    int w = *(int*)(self + 0xC), h = *(int*)(self + 0x10);

    *whole = FALSE;

    if (*(void**)self != g_sbmp_vtbl || self[0x40] != 16 || w <= 0 || h <= 0 || w * h > PATCH_MAX_PIXELS)
        return -1;

    DWORD k = hdart_slot(self) % PATCH_SLOTS;
    BUFPATCH* s = NULL;

    for (int i = 0; i < 8 && !s; i++)
    {
        BUFPATCH* c = &g_patch[(k + i) % PATCH_SLOTS];

        if (c->paper == self || !c->paper)
            s = c;
    }

    if (!s)
        s = &g_patch[k];        /* taken over: its patch entry is reused */

    DWORD raw = hdart_raw_hash(self, w, h);

    if (!raw)
        return -1;

    if (s->paper == self && s->raw == raw && s->n == l->n)
    {
        *whole = s->whole;
        return s->on ? s->art - 1 : -1;
    }

    if (s->paper != self && s->art && (g_art[s->art - 1].w != w || g_art[s->art - 1].h != h))
        s->art = 0;             /* another size: a new entry */

    s->paper = self;
    s->raw = raw;
    s->n = l->n;
    s->on = s->whole = FALSE;

    WORD* px = hdart_pixels(self, w, h);
    WORD* redo = malloc((size_t)w * h * 2);
    BYTE* unknown = calloc((size_t)w * h, 1);

    if (!px || !redo || !unknown)
    {
        free(px);
        free(redo);
        free(unknown);
        return -1;
    }

    for (int i = 0; i < w * h; i++)
        redo[i] = KEY565;

    /* the records redone (blended ones not: those pixels are taken as they are) */
    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        POQHD_ART* a = r->art >= 0 ? poqhd_art(r->art) : NULL;
        int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, w), y1 = min(r->y1, h);
        BOOL plain = base == POQHD_REC_FILL || ((base == POQHD_REC_KEYED || base == POQHD_REC_OPAQUE) && a && a->orig);

        for (int y = y0; y < y1; y++)
        {
            for (int x = x0; x < x1; x++)
            {
                int p = y * w + x;

                if (!plain)
                {
                    unknown[p] = 1;
                    continue;
                }

                if (base == POQHD_REC_FILL)
                {
                    redo[p] = r->color;
                    unknown[p] = 0;
                    continue;
                }

                int ox = x - r->dx, oy = y - r->dy;

                if (ox < 0 || oy < 0 || ox >= a->w || oy >= a->h)
                    continue;

                WORD v = a->orig[oy * a->w + ox];

                if (v != KEY565 || base == POQHD_REC_OPAQUE)
                {
                    redo[p] = v;
                    unknown[p] = 0;
                }
            }
        }
    }

    int differ = 0, erased = 0;

    for (int i = 0; i < w * h; i++)
    {
        if (!unknown[i] && px[i] == redo[i])
        {
            px[i] = KEY565;
            continue;
        }

        if (px[i] == KEY565)
            erased += !unknown[i] || redo[i] != KEY565;
        else
            differ++;
    }

    free(redo);
    free(unknown);

    if (erased)
    {
        /* the records show more than the buffer: the buffer as it is, whole */
        free(px);
        px = hdart_pixels(self, w, h);
        s->whole = TRUE;
    }
    else if (!differ)
    {
        free(px);
        return -1;
    }

    if (!px)
        return -1;

    EnterCriticalSection(&g_cs);

    if (s->art)
        hdart_art_replace(s->art - 1, px);
    else
    {
        int own = hdart_art_own(px, w, h);
        s->art = own + 1;
    }

    LeaveCriticalSection(&g_cs);
    s->on = s->art != 0;
    *whole = s->whole && s->on;
    return s->on ? s->art - 1 : -1;
}

static void hdart_list_carry(POQHD_ART_LIST** dst, int w, int h, const POQHD_ART_LIST* src, int ox, int oy, RECT part, int mode)
{
    if (mode != POQHD_REC_KEYED && mode != POQHD_REC_OPAQUE && mode != POQHD_REC_LIT)
    {
        hdart_list_add(dst, w, h, -1, 0, 0, part, POQHD_REC_OTHER, 0, 0);
        return;
    }

    POQHD_ART_LIST* copy = malloc(sizeof(POQHD_ART_LIST));
    int light = g_rec_light, lv = g_rec_lv;

    if (!copy)
        return;

    *copy = *src;

    for (int i = 0; i < copy->n; i++)
    {
        POQHD_ART_REC* o = &copy->r[i];
        RECT r = { o->x0 + ox, o->y0 + oy, o->x1 + ox, o->y1 + oy };
        int m = o->mode;

        hdart_rect_and(&r, part.left, part.top, part.right, part.bottom);

        if (r.right <= r.left || r.bottom <= r.top)
            continue;

        int base = m & ~POQHD_REC_LIT;

        /* copied keyed: what was drawn in the key colour stays out */
        if (mode == POQHD_REC_KEYED)
        {
            if (base == POQHD_REC_FILL && o->color == KEY565)
                continue;

            if (base == POQHD_REC_OPAQUE)
                m = POQHD_REC_KEYED | (m & POQHD_REC_LIT);
        }

        /* lit: what is drawn plainly or blended gets the light */
        if (mode == POQHD_REC_LIT)
            m = !(m & POQHD_REC_LIT) && base != POQHD_REC_OTHER ? m | POQHD_REC_LIT : POQHD_REC_OTHER;

        /* lit before: its own light; lit now: the light it is copied through */
        g_rec_light = (o->mode & POQHD_REC_LIT) ? o->light : light;
        g_rec_lv = (o->mode & POQHD_REC_LIT) ? o->lv : lv;
        hdart_list_add(dst, w, h, o->art, o->dx + ox, o->dy + oy, r, m, o->param, o->color);
    }

    g_rec_light = light;
    g_rec_lv = lv;

    if (copy->grid && !(*dst ? (*dst)->grid : 0) && *dst)
        (*dst)->grid = copy->grid;

    free(copy);
}

/* how a paint's flags draw (see analysis/gfx3d_primitives.md) */
static int hdart_mode(BYTE* self, DWORD flags, int* param)
{
    BOOL rt = *(void**)self == g_rtbmp_vtbl;

    *param = 0;

    if (flags <= 1)
        return POQHD_REC_KEYED;

    if (flags == 0x80)
        return POQHD_REC_HALF;

    if (flags == 0x100 && rt)
        return POQHD_REC_ALPHA;

    if (flags == 0x280)
    {
        int level = *(int*)(self + 0x34);
        *param = level < 0 ? 0 : level > 16 ? 16 : level;
        return POQHD_REC_LEVEL;
    }

    if (!rt && flags != 0x10 && flags != 0x11 && flags != 0x12 && flags != 0x500 && flags != 0x908)
        return POQHD_REC_OPAQUE;

    return POQHD_REC_OTHER;
}

/* the records of a paint destination (a ddraw surface or one of the game's buffers), its size and clip */
static POQHD_ART_LIST** hdart_dst(BYTE* dst, int* w, int* h, RECT* clip)
{
    SURFACE* s = hdart_dst_surface(dst);

    if (s)
    {
        if (s->bpp != 16)
            return NULL;

        *w = s->width;
        *h = s->height;
        SetRect(clip, *(int*)(dst + 4), *(int*)(dst + 8), *(int*)(dst + 4) + *(int*)(dst + 0xC), *(int*)(dst + 8) + *(int*)(dst + 0x10));
        return &s->hd;
    }

    if (IsBadReadPtr(dst, 0x14) || (*(void**)dst != g_sbmp_vtbl && *(void**)dst != g_rtbmp_vtbl))
        return NULL;

    *w = *(int*)(dst + 0xC);
    *h = *(int*)(dst + 0x10);
    SetRect(clip, *(int*)(dst + 4), *(int*)(dst + 8), *(int*)(dst + 4) + *(int*)(dst + 0xC), *(int*)(dst + 8) + *(int*)(dst + 0x10));
    return hdart_buffer_list(dst, TRUE);
}

static void hdart_painted(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, const int* clip, DWORD flags, const char* op)
{
    POQHD_TRACE(op, self, dst, x - sx, y - sy, w, h, flags);

    if (!g_on || !dst || !self || self == dst || TlsGetValue(g_tls))
        return;

    BOOL all = poqhd_gpu_draw();
    int art = hdart_paper_art(self);
    POQHD_ART_LIST** from = art < 0 ? hdart_buffer_list(self, FALSE) : NULL;
    BOOL listed = from && *from && (*from)->n;

    if (art < 0 && !listed && !all)
        return;

    /* the destination: a ddraw surface, or one of the game's buffers */
    int dw, dh;
    RECT dclip;
    POQHD_ART_LIST** to = hdart_dst(dst, &dw, &dh, &dclip);

    if (!to)
        return;

    RECT r = { x, y, x + w, y + h };

    if (clip)
        hdart_rect_and(&r, clip[0], clip[1], clip[0] + clip[2], clip[1] + clip[3]);
    else if (hdart_dst_surface(dst))
        hdart_rect_and(&r, dclip.left, dclip.top, dclip.right, dclip.bottom);

    int param;
    int mode = hdart_mode(self, flags, &param);

    if (mode == POQHD_REC_OTHER && all)
    {
        /* which ways of painting are not drawn on the GPU yet: each once */
        static DWORD seen[32];
        static int seen_n;
        BOOL rt = *(void**)self == g_rtbmp_vtbl;
        DWORD key = flags | (rt ? 0x80000000 : 0);
        int i = 0;

        while (i < seen_n && seen[i] != key)
            i++;

        if (i == seen_n && seen_n < 32)
        {
            seen[seen_n++] = key;
            poqhd_log("gpu: paint flags %X (%s, %dx%d) not drawn on the GPU\n", (unsigned)flags, rt ? "RTBMP" : "SBMP",
                *(int*)(self + 0xC), *(int*)(self + 0x10));
        }
    }

    /* a picture of the game's resources (made into one now when it is not a buffer) */
    if (art < 0 && !listed && *(void**)self == g_rtbmp_vtbl)
        art = hdart_paper_art_make(self);

    /* a picture the game may have written into since (not those with a redrawn version: those it does not) */
    if (art >= 0 && all && *(void**)self == g_sbmp_vtbl && self[0x40] == 16 && mode != POQHD_REC_ALPHA &&
        g_art[art].state == POQHD_ART_ORIG)
        art = hdart_paper_now(self, art);

    if (art >= 0 && mode == POQHD_REC_ALPHA)
    {
        int ox = x - sx, oy = y - sy;

        art = all && r.right > r.left && r.bottom > r.top ?
            hdart_alpha_art(art, self, r.left - ox, r.top - oy, r.right - r.left, r.bottom - r.top) : -1;

        if (art < 0)
            mode = POQHD_REC_OTHER;
    }
    /* a small buffer the game writes into directly: its pixels as they are now */
    if (art < 0 && !listed && all && *(void**)self == g_sbmp_vtbl && self[0x40] == 16 &&
        *(int*)(self + 0xC) > 0 && *(int*)(self + 0x10) > 0 && *(int*)(self + 0xC) * *(int*)(self + 0x10) <= 65536)
    {
        WORD* px = hdart_pixels(self, *(int*)(self + 0xC), *(int*)(self + 0x10));

        if (px)
        {
            EnterCriticalSection(&g_cs);
            art = hdart_art_for(px, *(int*)(self + 0xC), *(int*)(self + 0x10), TRUE);
            LeaveCriticalSection(&g_cs);
        }
    }

    if (art >= 0)
        hdart_list_add(to, dw, dh, art, x - sx, y - sy, r, mode, param, 0);
    else if (listed)
    {
        BOOL whole = FALSE;
        int patch = all ? hdart_buffer_patch(self, *from, &whole) : -1;

        if (!whole)
            hdart_list_carry(to, dw, dh, *from, x - sx, y - sy, r, mode);

        if (patch >= 0)
            hdart_list_add(to, dw, dh, patch, x - sx, y - sy, r, mode, param, 0);
    }
    else
    {
        static int told;

        if (told < 12 && !IsBadReadPtr(self, 0x44))
        {
            told++;
            poqhd_log("gpu: unknown source %s %dx%d %dbpp flags %X\n", *(void**)self == g_rtbmp_vtbl ? "RTBMP" :
                *(void**)self == g_sbmp_vtbl ? "SBMP" : "other", *(int*)(self + 0xC), *(int*)(self + 0x10), self[0x40], (unsigned)flags);
        }

        hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);    /* a buffer of unknown content, a glyph */
    }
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

/*
 * Drawn through the scene's light (poqhd_light.c): a picture (sprite) with its
 * top left at x, y and size w x h, or a buffer (the scene) copied to the same
 * place, the part x, y, w, h. light, lv: how (POQHD_LIGHT_*), kept with the
 * records so the GPU lights them itself.
 */
static void hdart_lit(BYTE* src, BYTE* dst, int x, int y, int w, int h, const int* clip, BOOL blend);

void poqhd_hdart_lit(BYTE* src, BYTE* dst, int x, int y, int w, int h, const int* clip, BOOL blend, int light, int lv)
{
    if (!g_on || !poqhd_gpu_draw() || !src || !dst || src == dst || TlsGetValue(g_tls))
        return;

    g_rec_light = light;
    g_rec_lv = lv;
    hdart_lit(src, dst, x, y, w, h, clip, blend);
    g_rec_light = g_rec_lv = 0;
}

static void hdart_lit(BYTE* src, BYTE* dst, int x, int y, int w, int h, const int* clip, BOOL blend)
{
    int dw, dh;
    RECT dclip, r = { x, y, x + w, y + h };
    POQHD_ART_LIST** to = hdart_dst(dst, &dw, &dh, &dclip);

    if (!to)
        return;

    hdart_rect_and(&r, dclip.left, dclip.top, dclip.right, dclip.bottom);

    if (clip)
        hdart_rect_and(&r, clip[0], clip[1], clip[0] + clip[2], clip[1] + clip[3]);

    int art = hdart_paper_art(src);

    if (art < 0 && *(void**)src == g_rtbmp_vtbl)
        art = hdart_paper_art_make(src);

    /* a sprite: lit, or lit and 50% over what is below (with its light known: drawn on the GPU) */
    if (art >= 0 && (!blend || g_rec_light))
    {
        hdart_list_add(to, dw, dh, art, x, y, r, (blend ? POQHD_REC_HALF : POQHD_REC_KEYED) | POQHD_REC_LIT, 0, 0);
        return;
    }

    if (blend)
    {
        hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
        return;
    }

    SURFACE* s = hdart_dst_surface(src);
    POQHD_ART_LIST** from = s ? &s->hd : hdart_buffer_list(src, FALSE);

    if (from && *from && (*from)->n)
        hdart_list_carry(to, dw, dh, *from, 0, 0, r, POQHD_REC_LIT);    /* the scene: pixel to pixel */
    else
        hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
}

/* ---- solid fills (GPU drawing) ---- */

static void hdart_cleared(BYTE* dst, int c, int x, int y, int w, int h)
{
    if (!poqhd_gpu_draw() || TlsGetValue(g_tls))
        return;

    int dw, dh;
    RECT clip, r = { x, y, x + w, y + h };
    POQHD_ART_LIST** to = hdart_dst(dst, &dw, &dh, &clip);

    if (!to)
        return;

    hdart_rect_and(&r, clip.left, clip.top, clip.right, clip.bottom);
    hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_FILL, 0, (WORD)c);
}

static void __attribute__((thiscall)) hdart_sbmp_clear(BYTE* self, int c, int x, int y, int w, int h)
{
    g_sbmp_clear(self, c, x, y, w, h);
    hdart_cleared(self, c, x, y, w, h);
}

static void __attribute__((thiscall)) hdart_sbmp_fclear(BYTE* self, int c, int x, int y, int w, int h)
{
    g_sbmp_fclear(self, c, x, y, w, h);
    hdart_cleared(self, c, x, y, w, h);
}

static void __attribute__((thiscall)) hdart_cdd_clear(BYTE* self, int c, int x, int y, int w, int h)
{
    g_cdd_clear(self, c, x, y, w, h);
    hdart_cleared(self, c, x, y, w, h);
}

static void __attribute__((thiscall)) hdart_cdd_fclear(BYTE* self, int c, int x, int y, int w, int h)
{
    g_cdd_fclear(self, c, x, y, w, h);
    hdart_cleared(self, c, x, y, w, h);
}

static void __attribute__((thiscall)) hdart_imp_clear(BYTE* self, int c, int x, int y, int w, int h)
{
    g_imp_clear(self, c, x, y, w, h);
    hdart_cleared(self, c, x, y, w, h);
}

static void __attribute__((thiscall)) hdart_imp_fclear(BYTE* self, int c, int x, int y, int w, int h)
{
    g_imp_fclear(self, c, x, y, w, h);
    hdart_cleared(self, c, x, y, w, h);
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

void poqhd_hdart_blt(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s, BOOL keyed)
{
    if (!g_on || !src || dst == src)
        return;

    BOOL all = poqhd_gpu_draw() && dst->bpp == 16;
    BOOL listed = src->hd && src->hd->n;

    if (!listed && !all)
        return;

    /* stretched copies are not followed */
    if (d->right - d->left != s->right - s->left || d->bottom - d->top != s->bottom - s->top || !listed)
    {
        if (all)
            hdart_list_add(&dst->hd, dst->width, dst->height, -1, 0, 0, *d, POQHD_REC_OTHER, 0, 0);

        return;
    }

    hdart_list_carry(&dst->hd, dst->width, dst->height, src->hd, d->left - s->left, d->top - s->top, *d,
        keyed ? POQHD_REC_KEYED : POQHD_REC_OPAQUE);
}

/* a solid fill: everything below it is gone */
void poqhd_hdart_fill(SURFACE* dst, const RECT* d, DWORD color)
{
    if (g_on && poqhd_gpu_draw() && dst->bpp == 16)
    {
        hdart_list_add(&dst->hd, dst->width, dst->height, -1, 0, 0, *d, POQHD_REC_FILL, 0, (WORD)color);
        return;
    }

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

/* CreateXBmp as hdart took it over (the dev build's dump goes after it), NULL if it did not */
void* poqhd_hdart_xbmp_hook()
{
    return g_create_xbmp ? (void*)hdart_create_xbmp : NULL;
}

void poqhd_hdart_init()
{
    HMODULE gfx = GetModuleHandleA("Gfx3D.dll");
    BYTE* exe = (BYTE*)GetModuleHandleA(NULL);

    _snprintf(g_dir, sizeof(g_dir), "%sPoqHD\\hdart", g_config.game_path);

    if (g_poqhd.hdart)
    {
        hdart_scan();

        if (g_poqhd.gpu_draw)
            hdart_pak_open();
    }

    if ((!g_avail_n && !g_poqhd.gpu_draw) || !gfx)
    {
        poqhd_log("hdart: %s (%d redrawn pictures)\n", !g_poqhd.hdart ? "off" : "nothing to do", g_avail_n);
        return;
    }

    void** sbmp = (void**)GetProcAddress(gfx, "??_7SBMP@@6B@");
    void** rtbmp = (void**)GetProcAddress(gfx, "??_7RTBMP@@6B@");
    void** cdd = (void**)GetProcAddress(gfx, "??_7CDD@@6B@");
    void* create = (void*)GetProcAddress(gfx, "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z");

    g_create_sbmp = (CREATESBMPPROC)GetProcAddress(gfx, "?CreateSbmp@@YAPAVSBMP@@HH@Z");
    g_tls = TlsAlloc();

    if (!sbmp || !rtbmp || !create || !g_create_sbmp || g_tls == TLS_OUT_OF_INDEXES)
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

    /* solid fills: Clear(c, x, y, w, h) and FastClear16(c, x, y, w, h), the other forms call these */
    if (g_poqhd.gpu_draw)
    {
        g_sbmp_clear = hdart_vtbl_patch(sbmp, 0x58 / 4, (void*)hdart_sbmp_clear);
        g_sbmp_fclear = hdart_vtbl_patch(sbmp, 0x64 / 4, (void*)hdart_sbmp_fclear);

        if (cdd)
        {
            g_cdd_clear = hdart_vtbl_patch(cdd, 0x58 / 4, (void*)hdart_cdd_clear);
            g_cdd_fclear = hdart_vtbl_patch(cdd, 0x64 / 4, (void*)hdart_cdd_fclear);
        }

        g_imp_clear = (CLEARPROC)GetProcAddress(gfx, "?Clear@DBUF@@UAEXHHHHH@Z");
        g_imp_fclear = (CLEARPROC)GetProcAddress(gfx, "?FastClear16@DBUF@@UAEXHHHHH@Z");
        hdart_import_patch(exe, (void*)g_imp_clear, (void*)hdart_imp_clear);
        hdart_import_patch(exe, (void*)g_imp_fclear, (void*)hdart_imp_fclear);
    }

    g_create_xbmp = hdart_import_patch(exe, create, (void*)hdart_create_xbmp);
    g_on = g_create_xbmp != NULL;
    g_gpu = g_on && g_poqhd.gpu_draw;
    poqhd_log("hdart: %d redrawn pictures, %d in the pack, %s%s\n", g_avail_n, g_pak_n, g_on ? "on" : "CreateXBmp import not found, off",
        g_gpu ? ", GPU drawing (test)" : "");
}

BOOL poqhd_hdart_on()
{
    return g_on;
}
