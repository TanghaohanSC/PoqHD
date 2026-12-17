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
 * GPU drawing (gpu_draw=1): every picture is remembered, and every paint,
 * fill, copy and line of text is recorded with how it is drawn (keyed, opaque,
 * 50%, ...). The GPU draws the frame from the records at the screen's
 * resolution (redrawn pictures where there are), square by square: a square
 * where something was drawn in a way not recorded (pixels written directly)
 * shows the game's frame as before. The development build also redoes the
 * frame from the records on the CPU at the game's resolution and compares it
 * with the game's frame, square by square.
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
        /* kept as long as the entry: counted with it */
        EnterCriticalSection(&g_cs);
        a->bytes += w * h * 4;
        g_art_bytes += (size_t)w * h * 4;
        LeaveCriticalSection(&g_cs);
        a->hd = px;
        a->hd_w = (int)w;
        a->hd_h = (int)h;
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
 * pixel, rounded up (1080p 2, 4K 3), 2 to 4. A picture redrawn larger is
 * reduced to it when it is read (the packs are 2x: none at present).
 */
static int hdart_pak_scale()
{
    float k = g_ddraw.width ? (float)g_ddraw.render.viewport.width / g_ddraw.width : 2.0f;
    int s = (int)ceilf(k - 0.05f);

    return s < 2 ? 2 : s > 4 ? 4 : s;
}

/*
 * RGBA (straight) reduced from sw x sh to dw x dh, each pixel the average of
 * the area it covers, its colour weighted by alpha (a see-through pixel's
 * colour does not show at the edges). Row by row: a few rows in memory.
 */
BYTE* poqhd_rgba_reduce(const BYTE* src, int sw, int sh, int dw, int dh)
{
    float* acc = malloc((size_t)dw * 8 * sizeof(float));    /* per pixel: colour times alpha, alpha, colour, - */
    BYTE* out = malloc((size_t)dw * dh * 4);

    if (!acc || !out)
    {
        free(acc);
        free(out);
        return NULL;
    }

    float fx = (float)sw / dw, fy = (float)sh / dh;

    for (int y = 0; y < dh; y++)
    {
        float ya = y * fy, yb = ya + fy;

        memset(acc, 0, (size_t)dw * 8 * sizeof(float));

        for (int j = (int)ya; j < sh && j < yb; j++)
        {
            float wy = min(yb, j + 1.0f) - max(ya, (float)j);
            const BYTE* row = src + (size_t)j * sw * 4;

            for (int x = 0; x < dw; x++)
            {
                float xa = x * fx, xb = xa + fx;
                float* q = acc + x * 8;

                for (int i = (int)xa; i < sw && i < xb; i++)
                {
                    const BYTE* p = row + i * 4;
                    float w = (min(xb, i + 1.0f) - max(xa, (float)i)) * wy, wa = w * p[3];

                    for (int c = 0; c < 3; c++)
                    {
                        q[c] += p[c] * wa;
                        q[4 + c] += p[c] * w;
                    }

                    q[3] += wa;
                }
            }
        }

        for (int x = 0; x < dw; x++)
        {
            const float* q = acc + x * 8;
            BYTE* o = out + ((size_t)y * dw + x) * 4;

            for (int c = 0; c < 3; c++)
                o[c] = (BYTE)min(255.0f, (q[3] > 0.0f ? q[c] / q[3] : q[4 + c] / (fx * fy)) + 0.5f);

            o[3] = (BYTE)min(255.0f, q[3] / (fx * fy) + 0.5f);
        }
    }

    free(acc);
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
 * The entry of this hash and size (with_alpha: one with alpha levels), marked
 * used now: the caller makes its record after leaving g_cs, and an entry not
 * drawn for a while must not be let go (hdart_gc) in between. -1: none;
 * *free_slot: where a new one goes (NULL: no room). Under g_cs.
 */
static int hdart_by_hash(DWORD hash, int w, int h, BOOL with_alpha, int** free_slot)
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

        POQHD_ART* a = &g_art[*e - 1];

        if (a->hash == hash && a->w == w && a->h == h && (!with_alpha || a->alpha))
        {
            a->used = g_tick;
            return *e - 1;
        }
    }

    return -1;
}

/*
 * The picture entry for these pixels (taken over): the same picture loaded
 * again is one entry. Without all only pictures that have a redrawn version
 * get one. Returns -1 if there is none. Under g_cs.
 */
