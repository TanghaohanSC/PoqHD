/*
 * Development build only (build.ps1 -Dev, POQHD_DEV): tools for making the
 * patch, never part of the released ddraw.dll.
 *
 * Art dump: every picture the game creates from its resources (CreateXBmp,
 * imported by Poq.exe from Gfx3D.dll) while the menus are shown is drawn onto
 * a blank 16-bit canvas (poqhd_hdart_pixels) and saved once as
 * <game>\hdart_dump\<hash>_<w>x<h>.png (colour key = transparent), listed in
 * hdart_dump\list.txt. The hash is of the picture's pixels, the same one the
 * released patch uses to find the redrawn picture.
 */
#ifdef POQHD_DEV

#include <windows.h>
#include <stdio.h>
#include "core.h"
#include "poqhd.h"
#include "lodepng.h"

typedef int(__cdecl* CREATEXBMPPROC)(void* data, BYTE** paper);
typedef void(__attribute__((thiscall))* DTORPROC)(BYTE* self, int flags);

static CREATEXBMPPROC g_create_xbmp;
static char g_dump_dir[MAX_PATH];
static CRITICAL_SECTION g_dump_cs;

#define DUMP_SEEN 2097152    /* the sprite frames: about 420 thousand */
static DWORD g_seen[DUMP_SEEN];
static int g_seen_n;

#define KEY 0xF81F

/* 16-bit pixels saved as an RGBA PNG (the colour key transparent), stored blocks: many pictures, fast; opaque: their count */
static BOOL dev_png(const char* path, const WORD* px, int w, int h, int* opaque)
{
    BYTE* rgba = malloc((size_t)w * h * 4);
    int n = 0;

    if (!rgba)
        return FALSE;

    for (int i = 0; i < w * h; i++)
    {
        WORD c = px[i];
        BYTE* o = rgba + i * 4;

        o[0] = (BYTE)(((c >> 11) & 31) * 255 / 31);
        o[1] = (BYTE)(((c >> 5) & 63) * 255 / 63);
        o[2] = (BYTE)((c & 31) * 255 / 31);
        o[3] = c == KEY ? 0 : 255;
        n += c != KEY;
    }

    LodePNGState st;
    unsigned char* png = NULL;
    size_t size = 0;

    lodepng_state_init(&st);
    st.encoder.zlibsettings.btype = 0;
    st.encoder.filter_strategy = LFS_ZERO;
    st.encoder.auto_convert = 0;

    unsigned error = lodepng_encode(&png, &size, rgba, w, h, &st);

    if (!error)
        error = lodepng_save_file(png, size, path);

    lodepng_state_cleanup(&st);
    free(png);
    free(rgba);

    if (opaque)
        *opaque = n;

    return !error;
}

/* ---- dump ---- */

/*
 * The pictures a game window draws that have no redrawn version and come from
 * no Lib (made at run time: the bottom bar's portrait, ...): saved once as
 * hdart_lib\_seen\<hash>_<w>x<h>.png, the hash the patch uses, for the pack.
 */
void poqhd_dev_save_seen(DWORD hash, const WORD* px, int w, int h)
{
    static DWORD saved[4096];
    static int saved_n;
    char path[MAX_PATH];

    if (!px || w < 8 || h < 8 || w > 2048 || h > 2048 || saved_n >= 4096)
        return;

    for (int i = 0; i < saved_n; i++)
        if (saved[i] == hash)
            return;

    /* tried once, saved or not */
    saved[saved_n++] = hash;
    _snprintf(path, sizeof(path), "%shdart_lib", g_config.game_path);
    CreateDirectoryA(path, NULL);
    _snprintf(path, sizeof(path), "%shdart_lib\\_seen", g_config.game_path);
    CreateDirectoryA(path, NULL);
    _snprintf(path, sizeof(path), "%shdart_lib\\_seen\\%08X_%dx%d.png", g_config.game_path, (unsigned)hash, w, h);

    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        poqhd_log("dev: %s %s\n", dev_png(path, px, w, h, NULL) ? "saved" : "could not save", path);
}

