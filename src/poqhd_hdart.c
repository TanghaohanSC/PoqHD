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
 * - <hash>_page.png: a dialog's background laid out again (poqhd_menus.c), at
 *   three times its new size: a menu page at 16:9 (1280x720), a panel made
 *   larger. The game's picture is replaced by it.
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
#include <stddef.h>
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
    BYTE page;          /* <hash>_page.png: a dialog background laid out again */
} AVAIL;

static AVAIL* g_avail;
static int g_avail_n;
static char g_dir[MAX_PATH];

static POQHD_ART g_art[POQHD_MAX_ART];
static volatile LONG g_art_n;
static size_t g_art_bytes;
static LONG g_tick;                 /* the renderer's frames */
static int g_free_n;                /* entries given back, ready for others (hdart_gc) */
static int hdart_art_slot(size_t bytes);
static void hdart_art_taken(int art);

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

        BOOL page = _stricmp(rest, "_page.png") == 0;

        if (!page && _stricmp(rest, ".png") != 0)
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
            g_avail[g_avail_n].page = 0;
            g_avail_n++;
        }

        if (page)
            g_avail[i].page = 1;
    } while (FindNextFileA(h, &fd));

    FindClose(h);
    qsort(g_avail, g_avail_n, sizeof(AVAIL), hdart_cmp);
}

/*
 * Redrawn versions in files of their own, not shipped: a save's thumbnail
 * (poqhd_thumb.c), by its picture's hash. Under g_cs.
 */
#define MAX_FILES 64

typedef struct
{
    DWORD hash;
    char path[MAX_PATH];
} HDFILE;

static HDFILE g_files[MAX_FILES];
static int g_files_n;
static CRITICAL_SECTION g_cs;

static const HDFILE* hdart_file_find(DWORD hash)
{
    for (int i = 0; i < g_files_n && i < MAX_FILES; i++)
        if (g_files[i].hash == hash)
            return &g_files[i];

    return NULL;
}

/* background decode of a redrawn picture */
static DWORD WINAPI hdart_load(LPVOID param)
{
    POQHD_ART* a = param;
    char path[MAX_PATH];
    unsigned w, h;
    BYTE* px = NULL;

    EnterCriticalSection(&g_cs);
    const HDFILE* f = hdart_file_find(a->hash);

    if (f)
        strcpy(path, f->path);
    else
        _snprintf(path, sizeof(path), "%s\\%08X.png", g_dir, (unsigned)a->hash);

    LeaveCriticalSection(&g_cs);

    if (lodepng_decode32_file(&px, &w, &h, path) == 0 && px && w > 0 && h > 0)
    {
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
        poqhd_log("hdart: %s can not be read\n", path);
        InterlockedExchange(&a->state, POQHD_ART_FAILED);
    }

    return 0;
}

/*
 * Redrawn pictures in packs, PoqHD\hdart\world.pak (the world's), ui.pak
 * (the UI's) and sprite.pak (animation frames: characters, monsters): "PQHD", version, count, then per picture hash, original width
 * and height, offset in 16 byte units and size of its PNG, sorted by hash. A
 * picture is read when the renderer wants it, by a few threads, and let go
 * once it is on the GPU. The world's are not used where the game draws a
 * picture whole (opaque): its ground tiles are redrawn as assembled ground.
 * The world's and the UI's are drawn within their original's outline (they
 * meet other pictures as they did); the sprites stand alone, with the redrawn
 * outline (its alpha) instead of the original's stairs of pixels.
 */
typedef struct
{
    DWORD hash;
    WORD w, h;
    DWORD offset, size;         /* offset in 16 byte units: packs over 4 GB */
} PAK_ENTRY;

typedef struct
{
    const char* name;
    BOOL opaque;                /* its pictures also where drawn whole */
    BOOL outline;               /* its pictures with their own outline */
    HANDLE file;
    int first, n;               /* its entries in g_pak */
} PAK;

static PAK g_paks[] = { { "world.pak", FALSE, FALSE }, { "ui.pak", TRUE, FALSE }, { "sprite.pak", FALSE, TRUE } };
#define PAKS ((int)(sizeof(g_paks) / sizeof(g_paks[0])))

static PAK_ENTRY* g_pak;        /* every pack's entries, each pack's sorted by hash */
static BYTE* g_pak_of;          /* the pack of each */
static int g_pak_n;

#define LOAD_QUEUE 16384
#define LOADERS 3

static int g_load_q[LOAD_QUEUE];
static LONG g_load_head, g_load_tail;
static CRITICAL_SECTION g_load_cs;
static HANDLE g_load_sem;

static int hdart_pak_find(DWORD hash, int w, int h)
{
    for (int p = 0; p < PAKS; p++)
    {
        int lo = g_paks[p].first, hi = g_paks[p].first + g_paks[p].n - 1;

        while (lo <= hi)
        {
            int m = (lo + hi) / 2;

            if (g_pak[m].hash == hash)
            {
                if (g_pak[m].w == w && g_pak[m].h == h)
                    return m;

                break;
            }

            if (g_pak[m].hash < hash)
                lo = m + 1;
            else
                hi = m - 1;
        }
    }

    return -1;
}