static int hdart_art_for(WORD* px, int w, int h, BOOL all)
{
    DWORD hash = poqhd_art_hash(px, w, h);
    int* free_slot;
    int found = hdart_by_hash(hash, w, h, FALSE, &free_slot);

    if (found >= 0)
    {
        free(px);
        return found;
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
    PAPER* s = hdart_paper_find(p);

    /* new: the first slot let go or empty */
    for (int i = 0; i < PAPER_SLOTS && !s; i++)
    {
        PAPER* c = &g_paper[(h + i) & (PAPER_SLOTS - 1)];

        if (c->paper <= (BYTE*)1)
        {
            g_paper_tombs -= c->paper == (BYTE*)1;
            s = c;
        }
    }

    if (s)
    {
        s->paper = p;
        s->art = art;
        s->raw = 0;
        s->own = 0;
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

WORD* poqhd_hdart_pixels(BYTE* paper, int w, int h)
{
    BYTE* canvas = g_create_sbmp ? g_create_sbmp(w, h) : NULL;

    if (!canvas)
        return NULL;

    WORD* px = *(WORD**)(canvas + DBUF_PIXELS);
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
    BYTE* px = poqhd_dbuf_lock(paper);
    int pitch = *(int*)(paper + DBUF_PITCH);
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
        poqhd_dbuf_unlock(paper);

    return px ? hash | 1 : 0;
}

/*
 * The entry of a game picture (SBMP) as it is now: the game writes into some
 * after loading them; then they get an entry of their own, kept up to date.
 */
static int hdart_paper_now(BYTE* self, int art)
{
    PAPER* p = hdart_paper_find(self);
    int w = *(int*)(self + DBUF_W), h = *(int*)(self + DBUF_H);
    DWORD raw = p ? hdart_raw_hash(self, w, h) : 0;

    if (!raw || p->raw == raw)
        return p && p->own ? p->own - 1 : art;

    WORD* px = poqhd_hdart_pixels(self, w, h);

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
 * The entry of a picture with alpha levels (0..255 a pixel, taken over): px
 * its pixels (NULL: black), hash made from both. The same one painted again
 * is one entry. -1 if there is no room.
 */
static int hdart_alpha_entry(DWORD hash, int w, int h, const WORD* px, BYTE* levels)
{
    size_t n = (size_t)w * h;
    int* free_slot;

    EnterCriticalSection(&g_cs);

    int found = hdart_by_hash(hash, w, h, TRUE, &free_slot);
    WORD* orig = found < 0 && free_slot ? malloc(n * 2) : NULL;

    if (orig && (found = hdart_art_slot(n * 3)) >= 0)
    {
        POQHD_ART* b = &g_art[found];

        if (px)
            memcpy(orig, px, n * 2);
        else
            memset(orig, 0, n * 2);

        b->hash = hash;
        b->w = w;
        b->h = h;
        b->orig = orig;
        b->alpha = levels;
        b->state = POQHD_ART_ORIG;
        *free_slot = found + 1;
        hdart_art_taken(found);
        orig = NULL;
        levels = NULL;
    }

    LeaveCriticalSection(&g_cs);
    free(orig);
    free(levels);
    return found;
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
    BOOL ok = black && white && levels && *(WORD**)(black + DBUF_PIXELS) && *(WORD**)(white + DBUF_PIXELS);

    if (ok)
    {
        WORD* pb = *(WORD**)(black + DBUF_PIXELS);
        WORD* pw = *(WORD**)(white + DBUF_PIXELS);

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
#ifdef POQHD_DEV
                if (!ok)
                    poqhd_log("gpu: alpha at %d,%d of %08X: picture %04X, on black %04X, on white %04X\n", i + cx, j + cy,
                        (unsigned)a->hash, s, b, wh);
#endif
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

    return hdart_alpha_entry(hash ^ 0xA1FA, w, h, a->orig, levels);
}

/* a picture's entry, made from its pixels now if it has none (GPU drawing) */
static int hdart_paper_art_make(BYTE* p)
{
    int art = hdart_paper_art(p);

    if (art >= 0 || IsBadReadPtr(p, 0x44))
        return art;

    int w = *(int*)(p + DBUF_W), h = *(int*)(p + DBUF_H);

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || p[DBUF_BPP] != 16)
        return -1;

    WORD* px = poqhd_hdart_pixels(p, w, h);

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
    int* free_slot;

    EnterCriticalSection(&g_cs);
    int art = hdart_by_hash(hash, pw, ph, FALSE, &free_slot);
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

        /* scaled down, each page pixel the average of the redrawn pixels it covers */
        BYTE* small = poqhd_rgba_reduce(hd, (int)hw, (int)hh, pw, ph);

        page = small ? malloc((size_t)pw * ph * 2) : NULL;

        for (int i = 0; page && i < pw * ph; i++)
        {
            const BYTE* q = small + i * 4;
            WORD c = (WORD)(((q[0] >> 3) << 11) | ((q[1] >> 2) << 5) | (q[2] >> 3));

            /* see-through where the redrawn one mostly is */
            page[i] = q[3] < 128 ? KEY565 : c == KEY565 ? KEY565 ^ 0x20 : c;
            opaque &= q[3] >= 128;
        }

        free(small);

        if (!page)
        {
            free(hd);
            return NULL;
        }
    }

    BYTE* canvas = g_create_sbmp(pw, ph);
    WORD* dst = canvas ? *(WORD**)(canvas + DBUF_PIXELS) : NULL;

    if (!dst)
    {
        free(page);
        free(hd);
        return NULL;
    }

    /* again: the table may have been gone over meanwhile (hdart_gc); not read above: no page to make it of */
    EnterCriticalSection(&g_cs);
    art = hdart_by_hash(hash, pw, ph, FALSE, &free_slot);

    if (art < 0 && page && free_slot && (art = hdart_art_slot((size_t)pw * ph * 2 + (size_t)hw * hh * 4)) >= 0)
    {
        POQHD_ART* a = &g_art[art];

        a->hash = hash;
        a->w = pw;
        a->h = ph;
        a->orig = page;
        a->opaque = (BYTE)opaque;
        a->hd = hd;
        a->hd_w = (int)hw;
        a->hd_h = (int)hh;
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
    int w = *(int*)(p + DBUF_W), h = *(int*)(p + DBUF_H);

    if (w <= 0 || h <= 0 || w > 2048 || h > 2048 || p[DBUF_BPP] != 16)
        return r;

    WORD* px = poqhd_hdart_pixels(p, w, h);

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

    int w = *(int*)(p + DBUF_W), h = *(int*)(p + DBUF_H);
    WORD* px = w > 0 && h > 0 && w <= 2048 && h <= 2048 && p[DBUF_BPP] == 16 ? poqhd_hdart_pixels(p, w, h) : NULL;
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
 * composed on before they go to the screen), by buffer. A buffer let go
 * leaves a tombstone (a look goes on past it); many of them: the table is
 * put up again.
 */
#define BUFFER_SLOTS 1024

typedef struct
{
    BYTE* buf;                  /* 1: let go */
    POQHD_ART_LIST* list;
} BUFFER;

static BUFFER g_buffer[BUFFER_SLOTS];
static int g_buffer_tombs;

static DWORD hdart_buffer_slot(BYTE* buf)
{
    return ((DWORD)buf >> 4) * 2654435761u >> 22;
}

static POQHD_ART_LIST** hdart_buffer_list(BYTE* buf, BOOL create)
{
    DWORD h = hdart_buffer_slot(buf);
    BUFFER* tomb = NULL;

    for (int i = 0; i < BUFFER_SLOTS; i++)
    {
        BUFFER* s = &g_buffer[(h + i) & (BUFFER_SLOTS - 1)];

        if (s->buf == buf)
            return &s->list;

        if (s->buf == (BYTE*)1 && !tomb)
            tomb = s;

        if (!s->buf)
        {
            tomb = tomb ? tomb : s;
            break;
        }
    }

    if (!create || !tomb)
        return NULL;

    g_buffer_tombs -= tomb->buf == (BYTE*)1;
    tomb->buf = buf;
    tomb->list = NULL;
    return &tomb->list;
}

static void hdart_buffer_remove(BYTE* buf)
{
    POQHD_ART_LIST** l = hdart_buffer_list(buf, FALSE);

    if (!l)
        return;

    BUFFER* s = (BUFFER*)((BYTE*)l - offsetof(BUFFER, list));

    free(*l);
    s->buf = (BYTE*)1;
    s->list = NULL;

    if (++g_buffer_tombs > BUFFER_SLOTS / 4)
    {
        BUFFER live[BUFFER_SLOTS];
        int n = 0;

        for (int i = 0; i < BUFFER_SLOTS; i++)
            if (g_buffer[i].buf > (BYTE*)1)
                live[n++] = g_buffer[i];

        memset(g_buffer, 0, sizeof(g_buffer));
        g_buffer_tombs = 0;

        for (int i = 0; i < n; i++)
            *hdart_buffer_list(live[i].buf, TRUE) = live[i].list;
    }
}

/* whether the picture drawn at dx, dy (mirrored: flip) has no transparent pixel in r */
static BOOL hdart_art_opaque(int art, RECT r, int dx, int dy, int flip)
{
    POQHD_ART* a = poqhd_art(art);

    if (!a)
        return FALSE;

    if (a->opaque)
        return TRUE;

    int x0 = r.left - dx, y0 = r.top - dy, x1 = r.right - dx, y1 = r.bottom - dy;

    if (flip & POQHD_FLIP_X)
    {
        int t = x0;
        x0 = a->w - x1;
        x1 = a->w - t;
    }

    if (flip & POQHD_FLIP_Y)
    {
        int t = y0;
        y0 = a->h - y1;
        y1 = a->h - t;
    }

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
 * whose own pixels are all covered goes. A buffer redrawn piece by piece is
 * covered by many records together, never by one.
 */
static void hdart_list_prune(POQHD_ART_LIST* l, int w, int h)
{
    BYTE* cov = w > 0 && h > 0 ? calloc((size_t)w * h, 1) : NULL;

    if (!cov)
        return;

    for (int i = l->n - 1; i >= 0; i--)
    {
        POQHD_ART_REC* r = &l->r[i];
        int base = r->mode & ~POQHD_REC_LIT;
        POQHD_ART* a = poqhd_rec_art(r);
        BOOL pic = a != NULL;
        BOOL covers = base == POQHD_REC_FILL || base == POQHD_REC_TWIN || base == POQHD_REC_OPAQUE || base == POQHD_REC_KEYED;
        int x0 = max(r->x0, 0), y0 = max(r->y0, 0), x1 = min(r->x1, w), y1 = min(r->y1, h);
        BOOL seen = FALSE;

        if (pic && (r->x0 - r->dx < 0 || r->y0 - r->dy < 0 || r->x1 - r->dx > a->w || r->y1 - r->dy > a->h))
            pic = FALSE, covers = FALSE;

        /* a keyed picture's see-through pixels neither show nor cover */
        BOOL keyed = pic && base != POQHD_REC_OPAQUE;

        for (int y = y0; y < y1; y++)
        {
            BYTE* c = cov + (size_t)y * w;
            const WORD* o = keyed ? a->orig + ((r->flip & POQHD_FLIP_Y) ? a->h - 1 - (y - r->dy) : y - r->dy) * a->w : NULL;

            for (int x = x0; x < x1; x++)
            {
                if (o && o[(r->flip & POQHD_FLIP_X) ? a->w - 1 - (x - r->dx) : x - r->dx] == KEY565)
                    continue;

                seen |= !c[x];

                if (covers)
                    c[x] = 1;
            }
        }

        if (!seen)
            r->art = -2;    /* gone */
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
static LONG g_rec_twin;     /* the next twin records' strokes (POQHD_ART_LIST.twin) */

/*
 * The world's twin (poqhd.h): the buffer it is of, the strokes made, those
 * the renderer has not taken yet (made on the game thread, taken on the
 * render thread, under cs). The buffer's list holds what was drawn into it
 * since the last stroke.
 */
static struct
{
    SURFACE* s;                 /* NULL: none */
    LONG seq;                   /* strokes made */
    BOOL dropped;               /* strokes were lost: none made until it is made anew */
    volatile LONG anew;         /* the renderer asks for it made anew */
    CRITICAL_SECTION cs;
    POQHD_TWIN_STROKE* head;
    POQHD_TWIN_STROKE** tail;
    int waiting;
    size_t bytes;
#ifdef POQHD_DEV
    DWORD checked;              /* when the buffer was last given to compare with */
    LONG check_seq;             /* the strokes then */
#endif
} g_twin;

static BOOL hdart_twin_record(int art, RECT r, int mode);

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

    POQHD_ART* a = poqhd_art(shadow ? g->shadow_art : g->art);

    /* the bitmap's entry since let go: not known */
    *art = a && a->serial == (shadow ? g->shadow_serial : g->serial) ? (int)(a - g_art) : -1;
    *x = r->dx + g->x + shadow;
    *y = r->dy + shadow;
    return (g->pad & (shadow ? POQHD_TEXT_SHADOW_PAINTED : POQHD_TEXT_PAINTED)) != 0;
}

/*
 * Drawn over without anything showing through (x0, y0 - x1, y1): the records
 * within it are gone, one it hides on one side is cut back to the rest (when
 * that is one rectangle). With same (a keyed picture): only that picture at
 * that place, painted again; where it was it is solid again, whatever was
 * drawn between (a cell the game redraws where something moved: the ground
 * tile, then what is over it). Not one painted opaque: its see-through pixels
 * are not painted again.
 */
static void hdart_list_cover(POQHD_ART_LIST* l, int x0, int y0, int x1, int y1, const POQHD_ART_REC* same)
{
    int k = 0;

    for (int i = 0; i < l->n; i++)
    {
        POQHD_ART_REC o = l->r[i];
        int base = o.mode & ~POQHD_REC_LIT;

        if (o.x0 < x1 && o.x1 > x0 && o.y0 < y1 && o.y1 > y0 &&
            (!same || (o.art == same->art && o.serial == same->serial && o.dx == same->dx && o.dy == same->dy &&
            o.flip == same->flip && base != POQHD_REC_OPAQUE && base != POQHD_REC_TEXT)))
        {
            if (o.x0 >= x0 && o.y0 >= y0 && o.x1 <= x1 && o.y1 <= y1)
                continue;

            if (o.y0 >= y0 && o.y1 <= y1)
            {
                if (o.x0 >= x0)
                    o.x0 = (short)x1;
                else if (o.x1 <= x1)
                    o.x1 = (short)x0;
            }
            else if (o.x0 >= x0 && o.x1 <= x1)
            {
                if (o.y0 >= y0)
                    o.y0 = (short)y1;
                else if (o.y1 <= y1)
                    o.y1 = (short)y0;
            }
        }

        l->r[k++] = o;
    }

    l->n = k;
}

/* whether record r (its picture a, NULL: none known) draws the pixel x, y: not where a keyed picture is see-through */
static BOOL hdart_rec_draws(const POQHD_ART_REC* r, const POQHD_ART* a, int x, int y)
{
    if (!a || (r->mode & ~POQHD_REC_LIT) == POQHD_REC_OPAQUE)
        return TRUE;

    int px = x - r->dx, py = y - r->dy;

    if (px < 0 || py < 0 || px >= a->w || py >= a->h)
        return TRUE;

    if (r->flip & POQHD_FLIP_X)
        px = a->w - 1 - px;

    if (r->flip & POQHD_FLIP_Y)
        py = a->h - 1 - py;

    return a->orig[py * a->w + px] != KEY565;
}

#define JOIN_PIECES 32       /* the most pieces of one picture joined */
#define JOIN_BUDGET 16384    /* pixels looked at to join a piece: more, and it stays a piece of its own */

/*
 * Whether a record of l from..to (not one of skip, ascending) draws where p
 * (its picture a) does; TRUE too when the pixels to look at run out (budget).
 */
static BOOL hdart_list_draws_over(const POQHD_ART_LIST* l, int from, int to, const int* skip, int skip_n,
    const POQHD_ART_REC* p, const POQHD_ART* a, int* budget)
{
    int s = 0;

    for (int k = from; k < to; k++)
    {
        while (s < skip_n && skip[s] < k)
            s++;

        if (s < skip_n && skip[s] == k)
            continue;

        const POQHD_ART_REC* q = &l->r[k];
        int x0 = max(q->x0, p->x0), y0 = max(q->y0, p->y0), x1 = min(q->x1, p->x1), y1 = min(q->y1, p->y1);

        if (x0 >= x1 || y0 >= y1)
            continue;

        const POQHD_ART* qa = poqhd_rec_art(q);

        if ((*budget -= (x1 - x0) * (y1 - y0)) < 0)
            return TRUE;

        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++)
                if (hdart_rec_draws(p, a, x, y) && hdart_rec_draws(q, qa, x, y))
                    return TRUE;
    }

    return FALSE;
}

/* whether the n rectangles are all of their bounding box b, overlapping (again) or only touching */
static BOOL hdart_rects_whole(const POQHD_ART_REC* const* r, int n, RECT b, BOOL again)
{
    int xs[2 * (JOIN_PIECES + 1)], nx = 0;
    LONGLONG area = 0;

    for (int i = 0; i < n; i++)
    {
        /* the edges across, in order */
        for (int e = 0; e < 2; e++)
        {
            int x = e ? r[i]->x1 : r[i]->x0, k = nx++;

            for (; k > 0 && xs[k - 1] > x; k--)
                xs[k] = xs[k - 1];

            xs[k] = x;
        }

        area += (LONGLONG)(r[i]->x1 - r[i]->x0) * (r[i]->y1 - r[i]->y0);
    }

    if (!again && area != (LONGLONG)(b.right - b.left) * (b.bottom - b.top))
        return FALSE;

    /* each column between two edges covered from top to bottom */
    for (int i = 0; i + 1 < nx; i++)
    {
        int top = b.top;
        BOOL grew = xs[i] < xs[i + 1];

        while (grew && top < b.bottom)
        {
            grew = FALSE;

            for (int k = 0; k < n; k++)
            {
                if (r[k]->x0 <= xs[i] && r[k]->x1 >= xs[i + 1] && r[k]->y0 <= top && r[k]->y1 > top)
                {
                    top = r[k]->y1;
                    grew = TRUE;
                }
            }
        }

        if (xs[i] < xs[i + 1] && top < b.bottom)
            return FALSE;
    }

    return TRUE;
}

/*
 * A picture painted again at the same place in pieces (a buffer moved a strip
 * at a time: each step paints the part newly in view; moved across, a corner
 * piece too): the newest piece n and the older ones become
 * one when together they are a whole rectangle. In n's place, unless what was
 * drawn after an older piece draws where it does (it would now be over that);
 * else in the oldest one's, unless what was drawn between it and a later piece
 * draws where that does (it would now be under that): TRUE, n is in it now. Keyed or
 * opaque, the pieces may overlap (painted again: the same pixels); blended,
 * they only touch (each pixel blended once).
 */
static BOOL hdart_list_join(POQHD_ART_LIST* l, POQHD_ART_REC* n)
{
    const POQHD_ART* a = poqhd_rec_art(n);
    int base = n->mode & ~POQHD_REC_LIT;
    BOOL again = base == POQHD_REC_KEYED || base == POQHD_REC_OPAQUE;
    const POQHD_ART_REC* piece[JOIN_PIECES + 1];
    int at[JOIN_PIECES], k = 0;

    if (!a)
        return FALSE;

    for (int i = 0; i < l->n; i++)
    {
        const POQHD_ART_REC* o = &l->r[i];

        if (o->art != n->art || o->serial != n->serial || o->dx != n->dx || o->dy != n->dy || o->mode != n->mode ||
            o->param != n->param || o->flip != n->flip || o->light != n->light || o->lv != n->lv)
            continue;

        if (k == JOIN_PIECES)
            return FALSE;

        piece[k] = o;
        at[k++] = i;
    }

    RECT b = { n->x0, n->y0, n->x1, n->y1 };

    piece[k] = n;

    for (int j = 0; j < k; j++)
    {
        b.left = min(b.left, piece[j]->x0);
        b.top = min(b.top, piece[j]->y0);
        b.right = max(b.right, piece[j]->x1);
        b.bottom = max(b.bottom, piece[j]->y1);
    }

    if (!k || !hdart_rects_whole(piece, k + 1, b, again))
        return FALSE;

    /* in the oldest piece's place (scrolled: nothing drawn since is where the new piece is), else in n's */
    int budget = JOIN_BUDGET;
    BOOL low = TRUE, high = TRUE;

    for (int j = 1; j <= k && low; j++)
        low = !hdart_list_draws_over(l, at[0] + 1, j < k ? at[j] : l->n, at, k, piece[j], a, &budget);

    for (int j = 0; j < k && !low && high; j++)
        high = !hdart_list_draws_over(l, at[j] + 1, l->n, at, k, piece[j], a, &budget);

    if (!low && !high)
        return FALSE;

    POQHD_ART_REC* into = low ? &l->r[at[0]] : n;

    into->x0 = (short)b.left;
    into->y0 = (short)b.top;
    into->x1 = (short)b.right;
    into->y1 = (short)b.bottom;

    /* the other pieces go (the oldest stays when n went into it) */
    int w = at[0];

    for (int i = at[0], s = 0; i < l->n; i++)
    {
        if (s < k && at[s] == i)
        {
            BOOL keep = low && s == 0;

            s++;

            if (!keep)
                continue;
        }

        l->r[w++] = l->r[i];
    }

    l->n = w;
    return low;
}

/*
 * The oldest k records of a full list made one of a kind the GPU does not
 * draw, where they were: the game's pixels are shown there (as much as later
 * records do not cover), never a hole.
 */
static void hdart_list_lose(POQHD_ART_LIST* l, int k)
{
    POQHD_ART_REC o = { -1, POQHD_REC_OTHER, 0, 0, 0, l->r[0].x0, l->r[0].y0, l->r[0].x1, l->r[0].y1, 0 };

    for (int i = 1; i < k; i++)
    {
        o.x0 = min(o.x0, l->r[i].x0);
        o.y0 = min(o.y0, l->r[i].y0);
        o.x1 = max(o.x1, l->r[i].x1);
        o.y1 = max(o.y1, l->r[i].y1);
    }

    l->r[0] = o;
    memmove(&l->r[1], &l->r[k], (l->n - k) * sizeof(l->r[0]));
    l->n -= k - 1;
}

static BOOL g_carrying;      /* records being carried from another list (hdart_list_carry): not joined */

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

    /* the world's buffer: its records are its twin's next stroke */
    BOOL twin = g_twin.s && lp == &g_twin.s->hd;

    if (twin && !hdart_twin_record(art, r, mode))
        return;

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

    if ((mode & ~POQHD_REC_LIT) == POQHD_REC_TWIN)
    {
#ifdef POQHD_DEV
        /* the list shows one state of the twin: a record of an earlier one still there would be drawn as the later */
        static int told;

        for (int i = 0; i < l->n && l->twin != g_rec_twin && told < 8; i++)
        {
            if ((l->r[i].mode & ~POQHD_REC_LIT) == POQHD_REC_TWIN)
            {
                poqhd_log("hdart: twin records of strokes %ld and %ld in one %dx%d list\n", (long)l->twin, (long)g_rec_twin, w, h);
                told++;
                break;
            }
        }
#endif
        l->twin = g_rec_twin;
    }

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
            base == POQHD_REC_FILL || base == POQHD_REC_TWIN || (base == POQHD_REC_OPAQUE && art >= 0) ||
            (base == POQHD_REC_KEYED && hdart_art_opaque(art, r, dx, dy, n.flip));

        if (cover)
            hdart_list_cover(l, r.left, r.top, r.right, r.bottom, NULL);
        else if (base == POQHD_REC_KEYED && art >= 0)
            hdart_list_cover(l, r.left, r.top, r.right, r.bottom, &n);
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

        /* a piece of a picture painted at the same place before: one record with it */
        if (!g_carrying && hdart_list_join(l, &n))
            return;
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
     * Half full, and a quarter as many added since it was last done (a sixteenth,
     * full): the records no longer seen go. A prune goes over every pixel they
     * draw, so not at every record; a cell the game redraws where something
     * moved paints over what is under it again (its blended parts too), and
     * that goes so. Still full: the oldest go, their place shown as the game
     * drew it. The twin's strokes are handed over before.
     */
    l->added++;

    if (g_gpu && !twin && l->n >= POQHD_MAX_ART_REC / 2 && l->added >= POQHD_MAX_ART_REC / (l->n == POQHD_MAX_ART_REC ? 16 : 4))
    {
        hdart_list_prune(l, w, h);
        l->added = 0;
    }

    if (l->n == POQHD_MAX_ART_REC)
    {
#ifdef POQHD_DEV
        static int told;

        if (told++ < 8)
            poqhd_log("hdart: a %dx%d buffer's list is full: its oldest records are shown as the game drew them\n", w, h);
#endif
        hdart_list_lose(l, POQHD_MAX_ART_REC / 16);
    }

    l->r[l->n++] = n;
}

/* a part of a list's picture drawn some other way: there the picture shows through (ddraw_obj.c, the frames of the primary) */
void poqhd_hdart_list_other(POQHD_ART_LIST* l, int w, int h, RECT r)
{
    hdart_list_add(&l, w, h, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);
}

/*
 * ---- the world's twin: its strokes (game thread) ----
 *
 * The twin is made at the scene's paint, before anything is painted into its
 * buffer (hdart_scene_paint): a START, then the game paints the whole world
 * into it again, as it does itself when its world changed as a whole. So it
 * is made anew when the renderer asks for it (it has none, another scale is
 * wanted) and when strokes were lost (too many waiting: the renderer stopped;
 * out of memory): those waiting go too then, and those made until the next
 * paint. The records made meanwhile name a twin never drawn: the buffer's
 * pixels are shown there.
 */
#define TWIN_MAX_WAITING 4096
#define TWIN_MAX_BYTES ((size_t)256 << 20)

static size_t hdart_stroke_bytes(const POQHD_TWIN_STROKE* k)
{
    return sizeof(*k) + (k->recs ? sizeof(POQHD_ART_LIST) : 0) +
        (k->px ? (size_t)(k->r.right - k->r.left) * (k->r.bottom - k->r.top) * 2 : 0);
}

void poqhd_twin_free(POQHD_TWIN_STROKE* k)
{
    if (!k)
        return;

    free(k->recs);
    free(k->px);
    free(k);
}

POQHD_TWIN_STROKE* poqhd_twin_take(LONG seq)
{
    POQHD_TWIN_STROKE *first, *last = NULL;

    EnterCriticalSection(&g_twin.cs);
    first = g_twin.head;

    for (POQHD_TWIN_STROKE* k = first; k && k->seq <= seq; k = k->next)
    {
        last = k;
        g_twin.waiting--;
        g_twin.bytes -= hdart_stroke_bytes(k);
    }

    if (last)
    {
        g_twin.head = last->next;
        last->next = NULL;

        if (!g_twin.head)
            g_twin.tail = &g_twin.head;
    }

    LeaveCriticalSection(&g_twin.cs);
    return last ? first : NULL;
}

void poqhd_twin_anew()
{
    InterlockedExchange(&g_twin.anew, TRUE);
}

/* a stroke lost: those waiting go too, and those made until the twin is made anew */
static void hdart_twin_fail()
{
    POQHD_TWIN_STROKE* k;

    EnterCriticalSection(&g_twin.cs);
    k = g_twin.head;
    g_twin.head = NULL;
    g_twin.tail = &g_twin.head;
    g_twin.waiting = 0;
    g_twin.bytes = 0;
    LeaveCriticalSection(&g_twin.cs);

    while (k)
    {
        POQHD_TWIN_STROKE* next = k->next;

        poqhd_twin_free(k);
        k = next;
    }

    g_twin.seq++;               /* what the records name from now on: never drawn */
    g_twin.dropped = TRUE;
}

/* a stroke to make (hdart_twin_put); NULL: none */
static POQHD_TWIN_STROKE* hdart_twin_stroke(int kind, RECT r, int dx, int dy)
{
    if (g_twin.dropped)
        return NULL;

    POQHD_TWIN_STROKE* k = calloc(1, sizeof(*k));

    if (!k)
    {
        hdart_twin_fail();
        return NULL;
    }

    k->kind = kind;
    k->r = r;
    k->dx = dx;
    k->dy = dy;
    return k;
}

/* a stroke made (it is taken over) */
static void hdart_twin_put(POQHD_TWIN_STROKE* k)
{
    size_t bytes = hdart_stroke_bytes(k);
    BOOL over;

    k->w = g_twin.s->width;
    k->h = g_twin.s->height;
    EnterCriticalSection(&g_twin.cs);
    over = g_twin.waiting >= TWIN_MAX_WAITING || g_twin.bytes + bytes > TWIN_MAX_BYTES;

    if (!over)
    {
        k->seq = ++g_twin.seq;
        *g_twin.tail = k;
        g_twin.tail = &k->next;
        g_twin.waiting++;
        g_twin.bytes += bytes;
    }

    LeaveCriticalSection(&g_twin.cs);

    if (over)
    {
        poqhd_twin_free(k);
        hdart_twin_fail();
    }
}

/* the buffer's pixels in r (a stroke of its own: kind) */
static void hdart_twin_pixels_put(RECT r, int kind)
{
    SURFACE* s = g_twin.s;
    int w = r.right - r.left, h = r.bottom - r.top;
    POQHD_TWIN_STROKE* k = hdart_twin_stroke(kind, r, 0, 0);

    if (!k)
        return;

    if (!(k->px = malloc((size_t)w * h * 2)))
    {
        free(k);
        hdart_twin_fail();
        return;
    }

    for (int y = 0; y < h; y++)
        memcpy(k->px + (size_t)y * w, s->surface + (size_t)(r.top + y) * s->pitch + r.left * 2, (size_t)w * 2);

    hdart_twin_put(k);
}

/* what was drawn since the last stroke: a stroke */
static void hdart_twin_hand()
{
    POQHD_ART_LIST* l = g_twin.s->hd;

    if (!l || !l->n)
        return;

    POQHD_TWIN_STROKE* k = hdart_twin_stroke(POQHD_STROKE_RECORDS, (RECT){ 0 }, 0, 0);

    g_twin.s->hd = NULL;

    if (!k)
    {
        free(l);
        return;
    }

    k->recs = l;
    hdart_twin_put(k);
}

/* drawn in a way the twin does not follow: the buffer's pixels there, after what was drawn before */
static void hdart_twin_pixels(RECT r)
{
    hdart_twin_hand();
    hdart_twin_pixels_put(r, POQHD_STROKE_PIXELS);
}

/*
 * A record into the twin's buffer: FALSE drawn in a way the twin does not
 * follow (its pixels taken instead). Its stroke is handed over first when it
 * has no room for it (a new one has room for any line of text); its redrawn
 * picture is read from now on (a stroke is drawn once, when its pictures are
 * there).
 */
static BOOL hdart_twin_record(int art, RECT r, int mode)
{
    const POQHD_ART_LIST* l = g_twin.s->hd;
    int base = mode & ~POQHD_REC_LIT;
    BOOL text = base == POQHD_REC_TEXT;

    if (base == POQHD_REC_OTHER || base == POQHD_REC_TWIN || (mode & POQHD_REC_LIT) || (text && !g_rec_text))
    {
        hdart_twin_pixels(r);
        return FALSE;
    }

    if (l && (l->n == POQHD_MAX_ART_REC || (text && l->text_n + 1 + g_rec_text->h.n > POQHD_TEXT_POOL)))
        hdart_twin_hand();

    if (!text && art >= 0 && art < g_art_n && g_art[art].state == POQHD_ART_STREAM)
        poqhd_art_hd_want(art);

    return TRUE;
}

#ifdef POQHD_DEV
/* the buffer as the twin's strokes so far make it, to compare with (at most ten times a second, when it changed) */
static void hdart_twin_check()
{
    if (g_twin.seq == g_twin.check_seq || GetTickCount() - g_twin.checked < 100)
        return;

    hdart_twin_pixels_put((RECT){ 0, 0, g_twin.s->width, g_twin.s->height }, POQHD_STROKE_CHECK);
    g_twin.checked = GetTickCount();
    g_twin.check_seq = g_twin.seq;
}
#endif

/*
 * The twin's buffer copied (part, in the destination: from ox, oy less):
 * onto itself (the map scrolled), the twin's part moved; elsewhere, one
 * record of the twin as the strokes so far make it, lit (the scene) or as
 * it is. A keyed copy (its key colour is not known in the twin) and a copy
 * onto itself in another way are the buffer's pixels.
 */
static void hdart_twin_copy(POQHD_ART_LIST** to, int w, int h, int ox, int oy, RECT part, int mode)
{
    hdart_rect_and(&part, 0, 0, w, h);

    if (part.right <= part.left || part.bottom <= part.top)
        return;

    if (to == &g_twin.s->hd)
    {
        if (mode != POQHD_REC_OPAQUE)
        {
            hdart_twin_pixels(part);
            return;
        }

        hdart_twin_hand();

        POQHD_TWIN_STROKE* k = hdart_twin_stroke(POQHD_STROKE_COPY, part, ox, oy);

        if (k)
            hdart_twin_put(k);

        return;
    }

    if (mode == POQHD_REC_KEYED)
    {
#ifdef POQHD_DEV
        static int told;

        if (told++ < 8)
            poqhd_log("hdart: the world's buffer copied keyed into a %dx%d buffer: its pixels shown there\n", w, h);
#endif
        hdart_list_add(to, w, h, -1, 0, 0, part, POQHD_REC_OTHER, 0, 0);
        return;
    }

    hdart_twin_hand();
#ifdef POQHD_DEV
    hdart_twin_check();
#endif
    g_rec_twin = g_twin.seq;
    hdart_list_add(to, w, h, -1, ox, oy, part, POQHD_REC_TWIN | (mode == POQHD_REC_LIT ? POQHD_REC_LIT : 0), 0, 0);
    g_rec_twin = 0;
}

/* a ddraw surface let go */
void poqhd_hdart_surface_gone(SURFACE* s)
{
    if (g_twin.s == s)
        g_twin.s = NULL;
}

/*
 * The world's scene (a class of the executable's): Paint(dst), thiscall,
 * ret 4, through its vtable, paints into its buffer (+0C8h, a CDD) the parts
 * of its world changed since, then lights that into dst (poqhd_light.c).
 * Invalidate(part), thiscall, ret 4, with no part: its whole world is painted
 * at the next Paint.
 */
#define RVA_SCENE_PAINT_SLOT    0x1ED560    /* the scene's vtable + 8 */
#define RVA_SCENE_PAINT         0x5F200
#define RVA_SCENE_INVALIDATE    0x5AE10
#define SCENE_BUFFER            0xC8

typedef void (__attribute__((thiscall)) *SCENEPAINTPROC)(BYTE* scene, BYTE* dst);
typedef void (__attribute__((thiscall)) *SCENEINVALIDATEPROC)(BYTE* scene, const RECT* part);
static SCENEPAINTPROC g_scene_paint;
static SCENEINVALIDATEPROC g_scene_invalidate;

/*
 * The scene about to be painted, s its buffer: the twin made anew when s is
 * not its buffer (the first, another), the renderer asked for it or strokes
 * were lost. The strokes waiting are drawn before (the frames shown till then
 * name them); what was drawn into s so far is painted again.
 */
static void hdart_twin_begin(BYTE* scene, SURFACE* s)
{
    BOOL asked = InterlockedExchange(&g_twin.anew, FALSE);

    if (g_twin.s == s && !g_twin.dropped && !asked)
        return;

    /* the buffer it was of before: its pixels from now on */
    if (g_twin.s)
    {
        free(g_twin.s->hd);
        g_twin.s->hd = NULL;
    }

    free(s->hd);
    s->hd = NULL;
    g_twin.s = s;
    g_twin.dropped = FALSE;

    POQHD_TWIN_STROKE* start = hdart_twin_stroke(POQHD_STROKE_START, (RECT){ 0 }, 0, 0);

    if (!start)
        return;

    hdart_twin_put(start);
    g_scene_invalidate(scene, NULL);
    poqhd_log("hdart: the world's twin made, its %dx%d buffer painted again\n", (int)s->width, (int)s->height);
}

static void __attribute__((thiscall)) hdart_scene_paint(BYTE* scene, BYTE* dst)
{
    SURFACE* s = g_gpu ? hdart_dst_surface(*(BYTE**)(scene + SCENE_BUFFER)) : NULL;

    if (s && s->bpp == 16)
        hdart_twin_begin(scene, s);

    g_scene_paint(scene, dst);
}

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
 * A buffer's patch slot, one of 8 from its address on; make: one that is
 * free, else the first taken over (its patch entry is reused). A buffer let
 * go frees its slot (its entry stays, for the next one there).
 */
static BUFPATCH* hdart_patch_slot(BYTE* self, BOOL make)
{
    DWORD k = hdart_slot(self) % PATCH_SLOTS;
    BUFPATCH* free_slot = NULL;

    for (int i = 0; i < 8; i++)
    {
        BUFPATCH* c = &g_patch[(k + i) % PATCH_SLOTS];

        if (c->paper == self)
            return c;

        if (!c->paper && !free_slot)
            free_slot = c;
    }

    return !make ? NULL : free_slot ? free_slot : &g_patch[k];
}

static int hdart_buffer_patch(BYTE* self, const POQHD_ART_LIST* l, BOOL* whole)
{
    int w = *(int*)(self + DBUF_W), h = *(int*)(self + DBUF_H);

    *whole = FALSE;

    if (*(void**)self != g_sbmp_vtbl || self[DBUF_BPP] != 16 || w <= 0 || h <= 0 || w * h > PATCH_MAX_PIXELS)
        return -1;

    BUFPATCH* s = hdart_patch_slot(self, TRUE);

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

    WORD* px = poqhd_hdart_pixels(self, w, h);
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

    /*
     * The records redone (blended ones not: those pixels are taken as they are);
     * a line of text by the bitmaps it was painted with. Under g_cs: the renderer
     * lets go of pictures (poqhd_art_release).
     */
    EnterCriticalSection(&g_cs);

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

    LeaveCriticalSection(&g_cs);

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
        px = poqhd_hdart_pixels(self, w, h);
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

/*
 * Records of src (a list) copied into dst, moved by ox, oy, only within the
 * part (dst coordinates). mode: how src is drawn there: keyed (what was drawn
 * in the key colour, the copy's colour key, the source's own, stays out) or
 * opaque; any other way is one record of a kind the GPU does not draw.
 */
static void hdart_list_carry(POQHD_ART_LIST** dst, int w, int h, const POQHD_ART_LIST* src, int ox, int oy, RECT part, int mode, WORD key)
{
    if (mode != POQHD_REC_KEYED && mode != POQHD_REC_OPAQUE)
    {
        hdart_list_add(dst, w, h, -1, 0, 0, part, POQHD_REC_OTHER, 0, 0);
        return;
    }

    POQHD_ART_LIST* copy = malloc(sizeof(POQHD_ART_LIST));
    int light = g_rec_light, lv = g_rec_lv, flip = g_rec_flip;

    if (!copy)
        return;

    poqhd_art_list_copy(copy, src);
    g_rec_twin = copy->twin;

    /* copied opaquely: what was in the part is gone (dst may be src: copied first) */
    if (g_gpu && *dst && mode == POQHD_REC_OPAQUE)
        hdart_list_cover(*dst, part.left, part.top, part.right, part.bottom, NULL);

    /*
     * copied keyed: a fill in the key colour is a hole through everything
     * drawn before it (the last of them: what is cut out of those before)
     */
    int last_hole = -1;

    if (mode == POQHD_REC_KEYED)
        for (int i = 0; i < copy->n; i++)
            if ((copy->r[i].mode & ~POQHD_REC_LIT) == POQHD_REC_FILL && copy->r[i].color == key)
                last_hole = i;

    g_carrying = TRUE;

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
                RECT in = { r.left - ox, r.top - oy, r.right - ox, r.bottom - oy };

                if (o->art >= 0 && !hdart_art_opaque(o->art, in, o->dx, o->dy, o->flip))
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

#ifdef POQHD_DEV
        if ((m & ~POQHD_REC_LIT) == POQHD_REC_OTHER)
        {
            static DWORD seen[32];
            static int seen_n;
            DWORD seen_key = (o->mode << 24) | (mode << 16) | ((w << 4) ^ h);
            int k = 0;

            while (k < seen_n && seen[k] != seen_key)
                k++;

            if (k == seen_n && seen_n < 32)
            {
                seen[seen_n++] = seen_key;
                poqhd_log("hdart: carried as OTHER: record mode %02X art %d light %d (%d,%d-%d,%d, record %d of %d), copied in mode %d "
                    "by %d,%d into %dx%d at %d,%d-%d,%d\n",
                    o->mode, o->art, o->light, o->x0, o->y0, o->x1, o->y1, i, copy->n, mode,
                    ox, oy, w, h, (int)r.left, (int)r.top, (int)r.right, (int)r.bottom);
            }
        }
#endif

        /* lit: its own light */
        g_rec_light = o->light;
        g_rec_lv = o->lv;
        g_rec_flip = o->flip;
        g_rec_text = m == POQHD_REC_TEXT ? &copy->text[o->art] : NULL;

        if (i < last_hole)
            hdart_carry_holed(dst, w, h, copy, i, last_hole, key, ox, oy, r, m);
        else
            hdart_list_add(dst, w, h, o->art, o->dx + ox, o->dy + oy, r, m, o->param, o->color);
    }

    g_carrying = FALSE;
    g_rec_text = NULL;
    g_rec_twin = 0;
    g_rec_light = light;
    g_rec_lv = lv;
    g_rec_flip = flip;

    /* its light grid, if the destination has none */
    if (*dst && !(*dst)->grid)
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

    if (s ? s->bpp != 16 : IsBadReadPtr(dst, 0x14) || (*(void**)dst != g_sbmp_vtbl && *(void**)dst != g_rtbmp_vtbl))
        return NULL;

    const int* area = (const int*)(dst + DBUF_X);

    *w = s ? (int)s->width : area[2];
    *h = s ? (int)s->height : area[3];
    SetRect(clip, area[0], area[1], area[0] + area[2], area[1] + area[3]);
    return s ? &s->hd : hdart_buffer_list(dst, TRUE);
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
            g->serial = p[i].art >= 0 ? g_art[p[i].art].serial : 0;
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
                    g->shadow_serial = p[k].art >= 0 ? g_art[p[k].art].serial : 0;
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
                *(int*)(self + DBUF_W), *(int*)(self + DBUF_H));
        }
    }
#endif

    /* a picture of the game's resources (made into one now when it is not a buffer) */
    if (art < 0 && !listed && *(void**)self == g_rtbmp_vtbl)
        art = hdart_paper_art_make(self);

    /* a picture the game may have written into since (not those with a redrawn version: those it does not) */
    if (art >= 0 && all && *(void**)self == g_sbmp_vtbl && self[DBUF_BPP] == 16 && mode != POQHD_REC_ALPHA &&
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

        art = all ? hdart_alpha_art(art, self, r.left - ox, r.top - oy, r.right - r.left, r.bottom - r.top) : -1;

        if (art < 0)
            mode = POQHD_REC_OTHER;
    }

    /* a small buffer the game writes into directly: its pixels as they are now */
    if (art < 0 && !listed && all && *(void**)self == g_sbmp_vtbl && self[DBUF_BPP] == 16 &&
        *(int*)(self + DBUF_W) > 0 && *(int*)(self + DBUF_H) > 0 && *(int*)(self + DBUF_W) * *(int*)(self + DBUF_H) <= 65536)
    {
        WORD* px = poqhd_hdart_pixels(self, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H));

        if (px)
        {
            EnterCriticalSection(&g_cs);
            art = hdart_art_for(px, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), TRUE);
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
        g_line.char_painted = TRUE;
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
                *(void**)self == g_sbmp_vtbl ? "SBMP" : "other", *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), self[DBUF_BPP], (unsigned)flags);
        }