/* saves the picture as dir\<hash>_<w>x<h>.png once; tag goes into dir\list.txt */
static void dev_dump_picture(BYTE* paper, const char* dir, const char* tag)
{
    int w = *(int*)(paper + DBUF_W), h = *(int*)(paper + DBUF_H);
    WORD* px = w > 0 && h > 0 && w <= 4096 && h <= 4096 ? poqhd_hdart_pixels(paper, w, h) : NULL;

    if (!px)
        return;

    DWORD hash = poqhd_art_hash(px, w, h);

    EnterCriticalSection(&g_dump_cs);

    /* open addressing set of the hashes saved (0 stands for itself: never stored) */
    BOOL seen = FALSE;
    DWORD slot = (hash * 2654435761u) >> 11;

    while (g_seen[slot & (DUMP_SEEN - 1)] && !seen)
    {
        seen = g_seen[slot & (DUMP_SEEN - 1)] == hash;
        slot++;
    }

    if (!seen && hash && g_seen_n < DUMP_SEEN / 2)
    {
        char path[MAX_PATH];
        int opaque;

        g_seen[slot & (DUMP_SEEN - 1)] = hash;
        g_seen_n++;
        _snprintf(path, sizeof(path), "%s\\%08X_%dx%d.png", dir, (unsigned)hash, w, h);

        if (dev_png(path, px, w, h, &opaque))
        {
            _snprintf(path, sizeof(path), "%s\\list.txt", dir);
            FILE* f = fopen(path, "a");

            if (f)
            {
                fprintf(f, "%08X %dx%d type %d opaque %d%% %s\n", (unsigned)hash, w, h, (int)paper[DBUF_BPP],
                    opaque * 100 / (w * h), tag);
                fclose(f);
            }
        }
    }

    LeaveCriticalSection(&g_dump_cs);
    free(px);
}

/*
 * Lib export: with <game>\hdart_lib\libs.txt present (one resource file per
 * line, e.g. Res\ResUI.Lib), every picture in those files is saved to
 * hdart_lib\<file name>\ once, at the first picture the menus create.
 *
 * "Lib 1.01" files: +0x10 entry count, +0x100 (offset, size) per entry. A
 * picture entry starts with "xbm\0" (+0x14 width, +0x18 height); the other
 * entries are animation tables that point at picture entries. The pictures are
 * read by the game's own CreateXBmp, so the hashes are the ones the patch uses.
 * An entry may itself be a Lib: its entries are read too. An "xbmgroup" entry
 * (the sprites: people, animals, effects) holds frames, each a picture entry:
 * +0x10 their count, +0x18 their offsets from the entry; they go to <dir>_g.
 */
static void dev_lib_picture(BYTE* xbm, const char* dir, const char* name, DWORD i, int k, DWORD* pictures, DWORD* failed)
{
    BYTE* paper = NULL;
    char tag[48];

    if (!g_create_xbmp(xbm, &paper) || !paper)
    {
        (*failed)++;
        return;
    }

    _snprintf(tag, sizeof(tag), "%s #%u.%d", name, (unsigned)i, k);
    dev_dump_picture(paper, dir, tag);
    (*pictures)++;
    ((DTORPROC)(*(void***)paper)[0])(paper, 1);
}

static void dev_lib_walk(BYTE* d, DWORD size, const char* dir, const char* name, DWORD* pictures, DWORD* failed, int depth)
{
    char gdir[MAX_PATH];

    _snprintf(gdir, sizeof(gdir), "%s_g", dir);

    DWORD n = *(DWORD*)(d + 0x10);

    for (DWORD i = 0; i < n && 0x100 + (i + 1) * 8 <= size; i++)
    {
        DWORD o = *(DWORD*)(d + 0x100 + i * 8), s = *(DWORD*)(d + 0x104 + i * 8);

        if (o > size || s > size - o)
            continue;

        if (s >= 0x100 && !memcmp(d + o, "Lib ", 4) && depth < 4)
        {
            dev_lib_walk(d + o, s, dir, name, pictures, failed, depth + 1);
            continue;
        }

        if (s >= 0x18 && !memcmp(d + o, "xbmgroup", 8))
        {
            DWORD frames = *(DWORD*)(d + o + 0x10);

            CreateDirectoryA(gdir, NULL);

            for (DWORD k = 0; k < frames && 0x18 + (k + 1) * 4 <= s; k++)
            {
                DWORD fo = *(DWORD*)(d + o + 0x18 + k * 4);

                if (fo < s && s - fo >= 0x40 && !memcmp(d + o + fo, "xbm", 4))
                    dev_lib_picture(d + o + fo, gdir, name, i, (int)k, pictures, failed);
            }

            continue;
        }

        if (s >= 0x40 && !memcmp(d + o, "xbm", 4))
            dev_lib_picture(d + o, dir, name, i, -1, pictures, failed);
    }
}