static BOOL hdart_pak_read(HANDLE file, void* buf, DWORD size, ULONGLONG offset)
{
    OVERLAPPED o = { 0 };
    DWORD got = 0;

    o.Offset = (DWORD)offset;
    o.OffsetHigh = (DWORD)(offset >> 32);
    return ReadFile(file, buf, size, &got, &o) && got == size;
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
BYTE* poqhd_rgba_reduce(const BYTE* src, int sw, int sh, int dw, int dh)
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

    if (png && hdart_pak_read(g_paks[g_pak_of[a->pak - 1]].file, png, e->size, (ULONGLONG)e->offset << 4) && lodepng_decode32(&px, &w, &h, png, e->size) == 0 && px &&
        w % a->w == 0 && h % a->h == 0 && w / a->w == h / a->h)
    {
        int s = hdart_pak_scale();

        if ((int)(w / a->w) > s)
        {
            BYTE* small = poqhd_rgba_reduce(px, (int)w, (int)h, a->w * s, a->h * s);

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
    PAK_ENTRY* entries[PAKS] = { NULL };

    /* the packs' tables */
    for (int p = 0; p < PAKS; p++)
    {
        PAK* k = &g_paks[p];

        _snprintf(path, sizeof(path), "%s\\%s", g_dir, k->name);
        k->file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);

        if (k->file == INVALID_HANDLE_VALUE)
            continue;

        if (!hdart_pak_read(k->file, head, sizeof(head), 0) || memcmp(head, "PQHD", 4) || head[1] != 1 || !head[2] ||
            !(entries[p] = malloc(head[2] * sizeof(PAK_ENTRY))) || !hdart_pak_read(k->file, entries[p], head[2] * sizeof(PAK_ENTRY), sizeof(head)))
        {
            poqhd_log("hdart: %s is not a picture pack\n", path);
            free(entries[p]);
            entries[p] = NULL;
            CloseHandle(k->file);
            k->file = INVALID_HANDLE_VALUE;
            continue;
        }

        k->n = (int)head[2];
    }

    int n = 0;

    for (int p = 0; p < PAKS; p++)
        n += g_paks[p].n;

    if (n && (g_pak = malloc(n * sizeof(PAK_ENTRY))) && (g_pak_of = malloc(n)))
    {
        for (int p = 0; p < PAKS; p++)
        {
            g_paks[p].first = g_pak_n;

            if (g_paks[p].n)
                memcpy(g_pak + g_pak_n, entries[p], g_paks[p].n * sizeof(PAK_ENTRY));

            memset(g_pak_of + g_pak_n, p, g_paks[p].n);
            g_pak_n += g_paks[p].n;
        }
    }
    else
    {
        for (int p = 0; p < PAKS; p++)
            g_paks[p].n = 0;
    }

    for (int p = 0; p < PAKS; p++)
        free(entries[p]);

    if (!g_pak_n)
        return;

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

    if (avail < 0 && hdart_file_find(hash))
        avail = INT_MAX;    /* in a file of its own */

    int pak = avail < 0 && g_gpu ? hdart_pak_find(hash, w, h) : -1;
    size_t bytes = (size_t)w * h * 2;

    int art = (avail < 0 && pak < 0 && !all) || !free_slot ? -1 : hdart_art_slot(bytes);

    if (art < 0)
    {
        free(px);
        return -1;
    }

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
    a->pak = pak + 1;
    a->pak_opaque = pak >= 0 && g_paks[g_pak_of[pak]].opaque;
    a->pak_outline = pak >= 0 && g_paks[g_pak_of[pak]].outline;
    a->state = avail >= 0 ? POQHD_ART_LOADING : pak >= 0 ? POQHD_ART_STREAM : POQHD_ART_ORIG;
    *free_slot = art + 1;
    hdart_art_taken(art);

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
static int g_paper_tombs;

/* the picture table's use: entries and their original pixels' bytes; the game's pictures known, and slots let go */
int poqhd_art_used(size_t* bytes, int* papers, int* tombs)
{
    *papers = *tombs = 0;

    for (int i = 0; i < PAPER_SLOTS; i++)
    {
        *papers += g_paper[i].paper > (BYTE*)1;
        *tombs += g_paper[i].paper == (BYTE*)1;
    }

    *bytes = g_art_bytes;
    return g_art_n - g_free_n;
}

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
            g_paper_tombs -= s->paper == (BYTE*)1;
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
            g_paper_tombs++;
            break;
        }

        if (!s->paper)
            return;
    }

    /*
     * Many let go: the table put up again, or a look for a picture it does not
     * have would go over every slot (a search stops at an empty one only)
     */
    if (g_paper_tombs > PAPER_SLOTS / 4)
    {
        static PAPER live[PAPER_SLOTS];
        int n = 0;

        for (int i = 0; i < PAPER_SLOTS; i++)
            if (g_paper[i].paper > (BYTE*)1)
                live[n++] = g_paper[i];

        memset(g_paper, 0, sizeof(g_paper));
        g_paper_tombs = 0;

        for (int i = 0; i < n; i++)
        {
            DWORD k = hdart_slot(live[i].paper);

            while (g_paper[k & (PAPER_SLOTS - 1)].paper)
                k++;

            g_paper[k & (PAPER_SLOTS - 1)] = live[i];
        }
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
    int art = hdart_art_slot((size_t)w * h * 2);

    if (art < 0)
    {
        free(px);
        return -1;
    }

    POQHD_ART* a = &g_art[art];
    BOOL opaque = TRUE;

    for (int i = 0; i < w * h && opaque; i++)
        opaque = px[i] != KEY565;

    a->hash = poqhd_art_hash(px, w, h);
    a->w = w;
    a->h = h;
    a->orig = px;
    a->opaque = (BYTE)opaque;
    a->state = POQHD_ART_ORIG;
    hdart_art_taken(art);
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

    int slot = found < 0 && px && free_slot ? hdart_art_slot(bytes) : -1;

    if (slot >= 0)
    {
        POQHD_ART* b = &g_art[slot];

        memcpy(px, a->orig, (size_t)w * h * 2);
        b->hash = hash;
        b->w = w;
        b->h = h;
        b->orig = px;
        b->alpha = levels;
        b->opaque = 0;
        b->state = POQHD_ART_ORIG;
        found = slot;
        *free_slot = found + 1;
        hdart_art_taken(found);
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

/* the size of a PNG file's picture, from its header */
static BOOL hdart_png_size(const char* path, unsigned* w, unsigned* h)
{
    BYTE head[24];
    FILE* f = fopen(path, "rb");
    BOOL ok = f && fread(head, 1, sizeof(head), f) == sizeof(head) && memcmp(head + 12, "IHDR", 4) == 0;

    if (f)
        fclose(f);

    if (ok)
    {
        *w = (unsigned)head[16] << 24 | head[17] << 16 | head[18] << 8 | head[19];
        *h = (unsigned)head[20] << 24 | head[21] << 16 | head[22] << 8 | head[23];
    }

    return ok;
}

/*
 * A dialog's background laid out again (poqhd_menus.c): <hash>_page.png, three
 * times the size the dialog gets (a menu page: 1280x720; a panel made larger).
 * The game sizes the dialog from its background, gets this scaled down, the
 * GPU draws it. NULL: not one, or the layout is not in use.
 */
/* the page entry made before for this hash and size, -1: none (*free_slot: where it would go). Under g_cs. */
static int hdart_page_find(DWORD hash, int pw, int ph, int** free_slot)
{
    DWORD s = hash * 2654435761u >> 17;

    *free_slot = NULL;

    for (int i = 0; i < HASH_SLOTS; i++)
    {
        int* e = &g_by_hash[(s + i) & (HASH_SLOTS - 1)];

        if (!*e)
        {
            *free_slot = e;
            return -1;
        }

        if (g_art[*e - 1].hash == hash && g_art[*e - 1].w == pw && g_art[*e - 1].h == ph)
            return *e - 1;
    }

    return -1;
}

static BYTE* hdart_page_background(WORD* px, int w, int h)
{
    DWORD hash = poqhd_art_hash(px, w, h);
    int avail = hdart_find_avail(hash);
    char path[MAX_PATH];
    unsigned hw = 0, hh = 0;

    if (avail < 0 || !g_avail[avail].page || !poqhd_menus_laid_out())
        return NULL;

    _snprintf(path, sizeof(path), "%s\\%08X_page.png", g_dir, (unsigned)hash);

    if (!hdart_png_size(path, &hw, &hh) || hw < 3 || hh < 3)
    {
        poqhd_log("hdart: %s can not be read\n", path);
        return NULL;
    }

    int pw = (int)hw / 3, ph = (int)hh / 3;

    /* made before: the same entry */
    int* free_slot = NULL;

    EnterCriticalSection(&g_cs);
    int art = hdart_page_find(hash, pw, ph, &free_slot);
    LeaveCriticalSection(&g_cs);

    WORD* page = NULL;
    BYTE* hd = NULL;
    BOOL opaque = TRUE;

    if (art < 0)
    {
        if (lodepng_decode32_file(&hd, &hw, &hh, path) != 0 || !hd || !hw || !hh)
        {
            free(hd);
            poqhd_log("hdart: %s can not be read\n", path);
            return NULL;
        }

        page = malloc((size_t)pw * ph * 2);

        if (!page)
        {
            free(hd);
            return NULL;
        }

        /* scaled down, each page pixel the average of the redrawn pixels it covers */
        for (int y = 0; y < ph; y++)
        {
            int y0 = (int)((long long)y * hh / ph), y1 = max(y0 + 1, (int)((long long)(y + 1) * hh / ph));

            for (int x = 0; x < pw; x++)
            {
                int x0 = (int)((long long)x * hw / pw), x1 = max(x0 + 1, (int)((long long)(x + 1) * hw / pw));
                unsigned sr = 0, sg = 0, sb = 0, sa = 0, n = 0;

                for (int yy = y0; yy < y1; yy++)
                {
                    const BYTE* q = hd + ((size_t)yy * hw + x0) * 4;

                    for (int xx = x0; xx < x1; xx++, q += 4, n++)
                    {
                        sr += q[0];
                        sg += q[1];
                        sb += q[2];
                        sa += q[3];
                    }
                }

                /* see-through where the redrawn one mostly is */
                WORD c = (WORD)((((sr / n) >> 3) << 11) | (((sg / n) >> 2) << 5) | ((sb / n) >> 3));
                page[y * pw + x] = sa < n * 128 ? KEY565 : c == KEY565 ? KEY565 ^ 0x20 : c;
                opaque &= sa >= n * 128;
            }
        }
    }

    BYTE* canvas = g_create_sbmp(pw, ph);
    WORD* dst = canvas ? *(WORD**)(canvas + 0x68) : NULL;

    if (!dst)
    {
        free(page);
        free(hd);
        return NULL;
    }

    /* again: the table may have been gone over meanwhile (hdart_gc) */
    EnterCriticalSection(&g_cs);
    art = hdart_page_find(hash, pw, ph, &free_slot);

    if (art < 0 && free_slot && (art = hdart_art_slot((size_t)pw * ph * 2)) >= 0)
    {
        POQHD_ART* a = &g_art[art];

        a->hash = hash;
        a->w = pw;
        a->h = ph;
        a->orig = page;
        a->alpha = NULL;
        a->opaque = (BYTE)opaque;
        a->pak = 0;
        a->pak_opaque = 0;
        a->pak_outline = 0;
        a->hd = hd;
        a->hd_w = (int)hw;
        a->hd_h = (int)hh;
        a->u0 = 0.0f;
        a->us = 1.0f;
        a->version = 0;
        a->state = POQHD_ART_DECODED;
        *free_slot = art + 1;
        hdart_art_taken(art);
        page = NULL;
        hd = NULL;
    }

    if (art >= 0)
    {
        memcpy(dst, g_art[art].orig, (size_t)pw * ph * 2);
        hdart_paper_set(canvas, art);
    }

    LeaveCriticalSection(&g_cs);
    free(page);
    free(hd);

    if (art < 0)
    {
        ((DTORPROC)(*(void***)canvas)[0])(canvas, 1);
        return NULL;
    }

    return canvas;
}

static int __cdecl hdart_create_xbmp(void* data, BYTE** paper)
{
    int r = g_create_xbmp(data, paper);

    /* the menus and dialogs being made only: the world's sprites are not looked at */
    if (!r || !paper || !*paper || !(g_poqhd.menu || poqhd_menus_creating_dialog()))
        return r;

    BYTE* p = *paper;
    int w = *(int*)(p + 0xC), h = *(int*)(p + 0x10);

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || p[0x40] != 16)
        return r;

    WORD* px = hdart_pixels(p, w, h);

    if (!px)
        return r;

#ifdef POQHD_DEV
    if (w == 800 && h == 600)
        poqhd_log("hdart: page picture %08X\n", (unsigned)poqhd_art_hash(px, w, h));
#endif
    BYTE* page = hdart_page_background(px, w, h);

    if (page)
    {
        /* the game gets the page's background instead */
        ((DTORPROC)(*(void***)p)[0])(p, 1);
        *paper = page;
        free(px);
        return r;
    }

    EnterCriticalSection(&g_cs);
    int art = hdart_art_for(px, w, h, g_gpu);

    if (art >= 0)
        hdart_paper_set(p, art);

    LeaveCriticalSection(&g_cs);
    return r;
}

/*
 * A picture's redrawn version in a file of its own (a save's thumbnail): the
 * picture with this hash gets it, also the one there is already.
 */
void poqhd_hdart_redrawn_file(DWORD hash, const char* png)
{
    if (!g_on || !png || strlen(png) >= MAX_PATH)
        return;

    EnterCriticalSection(&g_cs);
    HDFILE* f = (HDFILE*)hdart_file_find(hash);

    if (!f)
        f = &g_files[g_files_n++ % MAX_FILES];

    f->hash = hash;
    strcpy(f->path, png);

    DWORD s = hash * 2654435761u >> 17;

    for (int i = 0; i < HASH_SLOTS; i++)
    {
        int e = g_by_hash[(s + i) & (HASH_SLOTS - 1)];

        if (!e)
            break;

        POQHD_ART* a = &g_art[e - 1];

        if (a->hash == hash && a->state == POQHD_ART_ORIG && !a->pak)
        {
            a->state = POQHD_ART_LOADING;
            HANDLE t = CreateThread(NULL, 0, hdart_load, a, 0, NULL);

            if (t)
                CloseHandle(t);
            else
                a->state = POQHD_ART_ORIG;
        }
    }

    LeaveCriticalSection(&g_cs);
}

/* the hash of the picture this XBM file's data makes, as the game reads it (CreateXBmp), 0: none */
DWORD poqhd_hdart_xbm_hash(void* data)
{
    BYTE* p = NULL;

    if (!g_on || !data || !g_create_xbmp(data, &p) || !p)
        return 0;

    int w = *(int*)(p + 0xC), h = *(int*)(p + 0x10);
    WORD* px = w > 0 && h > 0 && w <= 2048 && h <= 2048 && p[0x40] == 16 ? hdart_pixels(p, w, h) : NULL;
    DWORD hash = px ? poqhd_art_hash(px, w, h) : 0;

    free(px);
    ((DTORPROC)(*(void***)p)[0])(p, 1);
    return hash;
}

/* ---- where the pictures are painted ---- */

static PAINTSHORTPROC g_sbmp_paint, g_rtbmp_paint;
static PAINTLONGPROC g_sbmp_paint_long, g_rtbmp_paint_long;
static PAINTNOCLIPPROC g_rtbmp_noclip;
static DTORPROC g_sbmp_dtor, g_rtbmp_dtor;
static PAINTSHORTPROC g_imp_paint;
static PAINTLONGPROC g_imp_paint_long;
static PAINTNOCLIPPROC g_imp_noclip;
static CLEARPROC g_sbmp_clear, g_sbmp_fclear, g_cdd_clear, g_cdd_fclear, g_imp_clear, g_imp_fclear;
static void* g_sbmp_vtbl;
static void* g_rtbmp_vtbl;
static volatile LONG g_rec_added;    /* records added so far (a drawing call that adds none drew what is not known) */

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
        POQHD_ART* a = poqhd_rec_art(r);
        BOOL pic = a != NULL;
        BOOL covers = base == POQHD_REC_FILL || base == POQHD_REC_OPAQUE || base == POQHD_REC_KEYED;
        int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, w), y1 = min(r->y1, h);
        BOOL seen = FALSE;

        if (pic && (r->x0 - r->dx < 0 || r->y0 - r->dy < 0 || r->x1 - r->dx > a->w || r->y1 - r->dy > a->h))
            pic = FALSE, covers = FALSE;

        for (int y = y0; y < y1; y++)
        {
            BYTE* c = cov + y * w;
            int oy = (r->flip & POQHD_FLIP_Y) ? a->h - 1 - (y - r->dy) : y - r->dy;
            const WORD* o = pic ? a->orig + oy * a->w : NULL;

            for (int x = x0; x < x1; x++)
            {
                int ox = (r->flip & POQHD_FLIP_X) ? a->w - 1 - (x - r->dx) : x - r->dx;

                if (o && o[ox] == KEY565 && base != POQHD_REC_OPAQUE)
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
static int g_rec_flip;      /* the next records' flip */
static const POQHD_TEXT_CELL* g_rec_text;    /* the next text record's line: its head and characters */
static int g_paint_flip;    /* the paint being followed is mirrored (InversePaint) */
static POQHD_ART_LIST** g_divert_from;  /* records for this list go to g_diverted (poqhd_hdart_divert) */
static POQHD_ART_LIST* g_diverted;

/* a list's text without what its records no longer use */
static void hdart_text_compact(POQHD_ART_LIST* l)
{
    POQHD_TEXT_CELL* t = malloc(sizeof(l->text));
    int m = 0;

    if (!t)
        return;

    for (int i = 0; i < l->n; i++)
    {
        POQHD_ART_REC* o = &l->r[i];

        if (o->mode != POQHD_REC_TEXT)
            continue;

        int cells = 1 + l->text[o->art].h.n;

        memcpy(t + m, l->text + o->art, cells * sizeof(*t));
        o->art = (short)m;
        m += cells;
    }

    memcpy(l->text, t, m * sizeof(*t));
    l->text_n = m;
    free(t);
}

/* a line of text into a list's text: where it is, -1: no room */
static int hdart_text_put(POQHD_ART_LIST* l, const POQHD_TEXT_CELL* line)
{
    int cells = 1 + line->h.n;

    if (l->text_n + cells > POQHD_TEXT_POOL)
        hdart_text_compact(l);

    if (l->text_n + cells > POQHD_TEXT_POOL)
        return -1;

    int at = l->text_n;

    memcpy(l->text + at, line, cells * sizeof(*line));
    l->text_n += cells;
    return at;
}

POQHD_ART* poqhd_rec_art(const POQHD_ART_REC* r)
{
    int base = r->mode & ~POQHD_REC_LIT;
    POQHD_ART* a = base == POQHD_REC_FILL || base == POQHD_REC_OTHER || base == POQHD_REC_TEXT ? NULL : poqhd_art(r->art);

    /* its entry since given to another picture: none */
    if (!a || a->serial != r->serial)
        return NULL;

    a->used = g_tick;
    return a;
}

BOOL poqhd_text_paint(const POQHD_ART_LIST* l, const POQHD_ART_REC* r, int k, int* art, int* x, int* y)
{
    const POQHD_TEXT_HEAD* h = &l->text[r->art].h;

    if (r->mode != POQHD_REC_TEXT || k < 0 || k >= 2 * h->n)
        return FALSE;

    const POQHD_TEXT_GLYPH* g = &l->text[r->art + 1 + k / 2].g;
    int shadow = !(k & 1);

    *art = shadow ? g->shadow_art : g->art;
    *x = r->dx + g->x + shadow;
    *y = r->dy + shadow;
    return (g->pad & (shadow ? POQHD_TEXT_SHADOW_PAINTED : POQHD_TEXT_PAINTED)) != 0;
}

static void hdart_list_add(POQHD_ART_LIST** lp, int w, int h, int art, int dx, int dy, RECT r, int mode, int param, WORD color)
{
    InterlockedIncrement(&g_rec_added);

    if (g_divert_from && lp == g_divert_from)
        lp = &g_diverted;
    hdart_rect_and(&r, 0, 0, w, h);

    if (r.right <= r.left || r.bottom <= r.top)
        return;

#ifdef POQHD_DEV
    /* where the records not drawn on the GPU come from: each place once */
    extern IMAGE_DOS_HEADER __ImageBase;
    if (mode == POQHD_REC_OTHER)
    {
        static void* seen[64];
        static int seen_n;
        void* at = __builtin_return_address(0);
        void* key = (BYTE*)at + (w << 12) + h * 7 + (r.right - r.left) * 13;    /* the place, the buffer, the size */
        int i = 0;

        while (i < seen_n && seen[i] != key)
            i++;

        if (i == seen_n && seen_n < 64)
        {
            seen[seen_n++] = key;
            poqhd_log("hdart: OTHER record from ddraw+%X %d,%d-%d,%d into %dx%d\n", (unsigned)((BYTE*)at - (BYTE*)&__ImageBase),
                (int)r.left, (int)r.top, (int)r.right, (int)r.bottom, w, h);
        }
    }
#endif

    if (!*lp)
    {
        *lp = calloc(1, sizeof(POQHD_ART_LIST));

        if (!*lp)
            return;
    }

    POQHD_ART_LIST* l = *lp;

    /* a line of text: kept in the list (where the record says) */
    if (mode == POQHD_REC_TEXT)
    {
        art = g_rec_text ? hdart_text_put(l, g_rec_text) : -1;

        if (art < 0)
            mode = POQHD_REC_OTHER;
    }

    POQHD_ART_REC n = { (short)art, (BYTE)mode, (BYTE)param, (short)dx, (short)dy,
        (short)r.left, (short)r.top, (short)r.right, (short)r.bottom, color };

    n.flip = (BYTE)g_rec_flip;

    if (art >= 0 && art < g_art_n && mode != POQHD_REC_TEXT)
    {
        n.serial = g_art[art].serial;
        g_art[art].used = g_tick;
    }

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
        else if (base == POQHD_REC_OTHER)
        {
            /*
             * Drawn in an unknown way: older such records within it say nothing
             * more (it is after them, where they are not covered it is not either)
             */
            for (int i = 0; i < l->n; i++)
            {
                POQHD_ART_REC* o = &l->r[i];

                if ((o->mode & ~POQHD_REC_LIT) == POQHD_REC_OTHER &&
                    o->x0 >= n.x0 && o->y0 >= n.y0 && o->x1 <= n.x1 && o->y1 <= n.y1)
                {
                    memmove(o, o + 1, (l->n - i - 1) * sizeof(*o));
                    l->n--;
                    i--;
                }
            }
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

    /*
     * Full: the records no longer seen go. A prune goes over every pixel of
     * the buffer; when it freed little (everything is still seen) it is not
     * tried again before as many records were added, not at every record.
     */
    if (l->n == POQHD_MAX_ART_REC && g_gpu && l->prune_wait-- <= 0)
    {
        hdart_list_prune(l, w, h);

        if (l->n > POQHD_MAX_ART_REC - POQHD_MAX_ART_REC / 8)
            l->prune_wait = POQHD_MAX_ART_REC / 8;
    }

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

/* a part of a list's picture drawn some other way: there the picture shows through (ddraw_obj.c, the frames of the primary) */
void poqhd_hdart_list_other(POQHD_ART_LIST* l, int w, int h, RECT r)
{
    hdart_list_add(&l, w, h, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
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

/*
 * ---- the picture table's entries given back ----
 *
 * An entry is kept while a picture of the game's has it (a paper, a buffer's
 * patch), while it is being read, and while it was drawn or painted within
 * the last ART_AGE frames; the others are let go when the table fills up (the
 * game let the pictures go: another map). An entry let go gets another
 * serial, so the records that still name it (a buffer not shown for long)
 * are of no picture: the renderer shows the game's pixels there. The renderer
 * forgets what it made of it, then it is handed back (poqhd_art_dying,
 * poqhd_art_release) two frames later, when nothing still reads it. All of it
 * on the render thread, under g_cs: never while the game thread is between a
 * look into the table and its use.
 */
static int g_art_age = 1800;        /* about 30 s */
static int g_gc_from = POQHD_MAX_ART * 3 / 4;
#define ART_GC_EVERY 120            /* frames between two goes */

#define ART_LIVE 0
#define ART_DYING 1
#define ART_FREE 2

static BYTE g_life[POQHD_MAX_ART];
static int g_free[POQHD_MAX_ART];
static int g_dying[POQHD_MAX_ART], g_dying_n;
static LONG g_dying_tick, g_gc_tick;

/* an entry to fill (under g_cs): one given back or a new one; -1: the table is full */
static int hdart_art_slot(size_t bytes)
{
    if (g_art_bytes + bytes > MAX_ART_BYTES)
        return -1;

    int art = g_free_n ? g_free[--g_free_n] : g_art_n < POQHD_MAX_ART ? g_art_n : -1;

    if (art < 0)
        return -1;

    /* cleared but its serial: a record that names it is read meanwhile (the render thread) */
    POQHD_ART fresh;

    memset(&fresh, 0, sizeof(fresh));
    fresh.serial = g_art[art].serial;
    fresh.used = g_tick;
    fresh.bytes = (DWORD)bytes;
    g_art[art] = fresh;
    g_life[art] = ART_LIVE;
    g_art_bytes += bytes;
    return art;
}

/* filled: a new entry counts from now on */
static void hdart_art_taken(int art)
{
    if (art == g_art_n)
        InterlockedIncrement(&g_art_n);
}

static void hdart_gc()
{
    static BYTE keep[POQHD_MAX_ART];
    static int old[HASH_SLOTS];

    memset(keep, 0, sizeof(keep));

    for (int i = 0; i < PAPER_SLOTS; i++)
    {
        const PAPER* p = &g_paper[i];

        if (p->paper > (BYTE*)1)
        {
            if (p->art >= 0 && p->art < g_art_n)
                keep[p->art] = 1;

            if (p->own > 0 && p->own <= g_art_n)
                keep[p->own - 1] = 1;
        }
    }

    for (int i = 0; i < PATCH_SLOTS; i++)
    {
        if (g_patch[i].art > 0 && g_patch[i].art <= g_art_n)
            keep[g_patch[i].art - 1] = 1;
    }

    int n = 0;

    for (int i = 0; i < g_art_n; i++)
    {
        POQHD_ART* a = &g_art[i];

        if (g_life[i] != ART_LIVE || keep[i] || a->state == POQHD_ART_LOADING || g_tick - a->used < g_art_age)
            continue;

        g_life[i] = ART_DYING;
        a->serial++;
        g_dying[g_dying_n++] = i;
        n++;
    }

    /* the pictures by their pixels: those let go out */
    memcpy(old, g_by_hash, sizeof(old));
    memset(g_by_hash, 0, sizeof(g_by_hash));

    for (int i = 0; i < HASH_SLOTS; i++)
    {
        if (!old[i] || g_life[old[i] - 1] != ART_LIVE)
            continue;

        DWORD s = g_art[old[i] - 1].hash * 2654435761u >> 17;
        int k = 0;

        while (g_by_hash[(s + k) & (HASH_SLOTS - 1)])
            k++;

        g_by_hash[(s + k) & (HASH_SLOTS - 1)] = old[i];
    }

    g_gc_tick = g_dying_tick = g_tick;
    poqhd_log("hdart: %d of %d pictures let go (%d MB kept)\n", n, g_art_n - g_free_n, (int)(g_art_bytes >> 20));
}

int poqhd_art_dying(int* arts, int max)
{
    LONG tick = InterlockedIncrement(&g_tick);
    int n = 0;

    EnterCriticalSection(&g_cs);

    if (g_dying_n && tick - g_dying_tick >= 2)
    {
        /* those being read wait until they are */
        for (int i = 0; i < g_dying_n && n < max; i++)
        {
            int art = g_dying[i];

            if (g_art[art].state == POQHD_ART_LOADING)
                continue;

            arts[n++] = art;
            g_dying[i--] = g_dying[--g_dying_n];
        }
    }
    else if (!g_dying_n && tick - g_gc_tick >= ART_GC_EVERY &&
        ((g_art_n - g_free_n >= g_gc_from && g_free_n < POQHD_MAX_ART / 8) || g_art_bytes > MAX_ART_BYTES / 4 * 3))
    {
        hdart_gc();
    }

    LeaveCriticalSection(&g_cs);
    return n;
}

void poqhd_art_release(const int* arts, int n)
{
    EnterCriticalSection(&g_cs);

    for (int i = 0; i < n; i++)
    {
        POQHD_ART* a = &g_art[arts[i]];

        free(a->orig);

        if (a->alpha > (BYTE*)1)
            free(a->alpha);

        free(a->hd);
        a->orig = NULL;
        a->alpha = NULL;
        a->hd = NULL;
        a->state = POQHD_ART_FAILED;
        g_art_bytes -= a->bytes;
        g_life[arts[i]] = ART_FREE;
        g_free[g_free_n++] = arts[i];
    }

    LeaveCriticalSection(&g_cs);
}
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

    /* the records redone (blended ones not: those pixels are taken as they are); a line of text by the bitmaps it was painted with */
    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        int pieces = base == POQHD_REC_TEXT ? 2 * l->text[r->art].h.n : 1;

        for (int k = 0; k < pieces; k++)
        {
            POQHD_ART* a = poqhd_rec_art(r);
            int dx = r->dx, dy = r->dy, pbase = base;
            int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, w), y1 = min(r->y1, h);

            if (base == POQHD_REC_TEXT)
            {
                int art;

                if (!poqhd_text_paint(l, r, k, &art, &dx, &dy))
                    continue;

                /* its bitmap (where it is not known: its cell) */
                a = poqhd_art(art);
                pbase = l->text[r->art].h.alpha == 16 ? POQHD_REC_KEYED : POQHD_REC_HALF;
                x0 = max(x0, dx);
                y0 = max(y0, dy);
                x1 = min(x1, dx + (a ? a->w : l->text[r->art].h.cell));
                y1 = min(y1, dy + (a ? a->h : l->text[r->art].h.cell));
            }

            BOOL plain = pbase == POQHD_REC_FILL || ((pbase == POQHD_REC_KEYED || pbase == POQHD_REC_OPAQUE) && a && a->orig);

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

                    if (pbase == POQHD_REC_FILL)
                    {
                        redo[p] = r->color;
                        unknown[p] = 0;
                        continue;
                    }

                    int ox = x - dx, oy = y - dy;

                    if (ox < 0 || oy < 0 || ox >= a->w || oy >= a->h)
                        continue;

                    /* mirrored within its own size (the bottom bar's right statue) */
                    if (r->flip & POQHD_FLIP_X)
                        ox = a->w - 1 - ox;

                    if (r->flip & POQHD_FLIP_Y)
                        oy = a->h - 1 - oy;

                    WORD v = a->orig[oy * a->w + ox];

                    if (v != KEY565 || pbase == POQHD_REC_OPAQUE)
                    {
                        redo[p] = v;
                        unknown[p] = 0;
                    }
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

/*
 * The records of src copied with it (keyed: what was drawn in key, the copy's
 * colour key, the source's own, stays out; plainly; lit by the scene's light)
 */
static void hdart_list_add(POQHD_ART_LIST** lp, int w, int h, int art, int dx, int dy, RECT r, int mode, int param, WORD color);

/*
 * A record copied keyed with holes after it (fills in the key colour, from
 * first + 1 to last): what is left of it where it is copied (r), as the
 * rectangles of its rows; too cut up: its place drawn as it is (OTHER)
 */
static void hdart_carry_holed(POQHD_ART_LIST** dst, int w, int h, const POQHD_ART_LIST* src, int first, int last, WORD key,
    int ox, int oy, RECT r, int m)
{
    const POQHD_ART_REC* o = &src->r[first];
    int rw = r.right - r.left, rh = r.bottom - r.top;
    BYTE* left = malloc((size_t)rw * rh);
    BOOL cut = FALSE;

    if (!left)
    {
        hdart_list_add(dst, w, h, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
        return;
    }

    memset(left, 1, (size_t)rw * rh);

    for (int j = first + 1; j <= last; j++)
    {
        const POQHD_ART_REC* q = &src->r[j];

        if ((q->mode & ~POQHD_REC_LIT) != POQHD_REC_FILL || q->color != key)
            continue;

        int x0 = max(q->x0 + ox, r.left) - r.left, x1 = min(q->x1 + ox, r.right) - r.left;
        int y0 = max(q->y0 + oy, r.top) - r.top, y1 = min(q->y1 + oy, r.bottom) - r.top;

        for (int y = y0; y < y1 && x0 < x1; y++)
            memset(left + (size_t)y * rw + x0, 0, x1 - x0);

        cut |= x0 < x1 && y0 < y1;
    }

    if (!cut)
    {
        free(left);
        hdart_list_add(dst, w, h, o->art, o->dx + ox, o->dy + oy, r, m, o->param, o->color);
        return;
    }

    /* the rows' runs: rows with the same runs one after another make one rectangle each */
    enum { MAX_RUNS = 32, MAX_RECTS = 256 };
    RECT out[MAX_RECTS];
    int runs[MAX_RUNS][2], run_n = 0, start = 0, n = 0;
    BOOL ok = TRUE;

    for (int y = 0; y <= rh && ok; y++)
    {
        int now[MAX_RUNS][2], now_n = 0;

        for (int x = 0; y < rh && x < rw && ok;)
        {
            const BYTE* row = left + (size_t)y * rw;

            while (x < rw && !row[x])
                x++;

            if (x == rw)
                break;

            int x0 = x;

            while (x < rw && row[x])
                x++;

            if (now_n == MAX_RUNS)
                ok = FALSE;
            else
            {
                now[now_n][0] = x0;
                now[now_n++][1] = x;
            }
        }

        if (now_n == run_n && !memcmp(now, runs, sizeof(runs[0]) * now_n))
            continue;

        /* the runs change: the rectangles of those before end here */
        for (int k = 0; k < run_n && ok; k++)
        {
            if (n == MAX_RECTS)
                ok = FALSE;
            else
                SetRect(&out[n++], r.left + runs[k][0], r.top + start, r.left + runs[k][1], r.top + y);
        }

        memcpy(runs, now, sizeof(runs[0]) * now_n);
        run_n = now_n;
        start = y;
    }

    free(left);

    if (!ok)
    {
        hdart_list_add(dst, w, h, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
        return;
    }

    for (int k = 0; k < n; k++)
        hdart_list_add(dst, w, h, o->art, o->dx + ox, o->dy + oy, out[k], m, o->param, o->color);
}
static void hdart_list_carry(POQHD_ART_LIST** dst, int w, int h, const POQHD_ART_LIST* src, int ox, int oy, RECT part, int mode, WORD key)
{
    if (mode != POQHD_REC_KEYED && mode != POQHD_REC_OPAQUE && mode != POQHD_REC_LIT)
    {
        hdart_list_add(dst, w, h, -1, 0, 0, part, POQHD_REC_OTHER, 0, 0);
        return;
    }

    POQHD_ART_LIST* copy = malloc(sizeof(POQHD_ART_LIST));
    int light = g_rec_light, lv = g_rec_lv, flip = g_rec_flip;

    if (!copy)
        return;

    *copy = *src;

    /*
     * copied keyed: a fill in the key colour is a hole through everything
     * drawn before it (the last of them: what is cut out of those before)
     */
    int last_hole = -1;

    if (mode == POQHD_REC_KEYED)
        for (int i = 0; i < copy->n; i++)
            if ((copy->r[i].mode & ~POQHD_REC_LIT) == POQHD_REC_FILL && copy->r[i].color == key)
                last_hole = i;

    for (int i = 0; i < copy->n; i++)
    {
        POQHD_ART_REC* o = &copy->r[i];
        RECT r = { o->x0 + ox, o->y0 + oy, o->x1 + ox, o->y1 + oy };
        int m = o->mode;

        hdart_rect_and(&r, part.left, part.top, part.right, part.bottom);

        if (r.right <= r.left || r.bottom <= r.top)
            continue;

        int base = m & ~POQHD_REC_LIT;

        /* a picture whose entry went to another one (hdart_gc): what it showed is not known */
        if (base <= POQHD_REC_LEVEL && !poqhd_rec_art(o))
        {
            hdart_list_add(dst, w, h, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
            continue;
        }

        /* copied keyed: what was drawn in the key colour stays out */
        if (mode == POQHD_REC_KEYED)
        {
            if (base == POQHD_REC_FILL && o->color == key)
                continue;

            if (base == POQHD_REC_OPAQUE)
            {
                m = POQHD_REC_KEYED | (m & POQHD_REC_LIT);

#ifdef POQHD_DEV
                /*
                 * Its key-coloured pixels are holes through what was drawn
                 * before it too, which the records do not show: whether that
                 * happens (each place once)
                 */
                RECT in = { r.left - ox - o->dx, r.top - oy - o->dy, r.right - ox - o->dx, r.bottom - oy - o->dy };

                if (o->art >= 0 && !hdart_art_opaque(o->art, in.left, in.top, in.right, in.bottom))
                    for (int j = 0; j < i; j++)
                    {
                        const POQHD_ART_REC* q = &copy->r[j];

                        if (q->x0 + ox < r.right && q->x1 + ox > r.left && q->y0 + oy < r.bottom && q->y1 + oy > r.top)
                        {
                            static int seen[16], seen_n;
                            int k = 0;

                            while (k < seen_n && seen[k] != o->art)
                                k++;

                            if (k == seen_n && seen_n < 16)
                            {
                                seen[seen_n++] = o->art;
                                poqhd_log("hdart: keyed copy through a picture drawn plainly with key pixels over record %d (mode %02X): "
                                    "picture %d (%d,%d-%d,%d) into %dx%d\n", j, q->mode, o->art, (int)r.left, (int)r.top, (int)r.right,
                                    (int)r.bottom, w, h);
                            }

                            break;
                        }
                    }
#endif
            }
        }

        /* lit: what is drawn plainly or blended gets the light (text is not drawn lit) */
        if (mode == POQHD_REC_LIT)
            m = !(m & POQHD_REC_LIT) && base != POQHD_REC_OTHER && base != POQHD_REC_TEXT ? m | POQHD_REC_LIT : POQHD_REC_OTHER;

#ifdef POQHD_DEV
        if ((m & ~POQHD_REC_LIT) == POQHD_REC_OTHER)
        {
            static DWORD seen[32];
            static int seen_n;
            DWORD key = (o->mode << 24) | (mode << 16) | ((w << 4) ^ h);
            int k = 0;

            while (k < seen_n && seen[k] != key)
                k++;

            if (k == seen_n && seen_n < 32)
            {
                seen[seen_n++] = key;
                poqhd_log("hdart: carried as OTHER: record mode %02X art %d light %d (%d,%d-%d,%d, record %d of %d), copied %s (mode %d) "
                    "by %d,%d into %dx%d at %d,%d-%d,%d\n",
                    o->mode, o->art, o->light, o->x0, o->y0, o->x1, o->y1, i, copy->n, mode == POQHD_REC_LIT ? "lit" : "plainly", mode,
                    ox, oy, w, h, (int)r.left, (int)r.top, (int)r.right, (int)r.bottom);
            }
        }
#endif

        /* lit before: its own light; lit now: the light it is copied through */
        g_rec_light = (o->mode & POQHD_REC_LIT) ? o->light : light;
        g_rec_lv = (o->mode & POQHD_REC_LIT) ? o->lv : lv;
        g_rec_flip = o->flip;
        g_rec_text = m == POQHD_REC_TEXT ? &copy->text[o->art] : NULL;

        if (i < last_hole)
            hdart_carry_holed(dst, w, h, copy, i, last_hole, key, ox, oy, r, m);
        else
            hdart_list_add(dst, w, h, o->art, o->dx + ox, o->dy + oy, r, m, o->param, o->color);    }

    g_rec_text = NULL;

    g_rec_light = light;
    g_rec_lv = lv;
    g_rec_flip = flip;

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

/*
 * A line of text being drawn (DrawLine, CTextDevice::Out, OutInt; game
 * thread): its characters' paints (each one's shadow, then itself, every
 * paint twice), made one record when it ends.
 */
#define LINE_MAX 512

typedef struct
{
    WORD ch, fg;
    short x, y;
    BYTE adv;
    BOOL painted;
    short art;
    RECT r;
} LINEPAINT;

static struct
{
    int depth;
    BOOL in_char;               /* a character's paint under way: what it paints is the character's bitmap */
    short char_art;
    int char_mode, char_param;
    RECT char_r;
    BOOL char_painted;
    BYTE* dst;
    int cell, mode, param;
    int n;
    LINEPAINT p[LINE_MAX];
} g_line;

static void hdart_line_flush()
{
    int n = g_line.n;
    LINEPAINT* p = g_line.p;
    int dw, dh;
    RECT dclip;

    g_line.n = 0;

    POQHD_ART_LIST** to = n && g_gpu ? hdart_dst(g_line.dst, &dw, &dh, &dclip) : NULL;

    if (!to)
        return;

    /* a paint's shadow: the same character 1 pixel left and up, of another colour, just before it */
    short shadow_of[LINE_MAX];

    for (int i = 0; i < n; i++)
        shadow_of[i] = -1;

    for (int i = 0; i < n; i++)
        for (int j = i + 1; j < n && j <= i + 2 && shadow_of[i] < 0; j++)
            if (p[j].ch == p[i].ch && p[j].x == p[i].x - 1 && p[j].y == p[i].y - 1 && p[j].fg != p[i].fg)
                shadow_of[i] = (short)j;

    /* the characters, by row (a line is one) */
    static POQHD_TEXT_CELL cells[1 + LINE_MAX];
    int i = 0;

    while (i < n)
    {
        if (shadow_of[i] >= 0)
        {
            i++;
            continue;
        }

        int y = p[i].y, dx = p[i].x, m = 0;
        RECT box = { 0, 0, 0, 0 };
        POQHD_TEXT_HEAD* h = &cells[0].h;

        memset(h, 0, sizeof(*h));
        h->cell = (BYTE)g_line.cell;
        h->alpha = g_line.mode == POQHD_REC_HALF ? 8 : g_line.mode == POQHD_REC_LEVEL ? (BYTE)g_line.param : 16;

        for (; i < n && m < LINE_MAX; i++)
        {
            if (shadow_of[i] >= 0)
                continue;

            if (p[i].y != y)
                break;

            POQHD_TEXT_GLYPH* g = &cells[1 + m++].g;

            g->ch = p[i].ch;
            g->fg = p[i].fg;
            g->x = (short)(p[i].x - dx);
            g->adv = p[i].adv;
            g->art = p[i].art;
            g->shadow_art = -1;
            g->pad = p[i].painted ? POQHD_TEXT_PAINTED : 0;

            if (p[i].painted)
                UnionRect(&box, &box, &p[i].r);

            /* its shadow */
            for (int k = max(i - 2, 0); k < i; k++)
            {
                if (shadow_of[k] == i)
                {
                    g->shadow_art = p[k].art;
                    g->pad |= p[k].painted ? POQHD_TEXT_SHADOW_PAINTED : 0;
                    h->shadow = p[k].fg;
                    h->has_shadow = 1;

                    if (p[k].painted)
                        UnionRect(&box, &box, &p[k].r);
                }
            }
        }

        h->n = (WORD)m;

        if (m && box.right > box.left)
        {
            g_rec_text = cells;
            hdart_list_add(to, dw, dh, 0, dx, y, box, POQHD_REC_TEXT, 0, 0);
            g_rec_text = NULL;
        }
    }
}

void poqhd_hdart_text_begin()
{
    g_line.depth++;
}

void poqhd_hdart_text_end()
{
    if (--g_line.depth <= 0)
    {
        g_line.depth = 0;
        hdart_line_flush();
    }
}

void poqhd_hdart_text_char_start()
{
    g_line.in_char = TRUE;
    g_line.char_painted = FALSE;
    g_line.char_art = -1;
    g_line.char_mode = POQHD_REC_KEYED;
    g_line.char_param = 0;
}

void poqhd_hdart_text_char(BYTE* dst, int x, int y, int ch, int fg, int adv, int cell)
{
    BOOL painted = g_line.char_painted;

    g_line.in_char = FALSE;

    if (!g_gpu)
        return;

    if (g_line.n && (dst != g_line.dst || cell != g_line.cell || g_line.n == LINE_MAX))
        hdart_line_flush();

    /* every paint is done twice: the same again is the same paint */
    LINEPAINT* last = g_line.n ? &g_line.p[g_line.n - 1] : NULL;

    if (last && last->ch == ch && last->x == x && last->y == y && last->fg == (WORD)fg)
    {
        if (painted)
        {
            UnionRect(&last->r, &last->r, &g_line.char_r);
            last->painted = TRUE;
        }

        return;
    }

    if (!g_line.n)
    {
        g_line.dst = dst;
        g_line.cell = cell;
        g_line.mode = g_line.char_mode;
        g_line.param = g_line.char_param;
    }

    LINEPAINT* q = &g_line.p[g_line.n++];

    q->ch = (WORD)ch;
    q->fg = (WORD)fg;
    q->x = (short)x;
    q->y = (short)y;
    q->adv = (BYTE)min(max(adv, 0), 255);
    q->painted = painted;
    q->art = painted ? g_line.char_art : -1;
    q->r = painted ? g_line.char_r : (RECT){ 0, 0, 0, 0 };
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

#ifdef POQHD_DEV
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
#endif

    /* a picture of the game's resources (made into one now when it is not a buffer) */
    if (art < 0 && !listed && *(void**)self == g_rtbmp_vtbl)
        art = hdart_paper_art_make(self);

    /* a picture the game may have written into since (not those with a redrawn version: those it does not) */
    if (art >= 0 && all && *(void**)self == g_sbmp_vtbl && self[0x40] == 16 && mode != POQHD_REC_ALPHA &&
        g_art[art].state == POQHD_ART_ORIG)
        art = hdart_paper_now(self, art);

    /* clipped away (the fog's edge pieces outside the rectangle the ground is redrawn in): nothing drawn */
    if (r.right <= r.left || r.bottom <= r.top)
    {
        InterlockedIncrement(&g_rec_added);    /* followed */

        if (g_line.in_char)
        {
            g_line.char_art = -1;
            g_line.char_mode = mode;
            g_line.char_param = param;
            g_line.char_r = r;
            g_line.char_painted = FALSE;
        }

        return;
    }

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

    /* a character of the game's font: part of the line of text it is in (poqhd_hdart_text_char), not a record */
    if (g_line.in_char)
    {
        InterlockedIncrement(&g_rec_added);    /* followed */
        g_line.char_art = mode == POQHD_REC_KEYED || mode == POQHD_REC_HALF || mode == POQHD_REC_LEVEL ? art : -1;
        g_line.char_mode = mode;
        g_line.char_param = param;
        g_line.char_r = r;
        g_line.char_painted = r.right > r.left && r.bottom > r.top;
        return;
    }

    /*
     * Mirrored (InversePaint): the source's columns (rows) from its right
     * (bottom) edge, sx (sy) not used; as the whole picture mirrored, at
     * x + w - its width (y + h - its height). Left to right Gfx3D takes column
     * x + i from the source's column w - i, one past a mirror's (its first
     * column stays empty, the source's first is not drawn): the picture
     * mirrored one further right, as the game shows it (the bottom bar's
     * right statue, the only such paint seen). A buffer's records mirrored
     * are not followed.
     */
    if (g_paint_flip)
    {
        POQHD_ART* a = art >= 0 && mode != POQHD_REC_ALPHA ? &g_art[art] : NULL;

        if (a)
        {
            int fdx = (g_paint_flip & POQHD_FLIP_X) ? x + w - a->w + 1 : x - sx;

            /* the column left empty is not the picture's */
            if (r.left < fdx)
                r.left = fdx;

            g_rec_flip = g_paint_flip;
            hdart_list_add(to, dw, dh, art, fdx, (g_paint_flip & POQHD_FLIP_Y) ? y + h - a->h : y - sy, r, mode, param, 0);
            g_rec_flip = 0;
        }
        else
            hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);

        return;
    }


    if (art >= 0)
        hdart_list_add(to, dw, dh, art, x - sx, y - sy, r, mode, param, 0);
    else if (listed)
    {
        BOOL whole = FALSE;
        int patch = all ? hdart_buffer_patch(self, *from, &whole) : -1;

        if (!whole)
            hdart_list_carry(to, dw, dh, *from, x - sx, y - sy, r, mode, KEY565);

        if (patch >= 0)
            hdart_list_add(to, dw, dh, patch, x - sx, y - sy, r, mode, param, 0);
    }
    else
    {
#ifdef POQHD_DEV
        static int told;

        if (told < 12 && !IsBadReadPtr(self, 0x44))
        {
            told++;
            poqhd_log("gpu: unknown source %s %dx%d %dbpp flags %X\n", *(void**)self == g_rtbmp_vtbl ? "RTBMP" :
                *(void**)self == g_sbmp_vtbl ? "SBMP" : "other", *(int*)(self + 0xC), *(int*)(self + 0x10), self[0x40], (unsigned)flags);
        }
#endif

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


static int __attribute__((thiscall)) hdart_rtbmp_noclip(BYTE* self, BYTE* dst, int x, int y, DWORD flags)
{
    int r = g_rtbmp_noclip(self, dst, x, y, flags);
    hdart_painted(self, dst, x, y, *(int*)(self + 0xC), *(int*)(self + 0x10), 0, 0, NULL, flags, "RTBMP.NoClip");
    return r;
}

/* InversePaint (RTBMP; VPaper's draws nothing): direction 1 mirrored left to right, 2 top to bottom, else as Paint */
typedef int(__attribute__((thiscall))* PAINTINVERSEPROC)(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags,
    int dir, void* clip);
static PAINTINVERSEPROC g_rtbmp_inverse;

static int __attribute__((thiscall)) hdart_rtbmp_inverse(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags,
    int dir, void* clip)
{
    int r = g_rtbmp_inverse(self, dst, x, y, w, h, sx, sy, flags, dir, clip);
    g_paint_flip = dir == 1 ? POQHD_FLIP_X : dir == 2 ? POQHD_FLIP_Y : 0;
    hdart_painted(self, dst, x, y, w, h, dir == 1 ? 0 : sx, dir == 2 ? 0 : sy, clip, flags, "RTBMP.Inverse");
    g_paint_flip = 0;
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
        hdart_list_carry(to, dw, dh, *from, 0, 0, r, POQHD_REC_LIT, KEY565);    /* the scene: pixel to pixel */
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

/*
 * ---- the other drawing (GPU drawing) ----
 *
 * Every Gfx3D call that draws into a buffer: the buffer classes share their
 * virtual table's layout (0x0C-0x20 paint the object into the buffer given
 * first, 0x38-0x80 draw on the object itself), and the executable calls some
 * of them directly too. A call that adds no record drew what is not known:
 * the buffer's view gets an OTHER record, so the frame shows the game's
 * pixels there. All their arguments are 4 bytes (floats too): the calls are
 * passed on by count.
 */
#define TC __attribute__((thiscall))
#define P0
#define P1 , int a1
#define P2 P1, int a2
#define P3 P2, int a3
#define P4 P3, int a4
#define P5 P4, int a5
#define P6 P5, int a6
#define P7 P6, int a7
#define P8 P7, int a8
#define P9 P8, int a9
#define P10 P9, int a10
#define P11 P10, int a11
#define A0
#define A1 , a1
#define A2 A1, a2
#define A3 A2, a3
#define A4 A3, a4
#define A5 A4, a5
#define A6 A5, a6
#define A7 A6, a7
#define A8 A7, a8
#define A9 A8, a9
#define A10 A9, a10
#define A11 A10, a11

#define VSLOTS (0x8C / 4)

typedef struct
{
    void** vtbl;
    void* orig[VSLOTS];
} VORIG;

static VORIG g_vorig[8];
static int g_vorig_n;
static void* g_iorig[32];

static void* hdart_vorig(BYTE* self, int slot)
{
    void** v = *(void***)self;

    for (int i = 0; i < g_vorig_n; i++)
        if (g_vorig[i].vtbl == v)
            return g_vorig[i].orig[slot];

    return NULL;
}

/* drawn by a call that leaves no records: the GPU shows what the game drew there (all the buffer may be: `area` NULL) */
static void hdart_unknown(BYTE* dst, LONG before, const char* what, const RECT* area)
{
    if (!g_gpu || g_rec_added != before || TlsGetValue(g_tls))
        return;

    int dw, dh;
    RECT clip;
    POQHD_ART_LIST** to = hdart_dst(dst, &dw, &dh, &clip);

    if (!to || (area && !IntersectRect(&clip, &clip, area)))
        return;

    hdart_list_add(to, dw, dh, -1, 0, 0, clip, POQHD_REC_OTHER, 0, 0);

#ifdef POQHD_DEV
    /* each kind once */
    static const char* seen[64];
    static int seen_n;
    int i = 0;

    while (i < seen_n && seen[i] != what)
        i++;

    if (i == seen_n && seen_n < 64)
    {
        seen[seen_n++] = what;
        poqhd_log("hdart: drawn without records by %s into a %dx%d %s\n", what, dw, dh, hdart_dst_surface(dst) ? "surface" : "buffer");
    }
#endif
}

/* a virtual call: the object's own (its class's function in that slot) */
#define VSLOT(s, n, dst) \
    static int TC hdart_v##s(BYTE* self P##n) \
    { \
        LONG before = g_rec_added; \
        int r = ((int (TC*)(BYTE* P##n))hdart_vorig(self, 0x##s / 4))(self A##n); \
        hdart_unknown(dst, before, "slot " #s, NULL); \
        return r; \
    }

VSLOT(0C, 9, (BYTE*)a1)
VSLOT(10, 5, (BYTE*)a1)
VSLOT(14, 4, (BYTE*)a1)
VSLOT(18, 6, (BYTE*)a1)

/*
 * StretchPaint (dst, x, y, w, h, sx, sy, flags, source w, h, clip). Drawn at its own size (the map
 * window's marks are) it is a PaintRect, with its records; stretched, the GPU shows what the game drew
 * in its rectangle only.
 */
static int TC hdart_v1C(BYTE* self P11)
{
    LONG before = g_rec_added;
    int r = ((int (TC*)(BYTE* P11))hdart_vorig(self, 0x1C / 4))(self A11);

    if (g_rec_added == before)
    {
        if (a4 == a9 && a5 == a10 && (*(void**)self == g_rtbmp_vtbl || *(void**)self == g_sbmp_vtbl))
            hdart_painted(self, (BYTE*)a1, a2, a3, a4, a5, a6, a7, (const int*)a11, (DWORD)a8, "StretchPaint 1:1");
        else
        {
            RECT area = { a2, a3, a2 + a4, a3 + a5 };
            hdart_unknown((BYTE*)a1, before, "slot 1C", &area);
        }
    }

    return r;
}

VSLOT(20, 10, (BYTE*)a1)
VSLOT(38, 0, self)
VSLOT(3C, 0, self)
VSLOT(4C, 2, self)
VSLOT(50, 3, self)
VSLOT(54, 6, self)
VSLOT(58, 5, self)
VSLOT(5C, 1, self)
VSLOT(60, 6, self)
VSLOT(64, 5, self)
VSLOT(68, 1, self)
VSLOT(6C, 5, self)
VSLOT(70, 4, self)
VSLOT(74, 7, self)
VSLOT(78, 6, self)
/*
 * DBUF::Flat (x, y, sx, sy, map_w, map_h, levels, clip) and Flat3232 (x, y,
 * levels; a 32x32 map): what is in (x, y, map_w, map_h) is darkened pixel by
 * pixel by a level 0..8 of the map (row map_w long, from sx, sy): times
 * n / 8. That is black over it with alpha (8 - n) / 8: a picture of its
 * own, black where the level is 0 everywhere (a fill), nothing where 8.
 */
static int g_flat_depth;

static int hdart_art_shade(BYTE* alpha, int w, int h)
{
    DWORD hash = 2166136261u ^ (DWORD)(w * 31 + h) ^ 0x5AADEu;

    for (int i = 0; i < w * h; i++)
        hash = (hash ^ alpha[i]) * 16777619u;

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
    WORD* px = found < 0 ? calloc((size_t)w * h, 2) : NULL;    /* black */

    int slot = found < 0 && px && free_slot ? hdart_art_slot(bytes) : -1;

    if (slot >= 0)
    {
        POQHD_ART* b = &g_art[slot];

        b->hash = hash;
        b->w = w;
        b->h = h;
        b->orig = px;
        b->alpha = alpha;
        b->opaque = 0;
        b->state = POQHD_ART_ORIG;
        found = slot;
        *free_slot = found + 1;
        hdart_art_taken(found);
        alpha = NULL;
        px = NULL;
    }

    LeaveCriticalSection(&g_cs);
    free(px);
    free(alpha);
    return found;
}

static void hdart_flat(BYTE* self, int x, int y, int sx, int sy, int mw, int mh, const BYTE* map, const int* clip)
{
    int dw, dh;
    RECT dclip;
    POQHD_ART_LIST** to = g_gpu && !TlsGetValue(g_tls) && map ? hdart_dst(self, &dw, &dh, &dclip) : NULL;

    if (!to)
        return;

    RECT r = { x, y, x + mw, y + mh };

    hdart_rect_and(&r, dclip.left, dclip.top, dclip.right, dclip.bottom);

    if (clip && !IsBadReadPtr(clip, 16))
        hdart_rect_and(&r, clip[0], clip[1], clip[0] + clip[2], clip[1] + clip[3]);

    int w = r.right - r.left, h = r.bottom - r.top;

    InterlockedIncrement(&g_rec_added);    /* followed (also when it changes nothing) */

    if (w <= 0 || h <= 0 || w * h > 1 << 20 || IsBadReadPtr(map + (r.top - y + sy) * mw + (r.left - x + sx), 1))
        return;

    BYTE* alpha = malloc((size_t)w * h);
    int black = 0, clear = 0;

    if (!alpha)
        return;

    for (int j = 0; j < h; j++)
    {
        const BYTE* m = map + (r.top - y + sy + j) * mw + (r.left - x + sx);

        for (int i = 0; i < w; i++)
        {
            int n = min(m[i], 8);

            alpha[j * w + i] = (BYTE)(((8 - n) * 255 + 4) / 8);
            black += n == 0;
            clear += n == 8;
        }
    }

    if (clear == w * h)
        free(alpha);
    else if (black == w * h)
    {
        free(alpha);
        hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_FILL, 0, 0);
    }
    else
    {
        int art = hdart_art_shade(alpha, w, h);

        if (art >= 0)
            hdart_list_add(to, dw, dh, art, r.left, r.top, r, POQHD_REC_ALPHA, 0, 0);
        else
            hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
    }
}

static int TC hdart_v7C(BYTE* self, int x, int y, BYTE* map)
{
    if (!g_flat_depth)
        hdart_flat(self, x, y, 0, 0, 32, 32, map, NULL);

    g_flat_depth++;
    int r = ((int (TC*)(BYTE*, int, int, BYTE*))hdart_vorig(self, 0x7C / 4))(self, x, y, map);
    g_flat_depth--;
    return r;
}

static int TC hdart_v80(BYTE* self, int x, int y, int sx, int sy, int mw, int mh, BYTE* map, int* clip)
{
    if (!g_flat_depth)
        hdart_flat(self, x, y, sx, sy, mw, mh, map, clip);

    g_flat_depth++;
    int r = ((int (TC*)(BYTE*, int, int, int, int, int, int, BYTE*, int*))hdart_vorig(self, 0x80 / 4))(self, x, y, sx, sy, mw, mh, map, clip);
    g_flat_depth--;
    return r;
}

/* a direct call from the executable */
#define ISLOT(id, n, dst) \
    static int TC hdart_i##id(BYTE* self P##n) \
    { \
        LONG before = g_rec_added; \
        int r = ((int (TC*)(BYTE* P##n))g_iorig[id])(self A##n); \
        hdart_unknown(dst, before, g_inames[id], NULL); \
        return r; \
    }

static const char* g_inames[] =
{
    "?StretchPaint@DBUF@@UAEHPAV1@HHHHHHKHHPBVGRECT@@@Z",
    "",    /* VPaper's paints draw nothing */
    "",
    "",
    "",    /* CDD::Paint: hdart_cdd_painted */
    "",
    "?Out@CTextDevice@@QAEXPAVDBUF@@PA_WHHH@Z",
    "?OutInt@CTextDevice@@QAEXPAVDBUF@@HHHH@Z",
    "?SetPixel@DBUF@@UAEXHHH@Z",
    "?SetPixel@DBUF@@UAEXHABVGPOINT@@@Z",
    "?Rectangle@DBUF@@UAEXHHHHHHPBVGRECT@@@Z",
    "?Line@DBUF@@UAEXHHHHHPBVGRECT@@@Z",
    "?Flat@DBUF@@UAEXHHHHHHPAXPBVGRECT@@@Z",
    "?Flat3232@DBUF@@UAEXHHPAX@Z",
    "?DeclineByPixelShade@DBUF@@QAEXHHHH@Z",
    "?DeclineFast@DBUF@@UAEXHHHH@Z",
    "?Decline@DBUF@@UAEXHHHHH@Z",
    "?Convet565To555@DBUF@@UAEXXZ",
    "?Convet555To565@DBUF@@UAEXXZ",
    "?Clear@DBUF@@UAEXH@Z",
    "?Clear@DBUF@@UAEXHHHHHPAVGRECT@@@Z",
    "?FastClear16@DBUF@@UAEXHHHHHPAVGRECT@@@Z",
    "?FastClear16@DBUF@@UAEXH@Z",
};

ISLOT(0, 11, (BYTE*)a1)
ISLOT(1, 6, (BYTE*)a1)
ISLOT(2, 4, (BYTE*)a1)
ISLOT(3, 5, (BYTE*)a1)
ISLOT(4, 9, (BYTE*)a1)
ISLOT(5, 10, (BYTE*)a1)
/* POQ's CGfxRenderDevice::DrawLine (thiscall: rect, font, colour, shadow colour, -, GBK text, length, escapes): a line of text */
#define RVA_GFXDEV_VTBL 0x1FF648    /* CGfxRenderDevice's vtable */
#define RVA_DRAWLINE 0x188150

typedef int (TC* DRAWLINEPROC)(BYTE* self, void* r, void* font, int* colour, int* shadow, int* unused, char* text, int len, BOOL escapes);
static DRAWLINEPROC g_drawline;

static int TC hdart_drawline(BYTE* self, void* r, void* font, int* colour, int* shadow, int* unused, char* text, int len, BOOL escapes)
{
    poqhd_hdart_text_begin();
    int ret = g_drawline(self, r, font, colour, shadow, unused, text, len, escapes);
    poqhd_hdart_text_end();
    return ret;
}

/* CTextDevice::Out, OutInt: a line of text (within DrawLine, part of its line) */
#define TSLOT(id) \
    static int TC hdart_i##id(BYTE* self P5) \
    { \
        BOOL outer = g_line.depth == 0; \
        LONG before = g_rec_added; \
        poqhd_hdart_text_begin(); \
        int r = ((int (TC*)(BYTE* P5))g_iorig[id])(self A5); \
        poqhd_hdart_text_end(); \
        if (outer) \
            hdart_unknown((BYTE*)a1, before, g_inames[id], NULL); \
        return r; \
    }

TSLOT(6)
TSLOT(7)
ISLOT(8, 3, self)
ISLOT(9, 2, self)
ISLOT(10, 7, self)
ISLOT(11, 6, self)
ISLOT(12, 8, self)
ISLOT(13, 3, self)
ISLOT(14, 4, self)
ISLOT(15, 4, self)
ISLOT(16, 5, self)
ISLOT(17, 0, self)
ISLOT(18, 0, self)
ISLOT(19, 1, self)
ISLOT(20, 6, self)
ISLOT(21, 6, self)
ISLOT(22, 1, self)

static void* const g_iwrap[] =
{
    hdart_i0, hdart_i1, hdart_i2, hdart_i3, hdart_i4, hdart_i5, hdart_i6, hdart_i7, hdart_i8, hdart_i9, hdart_i10, hdart_i11,
    hdart_i12, hdart_i13, hdart_i14, hdart_i15, hdart_i16, hdart_i17, hdart_i18, hdart_i19, hdart_i20, hdart_i21, hdart_i22,
};

static const struct
{
    int slot;
    void* wrap;
    BOOL dbuf;    /* only a buffer's (a picture has nothing there, or its own) */
} g_vwrap[] =
{
    { 0x0C, hdart_v0C, FALSE }, { 0x10, hdart_v10, FALSE }, { 0x14, hdart_v14, FALSE }, { 0x18, hdart_v18, FALSE },
    { 0x1C, hdart_v1C, FALSE }, { 0x20, hdart_v20, FALSE }, { 0x38, hdart_v38, TRUE }, { 0x3C, hdart_v3C, TRUE },
    { 0x4C, hdart_v4C, TRUE }, { 0x50, hdart_v50, TRUE }, { 0x54, hdart_v54, TRUE }, { 0x58, hdart_v58, TRUE },
    { 0x5C, hdart_v5C, TRUE }, { 0x60, hdart_v60, TRUE }, { 0x64, hdart_v64, TRUE }, { 0x68, hdart_v68, TRUE },
    { 0x6C, hdart_v6C, TRUE }, { 0x70, hdart_v70, TRUE }, { 0x74, hdart_v74, TRUE }, { 0x78, hdart_v78, TRUE },
    { 0x7C, hdart_v7C, TRUE }, { 0x80, hdart_v80, TRUE },
};

/*
 * A ddraw surface (CDD) painted into a buffer: its records go along (as a
 * blit's); one without (the game wrote its pixels) is a picture of its pixels
 * as they are now when small, else the game's pixels are shown there. Into
 * another CDD with flags 0 (keyed) or 1 (opaque) it is a BltFast, which the
 * ddraw layer follows.
 */
static PAINTLONGPROC g_cdd_paint_long, g_imp_cdd_paint_long;

static void hdart_cdd_painted(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, const int* clip)
{
    if (!g_gpu || !dst || self == dst || TlsGetValue(g_tls))
        return;

    int dw, dh;
    RECT dclip, r = { x, y, x + w, y + h };
    POQHD_ART_LIST** to = hdart_dst(dst, &dw, &dh, &dclip);
    SURFACE* s = hdart_dst_surface(self);

    if (!to || (flags <= 1 && hdart_dst_surface(dst)))
        return;

    if (clip)
        hdart_rect_and(&r, clip[0], clip[1], clip[0] + clip[2], clip[1] + clip[3]);

    hdart_rect_and(&r, dclip.left, dclip.top, dclip.right, dclip.bottom);

    if (r.right <= r.left || r.bottom <= r.top)
        return;

    const char* how = "not known";
    int art = -1, mode = flags == 1 ? POQHD_REC_OPAQUE : POQHD_REC_KEYED;

    if (s && flags <= 1 && s->hd && s->hd->n)
    {
        how = "its records";
        hdart_list_carry(to, dw, dh, s->hd, x - sx, y - sy, r, mode, s->has_colorkey ? (WORD)s->colorkey : KEY565);
    }
    else if (s && flags <= 1 && s->bpp == 16 && s->surface && w > 0 && h > 0 && w * h <= 65536 &&
        sx >= 0 && sy >= 0 && sx + w <= s->width && sy + h <= s->height)
    {
        WORD* px = malloc((size_t)w * h * 2);

        if (px)
        {
            for (int j = 0; j < h; j++)
                memcpy(px + j * w, s->surface + (sy + j) * s->pitch + sx * 2, (size_t)w * 2);

            EnterCriticalSection(&g_cs);
            art = hdart_art_for(px, w, h, TRUE);    /* takes the pixels */
            LeaveCriticalSection(&g_cs);
        }

        if (art >= 0)
        {
            how = "its pixels now";
            hdart_list_add(to, dw, dh, art, x, y, r, mode, 0, 0);
        }
    }

    if (art < 0 && strcmp(how, "its records"))
        hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);

#ifdef POQHD_DEV
    static DWORD seen[32];
    static int seen_n;
    DWORD key = (s ? (DWORD)(s->width << 16 | s->height) : 0) ^ (flags << 28) ^ (DWORD)(w * 31 + h);
    int i = 0;

    while (i < seen_n && seen[i] != key)
        i++;

    if (i == seen_n && seen_n < 32)
    {
        seen[seen_n++] = key;
        poqhd_log("hdart: CDD painted: a %dx%d surface (%d records) %d,%d %dx%d flags %X into %dx%d at %d,%d: %s\n",
            s ? s->width : 0, s ? s->height : 0, s && s->hd ? s->hd->n : 0, sx, sy, w, h, (unsigned)flags, dw, dh, x, y, how);
    }
#endif
}

static int __attribute__((thiscall)) hdart_cdd_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    int r = g_cdd_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip);
    hdart_cdd_painted(self, dst, x, y, w, h, sx, sy, flags, clip);
    return r;
}

static int __attribute__((thiscall)) hdart_imp_cdd_paint_long(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    int r = g_imp_cdd_paint_long(self, dst, x, y, w, h, sx, sy, flags, clip);
    hdart_cdd_painted(self, dst, x, y, w, h, sx, sy, flags, clip);
    return r;
}

static BOOL hdart_in_module(HMODULE m, void* p)
{
    MEMORY_BASIC_INFORMATION mbi;
    return p && VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.AllocationBase == (void*)m;
}

static void* hdart_vtbl_patch(void** vtbl, int slot, void* hook);

/* VPaper's paints: stubs that draw nothing (analysis/gfx3d_primitives.md) */
static const char* const g_stub_names[] =
{
    "?Paint@VPaper@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z",
    "?Paint@VPaper@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z",
    "?PaintNoClip@VPaper@@UAEHPAVDBUF@@HHW4PAINT_TYPE@@@Z",
    "?RotatePaint@VPaper@@UAEHPAVDBUF@@HHMMPBVGRECT@@@Z",
    "?StretchPaint@VPaper@@UAEHPAVDBUF@@HHHHHHKHHPBVGRECT@@@Z",
    "?InversePaint@VPaper@@UAEHPAVDBUF@@HHHHHHKW4PAINT_DIRECTION@@PBVGRECT@@@Z",
};

static BOOL hdart_stub(HMODULE gfx, void* fn)
{
    for (int i = 0; i < (int)(sizeof(g_stub_names) / sizeof(g_stub_names[0])); i++)
        if (fn == (void*)GetProcAddress(gfx, g_stub_names[i]))
            return TRUE;

    return FALSE;
}

/* the drawing slots of a class not taken by a hook of their own */
static void hdart_vtbl_wrap(HMODULE gfx, const char* name, BOOL dbuf, int extra, void* extra_wrap)
{
    void** v = (void**)GetProcAddress(gfx, name);

    if (!v || g_vorig_n == sizeof(g_vorig) / sizeof(g_vorig[0]))
        return;

    VORIG* o = &g_vorig[g_vorig_n++];
    o->vtbl = v;

    for (int i = 0; i < (int)(sizeof(g_vwrap) / sizeof(g_vwrap[0])) + (extra ? 1 : 0); i++)
    {
        BOOL last = i == (int)(sizeof(g_vwrap) / sizeof(g_vwrap[0]));
        int slot = last ? extra : g_vwrap[i].slot;

        if ((!last && g_vwrap[i].dbuf && !dbuf) || !hdart_in_module(gfx, v[slot / 4]) || hdart_stub(gfx, v[slot / 4]))
            continue;

        o->orig[slot / 4] = v[slot / 4];
        hdart_vtbl_patch(v, slot / 4, last ? extra_wrap : g_vwrap[i].wrap);
    }
}

POQHD_ART_LIST* poqhd_hdart_buffer_records(BYTE* buf)
{
    EnterCriticalSection(&g_cs);

    /* a ddraw surface's (CDD), or one of the game's buffers' */
    SURFACE* s = hdart_dst_surface(buf);
    POQHD_ART_LIST** lp = s ? &s->hd : hdart_buffer_list(buf, FALSE);
    POQHD_ART_LIST* c = NULL;

    if (lp && *lp)
    {
        size_t size = offsetof(POQHD_ART_LIST, r) + (size_t)(*lp)->n * sizeof(POQHD_ART_REC);

        if ((c = malloc(size)))
            memcpy(c, *lp, size);
    }

    LeaveCriticalSection(&g_cs);
    return c;
}

void poqhd_hdart_divert(BYTE* buf)
{
    int w, h;
    RECT clip;

    free(g_diverted);
    g_diverted = NULL;
    g_divert_from = buf ? hdart_dst(buf, &w, &h, &clip) : NULL;
}

POQHD_ART_LIST* poqhd_hdart_divert_end()
{
    POQHD_ART_LIST* l = g_diverted;

    g_divert_from = NULL;
    g_diverted = NULL;
    return l;
}

POQHD_ART_LIST* poqhd_hdart_list_part(const POQHD_ART_LIST* l, int x, int y, int w, int h)
{
    if (!l || !l->n)
        return NULL;

    POQHD_ART_LIST* c = malloc(offsetof(POQHD_ART_LIST, r) + (size_t)l->n * sizeof(POQHD_ART_REC));

    if (!c)
        return NULL;

    memcpy(c, l, offsetof(POQHD_ART_LIST, r));
    c->n = 0;

    for (int i = 0; i < l->n; i++)
    {
        POQHD_ART_REC r = l->r[i];
        int x0 = max(r.x0, x), y0 = max(r.y0, y), x1 = min(r.x1, x + w), y1 = min(r.y1, y + h);

        if (x1 <= x0 || y1 <= y0)
            continue;

        r.x0 = (short)(x0 - x);
        r.y0 = (short)(y0 - y);
        r.x1 = (short)(x1 - x);
        r.y1 = (short)(y1 - y);
        r.dx = (short)(r.dx - x);
        r.dy = (short)(r.dy - y);
        c->r[c->n++] = r;
    }

    if (!c->n)
    {
        free(c);
        return NULL;
    }

    return c;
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
        keyed ? POQHD_REC_KEYED : POQHD_REC_OPAQUE, (WORD)src->colorkey);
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
#ifdef POQHD_DEV
    /* a file named gc_test in the game folder: the table's entries are let go early and often */
    char gc_test[MAX_PATH];
    _snprintf(gc_test, sizeof(gc_test), "%sgc_test", g_config.game_path);

    if (GetFileAttributesA(gc_test) != INVALID_FILE_ATTRIBUTES)
    {
        g_gc_from = 1000;
        g_art_age = 120;
        poqhd_log("hdart: gc_test: entries let go from 1000 on, unused for 120 frames\n");
    }
#endif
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
    /* (SBMP's 0x14 is VPaper's PaintNoClip, which draws nothing; its own is 0x88) */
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
            g_cdd_paint_long = hdart_vtbl_patch(cdd, 0x0C / 4, (void*)hdart_cdd_paint_long);
        }

        g_imp_cdd_paint_long = (PAINTLONGPROC)GetProcAddress(gfx, "?Paint@CDD@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z");
        hdart_import_patch(exe, (void*)g_imp_cdd_paint_long, (void*)hdart_imp_cdd_paint_long);

        g_imp_clear = (CLEARPROC)GetProcAddress(gfx, "?Clear@DBUF@@UAEXHHHHH@Z");
        g_imp_fclear = (CLEARPROC)GetProcAddress(gfx, "?FastClear16@DBUF@@UAEXHHHHH@Z");
        hdart_import_patch(exe, (void*)g_imp_clear, (void*)hdart_imp_clear);
        hdart_import_patch(exe, (void*)g_imp_fclear, (void*)hdart_imp_fclear);

        g_rtbmp_inverse = hdart_vtbl_patch(rtbmp, 0x20 / 4, (void*)hdart_rtbmp_inverse);

        /* the other drawing: what it drew is the game's */
        hdart_vtbl_wrap(gfx, "??_7DBUF@@6B@", TRUE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7CDD@@6B@", TRUE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7SBMP@@6B@", TRUE, g_imp_noclip ? 0x88 : 0, (void*)hdart_imp_noclip);    /* its own PaintNoClip: a picture */
        hdart_vtbl_wrap(gfx, "??_7WINDBUF@@6B@", TRUE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7RTBMP@@6B@", FALSE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7VPaper@@6B@", FALSE, 0, NULL);

        int imports = 0;

        for (int i = 0; i < (int)(sizeof(g_inames) / sizeof(g_inames[0])); i++)
        {
            g_iorig[i] = g_inames[i][0] ? GetProcAddress(gfx, g_inames[i]) : NULL;
            imports += hdart_import_patch(exe, g_iorig[i], g_iwrap[i]) != NULL;
        }

        /* DrawLine, where it is (its slot holds it or an incremental link thunk to it) */
        void** dev = (void**)(exe + RVA_GFXDEV_VTBL);
        BYTE* at = !IsBadReadPtr(dev, 0x68) ? (BYTE*)dev[0x64 / 4] : NULL;
        BYTE* to = at && !IsBadReadPtr(at, 5) && at[0] == 0xE9 ? at + 5 + *(int*)(at + 1) : at;

        if (to == exe + RVA_DRAWLINE)
            g_drawline = (DRAWLINEPROC)hdart_vtbl_patch(dev, 0x64 / 4, (void*)hdart_drawline);

        poqhd_log("hdart: %d drawing classes, %d drawing imports followed, text lines %s\n", g_vorig_n, imports,
            g_drawline ? "by DrawLine" : "by character (DrawLine not where expected)");
    }

    g_create_xbmp = hdart_import_patch(exe, create, (void*)hdart_create_xbmp);
    g_on = g_create_xbmp != NULL;
    g_gpu = g_on && g_poqhd.gpu_draw;
    poqhd_log("hdart: %d redrawn pictures, %d in packs (world %d, UI %d, sprites %d), %s%s\n", g_avail_n, g_pak_n, g_paks[0].n, g_paks[1].n,
        g_paks[2].n, g_on ? "on" : "CreateXBmp import not found, off",
        g_gpu ? ", GPU drawing (test)" : "");
}

BOOL poqhd_hdart_on()
{
    return g_on;
}