#endif

        hdart_list_add(to, dw, dh, -1, 0, 0, r, POQHD_REC_OTHER, 0, 0);    /* a buffer of unknown content, a glyph */
    }
}

static int __attribute__((thiscall)) hdart_sbmp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip)
{
    int r = g_sbmp_paint(self, dst, x, y, flags, clip);
    hdart_painted(self, dst, x, y, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), 0, 0, clip, flags, "SBMP.Paint");
    return r;
}

static int __attribute__((thiscall)) hdart_rtbmp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip)
{
    int r = g_rtbmp_paint(self, dst, x, y, flags, clip);
    hdart_painted(self, dst, x, y, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), 0, 0, clip, flags, "RTBMP.Paint");
    return r;
}

static int __attribute__((thiscall)) hdart_imp_paint(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip)
{
    int r = g_imp_paint(self, dst, x, y, flags, clip);
    hdart_painted(self, dst, x, y, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), 0, 0, clip, flags, "imp.Paint");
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
    hdart_painted(self, dst, x, y, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), 0, 0, NULL, flags, "RTBMP.NoClip");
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
    hdart_painted(self, dst, x, y, *(int*)(self + DBUF_W), *(int*)(self + DBUF_H), 0, 0, NULL, flags, "imp.NoClip");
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

    /* the scene, pixel to pixel: the world's buffer, which has the twin */
    SURFACE* s = hdart_dst_surface(src);

    if (s && s == g_twin.s)
        hdart_twin_copy(to, dw, dh, 0, 0, r, POQHD_REC_LIT);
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