static void dev_lib_dump()
{
    static BOOL done;
    char list[MAX_PATH], line[MAX_PATH];

    if (done)
        return;

    done = TRUE;

    /* every picture of the files, also those the menus have saved already */
    memset(g_seen, 0, sizeof(g_seen));
    g_seen_n = 0;
    _snprintf(list, sizeof(list), "%shdart_lib\\libs.txt", g_config.game_path);

    FILE* lf = fopen(list, "r");

    if (!lf)
        return;

    while (fgets(line, sizeof(line), lf))
    {
        line[strcspn(line, "\r\n")] = 0;

        if (!line[0])
            continue;

        char path[MAX_PATH], dir[MAX_PATH];
        _snprintf(path, sizeof(path), "%s%s", g_config.game_path, line);

        const char* name = strrchr(line, '\\') ? strrchr(line, '\\') + 1 : line;
        _snprintf(dir, sizeof(dir), "%shdart_lib\\%s", g_config.game_path, name);
        CreateDirectoryA(dir, NULL);

        HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        DWORD size = h != INVALID_HANDLE_VALUE ? GetFileSize(h, NULL) : 0, got = 0;
        /* kept: the pictures may keep pointing into it */
        BYTE* d = size ? VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE) : NULL;

        if (d)
            ReadFile(h, d, size, &got, NULL);

        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);

        if (!d || got != size || size < 0x100 || memcmp(d, "Lib ", 4))
        {
            poqhd_log("dev: %s: not a Lib file\n", path);
            continue;
        }

        DWORD n = *(DWORD*)(d + 0x10), pictures = 0, failed = 0;

        dev_lib_walk(d, size, dir, name, &pictures, &failed, 0);

        poqhd_log("dev: %s: %u entries, %u pictures saved to %s (%u failed)\n", line, (unsigned)n, (unsigned)pictures, dir, (unsigned)failed);
    }

    fclose(lf);
}

static CREATEXBMPPROC g_create_xbmp_next;    /* what the import pointed at */

static int __cdecl dev_create_xbmp(void* data, BYTE** paper)
{
    int r = g_create_xbmp_next(data, paper);

    /* the menus only; in a game the world's sprites are not wanted */
    if (r && paper && *paper && g_poqhd.menu)
    {
        char tag[32];
        _snprintf(tag, sizeof(tag), "mode %ux%u", (unsigned)g_ddraw.width, (unsigned)g_ddraw.height);
        dev_dump_picture(*paper, g_dump_dir, tag);
        dev_lib_dump();
    }

    return r;
}

/*
 * Frame trace: with a file named "trace" in the game folder (content:
 * frames [x y [w h]]: the number of frames, default 1; a pixel watched on the
 * light scene's destination, or on the game buffer of w x h), the drawing
 * operations of those frames (between presents) are written to trace.txt in
 * order, with the watched pixel before each, and "trace" is deleted.
 * Pictures are named by the hash the patch uses (as in hdart_dump /
 * hdart_lib), surfaces by a short number.
 */
#define TRACE_MAX 65536

typedef struct
{
    const char* op;
    char src[44];
    char dst[44];
    int x, y, w, h;
    DWORD flags;
    int frame;
    int watch;                  /* the watched pixel of the scene's surface before the operation, -1 none */
} TRACE_OP;

static void trace_name(char* out, size_t size, const void* p, BOOL hash);

static TRACE_OP* g_trace;
static volatile LONG g_trace_n;
static volatile LONG g_trace_state;    /* 0 idle, 1 armed (from the next frame), 2 recording */
static int g_trace_frames;             /* frames still to record */
static int g_trace_frame;              /* frame number being recorded */
static void* g_vt_sbmp;
static void* g_vt_rtbmp;
static int g_watch_x = -1, g_watch_y;  /* trace file: frames [x y] */
static SURFACE* g_watch_s;              /* the light scene's destination */
static int g_watch_bw, g_watch_bh;      /* or: the game buffer of this size (trace file: frames x y w h) */
static BYTE* g_watch_b;

void poqhd_trace(const char* op, const void* src, const void* dst, int x, int y, int w, int h, DWORD flags)
{
    if (g_trace_state != 2)
        return;

    LONG i = InterlockedIncrement(&g_trace_n) - 1;

    if (i < TRACE_MAX)
    {
        TRACE_OP* o = &g_trace[i];
        BOOL picture = strncmp(op, "light.scene", 11) && strncmp(op, "CDD.", 4) && strncmp(op, "Clear", 5) && strncmp(op, "dd.", 3);

        o->op = op;
        trace_name(o->src, sizeof(o->src), src, picture);
        trace_name(o->dst, sizeof(o->dst), dst, FALSE);
        o->x = x; o->y = y; o->w = w; o->h = h;
        o->flags = flags;
        o->frame = g_trace_frame;

        if (!strncmp(op, "light.scene", 11) && dst)
            g_watch_s = dd_is_surface((void*)dst) ? (SURFACE*)dst : dd_is_surface(*(void**)((BYTE*)dst + 0x74)) ? *(SURFACE**)((BYTE*)dst + 0x74) : NULL;

        if (g_watch_bw)
        {
            const BYTE* c[2] = { src, dst };

            for (int k = 0; k < 2; k++)
                if (c[k] && !dd_is_surface((void*)c[k]) && !IsBadReadPtr(c[k], 0x70) && *(int*)(c[k] + DBUF_W) == g_watch_bw && *(int*)(c[k] + DBUF_H) == g_watch_bh)
                    g_watch_b = (BYTE*)c[k];

            BYTE* px = g_watch_b && g_watch_x >= 0 && g_watch_x < g_watch_bw && g_watch_y < g_watch_bh ? *(BYTE**)(g_watch_b + DBUF_PIXELS) : NULL;
            o->watch = px ? ((WORD*)(px + g_watch_y * *(int*)(g_watch_b + DBUF_PITCH)))[g_watch_x] : -1;
        }
        else
            o->watch = g_watch_s && g_watch_x >= 0 && g_watch_x < (int)g_watch_s->width && g_watch_y < (int)g_watch_s->height && g_watch_s->surface ?
                ((WORD*)(g_watch_s->surface + g_watch_y * g_watch_s->pitch))[g_watch_x] : -1;
    }
}

/* the picture's hash, the patch's (cached by object and size) */
static struct { const void* p; int w, h; DWORD hash; } g_hash_cache[4096];

static DWORD trace_hash(BYTE* paper)
{
    int w = *(int*)(paper + DBUF_W), h = *(int*)(paper + DBUF_H);
    unsigned k = ((unsigned)paper >> 4) % 4096;

    if (g_hash_cache[k].p != paper || g_hash_cache[k].w != w || g_hash_cache[k].h != h)
    {
        /* its painting is not traced */
        LONG state = g_trace_state;
        g_trace_state = 0;
        WORD* px = w > 0 && h > 0 && w <= 4096 && h <= 4096 ? poqhd_hdart_pixels(paper, w, h) : NULL;
        g_trace_state = state;

        g_hash_cache[k].p = paper;
        g_hash_cache[k].w = w;
        g_hash_cache[k].h = h;
        g_hash_cache[k].hash = px ? poqhd_art_hash(px, w, h) : 0;
        free(px);
    }

    return g_hash_cache[k].hash;
}