/* a picture or buffer let go: what is kept of it */
static void hdart_forget(BYTE* self)
{
    BUFPATCH* s = hdart_patch_slot(self, FALSE);

    EnterCriticalSection(&g_cs);
    hdart_paper_remove(self);
    hdart_buffer_remove(self);

    if (s)
        s->paper = NULL;

    LeaveCriticalSection(&g_cs);
}

static void* __attribute__((thiscall)) hdart_sbmp_dtor(BYTE* self, int flags)
{
    hdart_forget(self);
    return g_sbmp_dtor(self, flags);
}

static void* __attribute__((thiscall)) hdart_rtbmp_dtor(BYTE* self, int flags)
{
    hdart_forget(self);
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
static int hdart_stretch_paint(void* fn, BYTE* self P11)
{
    LONG before = g_rec_added;
    int r = ((int (TC*)(BYTE* P11))fn)(self A11);

    if (g_rec_added == before)
    {
        if (a4 == a9 && a5 == a10 && (*(void**)self == g_rtbmp_vtbl || *(void**)self == g_sbmp_vtbl))
            hdart_painted(self, (BYTE*)a1, a2, a3, a4, a5, a6, a7, (const int*)a11, (DWORD)a8, "StretchPaint 1:1");
        else
        {
            RECT area = { a2, a3, a2 + a4, a3 + a5 };
            hdart_unknown((BYTE*)a1, before, "StretchPaint", &area);
        }
    }

    return r;
}

static int TC hdart_v1C(BYTE* self P11)
{
    return hdart_stretch_paint(hdart_vorig(self, 0x1C / 4), self A11);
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

    return hdart_alpha_entry(hash, w, h, NULL, alpha);    /* black */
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

static int hdart_flat_call(void* fn, BYTE* self, int x, int y, int sx, int sy, int mw, int mh, BYTE* map, int* clip, BOOL m3232)
{
    if (!g_flat_depth)
        hdart_flat(self, x, y, sx, sy, mw, mh, map, clip);

    g_flat_depth++;
    int r = m3232 ? ((int (TC*)(BYTE*, int, int, BYTE*))fn)(self, x, y, map) :
        ((int (TC*)(BYTE*, int, int, int, int, int, int, BYTE*, int*))fn)(self, x, y, sx, sy, mw, mh, map, clip);
    g_flat_depth--;
    return r;
}

static int TC hdart_v7C(BYTE* self, int x, int y, BYTE* map)
{
    return hdart_flat_call(hdart_vorig(self, 0x7C / 4), self, x, y, 0, 0, 32, 32, map, NULL, TRUE);
}

static int TC hdart_v80(BYTE* self, int x, int y, int sx, int sy, int mw, int mh, BYTE* map, int* clip)
{
    return hdart_flat_call(hdart_vorig(self, 0x80 / 4), self, x, y, sx, sy, mw, mh, map, clip, FALSE);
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

/* StretchPaint and Flat as their virtual calls */
static int TC hdart_i0(BYTE* self P11)
{
    return hdart_stretch_paint(g_iorig[0], self A11);
}

static int TC hdart_i7(BYTE* self, int x, int y, int sx, int sy, int mw, int mh, BYTE* map, int* clip)
{
    return hdart_flat_call(g_iorig[7], self, x, y, sx, sy, mw, mh, map, clip, FALSE);
}

static int TC hdart_i8(BYTE* self, int x, int y, BYTE* map)
{
    return hdart_flat_call(g_iorig[8], self, x, y, 0, 0, 32, 32, map, NULL, TRUE);
}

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

TSLOT(1)
TSLOT(2)
ISLOT(3, 3, self)
ISLOT(4, 2, self)
ISLOT(5, 7, self)
ISLOT(6, 6, self)
ISLOT(9, 4, self)
ISLOT(10, 4, self)
ISLOT(11, 5, self)
ISLOT(12, 0, self)
ISLOT(13, 0, self)
ISLOT(14, 1, self)
ISLOT(15, 6, self)
ISLOT(16, 6, self)
ISLOT(17, 1, self)

static void* const g_iwrap[] =
{
    hdart_i0, hdart_i1, hdart_i2, hdart_i3, hdart_i4, hdart_i5, hdart_i6, hdart_i7, hdart_i8, hdart_i9, hdart_i10, hdart_i11,
    hdart_i12, hdart_i13, hdart_i14, hdart_i15, hdart_i16, hdart_i17,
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

    int art = -1, mode = flags == 1 ? POQHD_REC_OPAQUE : POQHD_REC_KEYED;

    if (s && s == g_twin.s && flags <= 1)
    {
        hdart_twin_copy(to, dw, dh, x - sx, y - sy, r, mode);
        return;
    }

    BOOL carried = s && flags <= 1 && s->hd && s->hd->n;

    if (carried)
        hdart_list_carry(to, dw, dh, s->hd, x - sx, y - sy, r, mode, s->has_colorkey ? (WORD)s->colorkey : KEY565);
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
            hdart_list_add(to, dw, dh, art, x, y, r, mode, 0, 0);
    }

    if (art < 0 && !carried)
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
            s ? s->width : 0, s ? s->height : 0, s && s->hd ? s->hd->n : 0, sx, sy, w, h, (unsigned)flags, dw, dh, x, y,
            carried ? "its records" : art >= 0 ? "its pixels now" : "not known");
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
        poqhd_patch_ptr(&v[slot / 4], last ? extra_wrap : g_vwrap[i].wrap);
    }
}