static const void* g_trace_ids[1024];
static int g_trace_ids_n;

static int trace_id(const void* p)
{
    for (int i = 0; i < g_trace_ids_n; i++)
        if (g_trace_ids[i] == p)
            return i;

    if (g_trace_ids_n < 1024)
        g_trace_ids[g_trace_ids_n++] = p;

    return g_trace_ids_n - 1;
}

static void trace_name(char* out, size_t size, const void* p, BOOL hash)
{
    const BYTE* b = p;

    if (dd_is_surface((void*)p))
    {
        _snprintf(out, size, "dds#%d %dx%d", trace_id(p), (int)((SURFACE*)p)->width, (int)((SURFACE*)p)->height);
        return;
    }

    if (!p || IsBadReadPtr(p, 0x78))
    {
        _snprintf(out, size, "%p", p);
        return;
    }

    void* vt = *(void**)b;
    int w = *(int*)(b + DBUF_W), h = *(int*)(b + DBUF_H);
    SURFACE* s = *(SURFACE**)(b + 0x74);

    if (vt == g_vt_rtbmp || vt == g_vt_sbmp)
    {
        if (hash)
            _snprintf(out, size, "%s %08X %dx%d", vt == g_vt_rtbmp ? "rt" : "sb", (unsigned)trace_hash((BYTE*)b), w, h);
        else
            _snprintf(out, size, "%s#%d %dx%d", vt == g_vt_rtbmp ? "rtbuf" : "sbuf", trace_id(p), w, h);
    }
    else if (dd_is_surface(s))
        _snprintf(out, size, "dds#%d %dx%d", trace_id(s), w, h);
    else
        _snprintf(out, size, "obj#%d vt %p %dx%d", trace_id(p), vt, w, h);
}

static void trace_write()
{
    char path[MAX_PATH];
    LONG count = g_trace_n < TRACE_MAX ? g_trace_n : TRACE_MAX;

    _snprintf(path, sizeof(path), "%strace.txt", g_config.game_path);

    FILE* f = fopen(path, "w");

    if (!f)
        return;

    fprintf(f, "frame %ux%u, %d operations, watch %d,%d on %p (%p)\n", (unsigned)g_ddraw.width, (unsigned)g_ddraw.height, (int)g_trace_n, g_watch_x, g_watch_y, (void*)g_watch_s, g_watch_s ? (void*)g_watch_s->surface : NULL);

    for (LONG i = 0; i < count; i++)
    {
        TRACE_OP* o = &g_trace[i];
        fprintf(f, "%3d %5d %-16s %-28s -> %-22s at %5d,%5d %4dx%-4d flags %X", o->frame, (int)i, o->op, o->src, o->dst, o->x, o->y, o->w, o->h, (unsigned)o->flags);
        fprintf(f, o->watch >= 0 ? "  [%04X]\n" : "\n", o->watch);
    }

    fclose(f);
    poqhd_log("dev: frame trace written, %d operations\n", (int)g_trace_n);
}

/* called at each present (game thread) */
static void trace_frame()
{
    static int tick;
    static char path[MAX_PATH];

    if (!path[0])
        _snprintf(path, sizeof(path) - 1, "%strace", g_config.game_path);

    if (g_trace_state == 2)
    {
        g_trace_frame++;

        if (--g_trace_frames > 0 && g_trace_n < TRACE_MAX)
            return;

        g_trace_state = 0;
        trace_write();
        return;
    }

    if (g_trace_state == 1)
    {
        g_trace_n = 0;
        g_trace_frame = 0;
        g_trace_ids_n = 0;
        g_trace_state = 2;
        return;
    }

    if (++tick % 20 == 0 && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
    {
        FILE* tf = fopen(path, "r");

        g_trace_frames = 1;

        if (tf)
        {
            if (fscanf(tf, "%d", &g_trace_frames) != 1 || g_trace_frames < 1)
                g_trace_frames = 1;

            if (fscanf(tf, "%d %d", &g_watch_x, &g_watch_y) != 2 || g_watch_y < 0)
                g_watch_x = -1;

            if (fscanf(tf, "%d %d", &g_watch_bw, &g_watch_bh) != 2)
                g_watch_bw = g_watch_bh = 0;

            g_watch_b = NULL;

            fclose(tf);
        }

        DeleteFileA(path);

        if (!g_trace)
            g_trace = calloc(TRACE_MAX, sizeof(TRACE_OP));

        if (g_trace)
            g_trace_state = 1;
    }
}

typedef int(__attribute__((thiscall))* CDDPAINTPROC)(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip);
typedef void(__attribute__((thiscall))* CLEARPROC)(BYTE* self, int c, int x, int y, int w, int h);
static CDDPAINTPROC g_cdd_paint;
static CLEARPROC g_clear;

static int __attribute__((thiscall)) trace_cdd_paint(BYTE* self, BYTE* dst, int x, int y, int w, int h, int sx, int sy, DWORD flags, void* clip)
{
    POQHD_TRACE("CDD.Paint", self, dst, x - sx, y - sy, w, h, flags);
    return g_cdd_paint(self, dst, x, y, w, h, sx, sy, flags, clip);
}

static void __attribute__((thiscall)) trace_clear(BYTE* self, int c, int x, int y, int w, int h)
{
    POQHD_TRACE("Clear", NULL, self, x, y, w, h, (DWORD)c);
    g_clear(self, c, x, y, w, h);
}

/*
 * Draw census: every Gfx3D function Poq.exe imports, and every slot of Gfx3D's
 * own vtables, gets a counting stub (inc [count]; jmp [original]), so calls
 * are counted whatever their arguments. Every 10 s in a game (not the menus)
 * the calls per frame are logged, most first.
 */
#define CENSUS_MAX 1500

typedef struct
{
    char name[96];
    volatile LONG count;
    void* orig;
} CENSUS;

static CENSUS* g_census;
static int g_census_n;
static BYTE* g_census_code;
static volatile LONG g_census_frames;

static void* census_stub(const char* name, void* orig)
{
    if (g_census_n >= CENSUS_MAX || !orig)
        return NULL;

    CENSUS* c = &g_census[g_census_n];
    BYTE* s = g_census_code + g_census_n * 16;

    lstrcpynA(c->name, name, sizeof(c->name));
    c->orig = orig;

    /* inc dword ptr [&count] ; jmp dword ptr [&orig] */
    s[0] = 0xFF; s[1] = 0x05; *(void**)(s + 2) = (void*)&c->count;
    s[6] = 0xFF; s[7] = 0x25; *(void**)(s + 8) = (void*)&c->orig;
    g_census_n++;
    return s;
}

/* Gfx3D vtables (exported ??_7<class>@@6B@): the drawing slots of the picture and buffer classes */
static void census_vtables(HMODULE gfx)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)((BYTE*)gfx + ((IMAGE_DOS_HEADER*)gfx)->e_lfanew);
    IMAGE_EXPORT_DIRECTORY* ex = (void*)((BYTE*)gfx + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);
    DWORD* names = (DWORD*)((BYTE*)gfx + ex->AddressOfNames);
    WORD* ords = (WORD*)((BYTE*)gfx + ex->AddressOfNameOrdinals);
    DWORD* funcs = (DWORD*)((BYTE*)gfx + ex->AddressOfFunctions);

    for (DWORD i = 0; i < ex->NumberOfNames; i++)
    {
        const char* n = (const char*)gfx + names[i];

        if (strncmp(n, "??_7", 4))
            continue;

        void** vt = (void**)((BYTE*)gfx + funcs[ords[i]]);
        char cls[64];
        const char* at = strchr(n + 4, '@');
        int len = at ? (int)(at - (n + 4)) : 0;

        _snprintf(cls, sizeof(cls), "%.*s", len, n + 4);

        if (strcmp(cls, "SBMP") && strcmp(cls, "RTBMP") && strcmp(cls, "CDD") && strcmp(cls, "DBUF") && strcmp(cls, "CDIB"))
            continue;

        /* drawing slots only: Paint, PaintNoClip, Rotate, Stretch, Inverse; fills and effects on DBUFs (RTBMP is none) */
        static const BYTE slots[] = { 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x54, 0x58, 0x5C, 0x60, 0x64, 0x68, 0x6C, 0x70, 0x74, 0x78, 0x7C, 0x80 };
        BOOL dbuf = strcmp(cls, "RTBMP") != 0;

        for (int j = 0; j < (int)sizeof(slots) && (dbuf || slots[j] <= 0x20); j++)
        {
            int k = slots[j] / 4;

            if (IsBadReadPtr(&vt[k], 4))
                break;

            char name[96];
            _snprintf(name, sizeof(name), "vt %s+%02X", cls, k * 4);

            void* s = census_stub(name, vt[k]);

            if (s)
                poqhd_patch_ptr(&vt[k], s);
        }
    }
}