void poqhd_art_list_copy(POQHD_ART_LIST* to, const POQHD_ART_LIST* from)
{
    memcpy(to, from, offsetof(POQHD_ART_LIST, text) + (size_t)from->text_n * sizeof(POQHD_TEXT_CELL));
    memcpy(to->r, from->r, (size_t)from->n * sizeof(POQHD_ART_REC));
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

/* a DirectDraw copy (dst may be src: the records are copied first); the world's buffer's is its twin's */
void poqhd_hdart_blt(SURFACE* dst, const RECT* d, SURFACE* src, const RECT* s, BOOL keyed)
{
    if (!g_on || !src)
        return;

    BOOL all = poqhd_gpu_draw() && dst->bpp == 16;
    BOOL twin = g_twin.s && src == g_twin.s;
    BOOL listed = twin || (src->hd && src->hd->n);
    if (!listed && !all)
        return;

    /* stretched copies are not followed */
    if (d->right - d->left != s->right - s->left || d->bottom - d->top != s->bottom - s->top || !listed)
    {
        if (all)
            hdart_list_add(&dst->hd, dst->width, dst->height, -1, 0, 0, *d, POQHD_REC_OTHER, 0, 0);

        return;
    }

    if (twin)
    {
        hdart_twin_copy(&dst->hd, dst->width, dst->height, d->left - s->left, d->top - s->top, *d,
            keyed ? POQHD_REC_KEYED : POQHD_REC_OPAQUE);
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

    /* the table's lock: the renderer takes it every frame (poqhd_art_dying), whether or not this goes on; the twin's strokes: too */
    InitializeCriticalSection(&g_cs);
    InitializeCriticalSection(&g_twin.cs);
    g_twin.tail = &g_twin.head;
    _snprintf(g_dir, sizeof(g_dir), "%sPoqHD\\hdart", g_config.game_path);

    if (g_poqhd.hdart)
    {
        hdart_scan();

        if (g_poqhd.gpu_draw)
            hdart_pak_open();
    }

    /* a picture's pixels (poqhd_hdart_pixels), also for the development build's dump when this is off */
    g_create_sbmp = gfx ? (CREATESBMPPROC)GetProcAddress(gfx, "?CreateSbmp@@YAPAVSBMP@@HH@Z") : NULL;
    g_tls = TlsAlloc();

    if ((!g_avail_n && !g_poqhd.gpu_draw) || !gfx)
    {
        poqhd_log("hdart: %s (%d redrawn pictures)\n", !g_poqhd.hdart ? "off" : "nothing to do", g_avail_n);
        return;
    }

    void** sbmp = (void**)GetProcAddress(gfx, "??_7SBMP@@6B@");
    void** rtbmp = (void**)GetProcAddress(gfx, "??_7RTBMP@@6B@");
    void** cdd = (void**)GetProcAddress(gfx, "??_7CDD@@6B@");
    void* create = (void*)GetProcAddress(gfx, "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z");

    if (!sbmp || !rtbmp || !create || !g_create_sbmp || g_tls == TLS_OUT_OF_INDEXES)
    {
        poqhd_log("hdart: Gfx3D.dll exports not found, off\n");
        return;
    }

    g_sbmp_vtbl = sbmp;
    g_rtbmp_vtbl = rtbmp;

    /* direct calls from the executable (each import after any other hook of it) */
    g_imp_paint = (PAINTSHORTPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll",
        "?Paint@SBMP@@UAEHPAVDBUF@@HHKPBVGRECT@@@Z", (void*)hdart_imp_paint);
    g_imp_paint_long = (PAINTLONGPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll",
        "?Paint@SBMP@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", (void*)hdart_imp_paint_long);
    g_imp_noclip = (PAINTNOCLIPPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll",
        "?PaintNoClip@SBMP@@UAEHPAVDBUF@@HHK@Z", (void*)hdart_imp_noclip);

    /* virtual calls */
    g_sbmp_dtor = poqhd_patch_ptr(&sbmp[0], (void*)hdart_sbmp_dtor);
    g_sbmp_paint_long = poqhd_patch_ptr(&sbmp[0x0C / 4], (void*)hdart_sbmp_paint_long);
    g_sbmp_paint = poqhd_patch_ptr(&sbmp[0x10 / 4], (void*)hdart_sbmp_paint);
    /* (SBMP's 0x14 is VPaper's PaintNoClip, which draws nothing; its own is 0x88) */
    g_rtbmp_dtor = poqhd_patch_ptr(&rtbmp[0], (void*)hdart_rtbmp_dtor);
    g_rtbmp_paint_long = poqhd_patch_ptr(&rtbmp[0x0C / 4], (void*)hdart_rtbmp_paint_long);
    g_rtbmp_paint = poqhd_patch_ptr(&rtbmp[0x10 / 4], (void*)hdart_rtbmp_paint);
    g_rtbmp_noclip = poqhd_patch_ptr(&rtbmp[0x14 / 4], (void*)hdart_rtbmp_noclip);

    /* solid fills: Clear(c, x, y, w, h) and FastClear16(c, x, y, w, h), the other forms call these */
    if (g_poqhd.gpu_draw)
    {
        g_sbmp_clear = poqhd_patch_ptr(&sbmp[0x58 / 4], (void*)hdart_sbmp_clear);
        g_sbmp_fclear = poqhd_patch_ptr(&sbmp[0x64 / 4], (void*)hdart_sbmp_fclear);

        if (cdd)
        {
            g_cdd_clear = poqhd_patch_ptr(&cdd[0x58 / 4], (void*)hdart_cdd_clear);
            g_cdd_fclear = poqhd_patch_ptr(&cdd[0x64 / 4], (void*)hdart_cdd_fclear);
            g_cdd_paint_long = poqhd_patch_ptr(&cdd[0x0C / 4], (void*)hdart_cdd_paint_long);
        }

        g_imp_cdd_paint_long = (PAINTLONGPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll",
            "?Paint@CDD@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", (void*)hdart_imp_cdd_paint_long);
        g_imp_clear = (CLEARPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll", "?Clear@DBUF@@UAEXHHHHH@Z", (void*)hdart_imp_clear);
        g_imp_fclear = (CLEARPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll", "?FastClear16@DBUF@@UAEXHHHHH@Z", (void*)hdart_imp_fclear);

        g_rtbmp_inverse = poqhd_patch_ptr(&rtbmp[0x20 / 4], (void*)hdart_rtbmp_inverse);

        /* the other drawing: what it drew is the game's */
        hdart_vtbl_wrap(gfx, "??_7DBUF@@6B@", TRUE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7CDD@@6B@", TRUE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7SBMP@@6B@", TRUE, g_imp_noclip ? 0x88 : 0, (void*)hdart_imp_noclip);    /* its own PaintNoClip: a picture */
        hdart_vtbl_wrap(gfx, "??_7WINDBUF@@6B@", TRUE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7RTBMP@@6B@", FALSE, 0, NULL);
        hdart_vtbl_wrap(gfx, "??_7VPaper@@6B@", FALSE, 0, NULL);

        int imports = 0;

        /* after poqhd_ui.c's hook of DeclineByPixelShade */
        for (int i = 0; i < (int)(sizeof(g_inames) / sizeof(g_inames[0])); i++)
            imports += (g_iorig[i] = poqhd_patch_import((HMODULE)exe, "Gfx3D.dll", g_inames[i], g_iwrap[i])) != NULL;

        /* DrawLine, where it is (its slot holds it or an incremental link thunk to it) */
        void** dev = (void**)(exe + RVA_GFXDEV_VTBL);
        BYTE* at = !IsBadReadPtr(dev, 0x68) ? (BYTE*)dev[0x64 / 4] : NULL;
        BYTE* to = at && !IsBadReadPtr(at, 5) ? poqhd_jump_target(at) : at;

        if (to == exe + RVA_DRAWLINE)
            g_drawline = (DRAWLINEPROC)poqhd_patch_ptr(&dev[0x64 / 4], (void*)hdart_drawline);

        /* the world's scene's Paint (its slot holds a jump to it): the twin made there */
        void** scene = (void**)(exe + RVA_SCENE_PAINT_SLOT);
        BYTE* paint = !IsBadReadPtr(scene, 4) ? (BYTE*)*scene : NULL;

        if (paint && !IsBadReadPtr(paint, 5) && poqhd_jump_target(paint) == exe + RVA_SCENE_PAINT)
        {
            g_scene_invalidate = (SCENEINVALIDATEPROC)(exe + RVA_SCENE_INVALIDATE);
            g_scene_paint = (SCENEPAINTPROC)poqhd_patch_ptr(scene, (void*)hdart_scene_paint);
        }

        poqhd_log("hdart: %d drawing classes, %d drawing imports followed, text lines %s, the world %s\n", g_vorig_n, imports,
            g_drawline ? "by DrawLine" : "by character (DrawLine not where expected)",
            g_scene_paint ? "by its twin" : "as the game drew it (its scene not where expected)");
    }

    g_create_xbmp = (CREATEXBMPPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll", "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z", (void*)hdart_create_xbmp);
    g_on = g_create_xbmp != NULL;
    g_gpu = g_on && g_poqhd.gpu_draw;
    poqhd_log("hdart: %d redrawn pictures, %d in packs (world %d, UI %d, sprites %d), %s%s\n", g_avail_n, g_pak_n, g_paks[0].n, g_paks[1].n,
        g_paks[2].n, g_on ? "on" : "CreateXBmp import not found, off",
        g_gpu ? ", GPU drawing" : "");
}