static void census_imports(HMODULE gfx)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

    for (IMAGE_IMPORT_DESCRIPTOR* d = (void*)(base + dir->VirtualAddress); d->Name; d++)
    {
        if (lstrcmpiA((const char*)base + d->Name, "Gfx3D.dll") || !d->OriginalFirstThunk)
            continue;

        DWORD* names = (DWORD*)(base + d->OriginalFirstThunk);
        void** slot = (void**)(base + d->FirstThunk);

        for (; *names; names++, slot++)
        {
            if (*names & 0x80000000)
                continue;

            const char* n = (const char*)base + *names + 2;

            /* data imports (vtables, globals) are not functions */
            if (!strncmp(n, "??_7", 4) || !strncmp(n, "?m_", 3) || strstr(n, "@@3"))
                continue;

            char name[96];
            _snprintf(name, sizeof(name), "imp %s", n);

            void* s = census_stub(name, *slot);

            if (s)
                poqhd_patch_ptr(slot, s);
        }
    }
}

void poqhd_dev_frame()
{
    if (g_census)
        InterlockedIncrement(&g_census_frames);

    trace_frame();
}

static int census_cmp(const void* a, const void* b)
{
    LONG x = (*(CENSUS**)a)->count, y = (*(CENSUS**)b)->count;
    return x < y ? 1 : x > y ? -1 : 0;
}

static DWORD WINAPI census_thread(void* p)
{
    static CENSUS* order[CENSUS_MAX];

    for (;;)
    {
        Sleep(10000);

        LONG frames = InterlockedExchange(&g_census_frames, 0);
        BOOL game = !g_poqhd.menu;

        for (int i = 0; i < g_census_n; i++)
            order[i] = &g_census[i];

        qsort(order, g_census_n, sizeof(order[0]), census_cmp);

        if (game && frames > 0)
            poqhd_log("census: %d frames, %dx%d\n", (int)frames, (int)g_ddraw.width, (int)g_ddraw.height);

        for (int i = 0; i < g_census_n; i++)
        {
            LONG c = InterlockedExchange(&order[i]->count, 0);

            if (game && frames > 0 && c > 0)
                poqhd_log("census: %9.1f  %s\n", (double)c / frames, order[i]->name);
        }
    }

    return 0;
}

static void census_init(HMODULE gfx)
{
    g_census = calloc(CENSUS_MAX, sizeof(CENSUS));
    g_census_code = VirtualAlloc(NULL, CENSUS_MAX * 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

    if (!g_census || !g_census_code)
        return;

    census_imports(gfx);
    census_vtables(gfx);

    HANDLE t = CreateThread(NULL, 0, census_thread, NULL, 0, NULL);

    if (t)
        CloseHandle(t);

    poqhd_log("dev: draw census on, %d functions\n", g_census_n);
}

/* the game's Sleep calls (more than 20 in 10 seconds), by caller: time it waits on purpose */
typedef void(WINAPI* SLEEPPROC)(DWORD);

#define SLEEPS_MAX 64

static SLEEPPROC g_sleep;
static CRITICAL_SECTION g_sleeps_cs;
static struct { void* from; LONG count; LONGLONG ms; DWORD last; } g_sleeps[SLEEPS_MAX];
static int g_sleeps_n;

static void WINAPI dev_sleep(DWORD ms)
{
    void* from = __builtin_return_address(0);

    EnterCriticalSection(&g_sleeps_cs);

    int i = 0;

    while (i < g_sleeps_n && g_sleeps[i].from != from)
        i++;

    if (i == g_sleeps_n && g_sleeps_n < SLEEPS_MAX)
    {
        g_sleeps[i].from = from;
        g_sleeps_n++;
    }

    if (i < g_sleeps_n)
    {
        g_sleeps[i].count++;
        g_sleeps[i].ms += ms;
        g_sleeps[i].last = ms;
    }

    LeaveCriticalSection(&g_sleeps_cs);
    g_sleep(ms);
}

static DWORD WINAPI sleeps_thread(void* p)
{
    BYTE* exe = (BYTE*)GetModuleHandleA(NULL);

    for (;;)
    {
        g_sleep(10000);
        EnterCriticalSection(&g_sleeps_cs);

        for (int i = 0; i < g_sleeps_n; i++)
        {
            if (g_sleeps[i].count > 20)
                poqhd_log("dev: %ld Sleep calls from POQ.exe+%X in 10 s, %lld ms in all (last %lu ms)\n",
                    g_sleeps[i].count, (unsigned)((BYTE*)g_sleeps[i].from - exe), g_sleeps[i].ms, g_sleeps[i].last);

            g_sleeps[i].count = 0;
            g_sleeps[i].ms = 0;
        }

        LeaveCriticalSection(&g_sleeps_cs);
    }

    return 0;
}

static void sleeps_init()
{
    InitializeCriticalSection(&g_sleeps_cs);
    g_sleep = (SLEEPPROC)poqhd_patch_import(GetModuleHandleA(NULL), "KERNEL32.dll", "Sleep", (void*)dev_sleep);

    if (g_sleep)
    {
        HANDLE t = CreateThread(NULL, 0, sleeps_thread, NULL, 0, NULL);

        if (t)
            CloseHandle(t);
    }
    else
    {
        poqhd_log("dev: Sleep not imported by the game\n");
    }
}

void poqhd_dev_init()
{
    HMODULE gfx = GetModuleHandleA("Gfx3D.dll");

    sleeps_init();

    if (!gfx)
        return;

    InitializeCriticalSection(&g_dump_cs);
    _snprintf(g_dump_dir, sizeof(g_dump_dir), "%shdart_dump", g_config.game_path);
    CreateDirectoryA(g_dump_dir, NULL);

    /* after hdart's hook when it has one; the Lib export reads with the game's own */
    g_create_xbmp_next = (CREATEXBMPPROC)poqhd_patch_import(GetModuleHandleA(NULL), "Gfx3D.dll",
        "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z", (void*)dev_create_xbmp);
    g_create_xbmp = g_create_xbmp_next ? (CREATEXBMPPROC)GetProcAddress(gfx, "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z") : NULL;

    poqhd_log("dev: art dump %s to %s\n", g_create_xbmp ? "on" : "unavailable", g_dump_dir);

    /* the frame trace: the pictures' classes, Clear and CDD::Paint (before the census: its counting stubs go in front) */
    BYTE* exe = (BYTE*)GetModuleHandleA(NULL);
    char census[MAX_PATH];

    g_vt_sbmp = (void*)GetProcAddress(gfx, "??_7SBMP@@6B@");
    g_vt_rtbmp = (void*)GetProcAddress(gfx, "??_7RTBMP@@6B@");
    g_cdd_paint = (CDDPAINTPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll", "?Paint@CDD@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z", (void*)trace_cdd_paint);
    g_clear = (CLEARPROC)poqhd_patch_import((HMODULE)exe, "Gfx3D.dll", "?Clear@DBUF@@UAEXHHHHH@Z", (void*)trace_clear);

    _snprintf(census, sizeof(census), "%scensus", g_config.game_path);

    if (GetFileAttributesA(census) != INVALID_FILE_ATTRIBUTES || getenv("POQHD_CENSUS"))
        census_init(gfx);
}

#endif
