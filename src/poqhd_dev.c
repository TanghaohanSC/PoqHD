/*
 * Development build only (build.ps1 -Dev, POQHD_DEV): tools for making the
 * patch, never part of the released ddraw.dll.
 *
 * Art dump: every picture the game creates from its resources (CreateXBmp,
 * imported by Poq.exe from Gfx3D.dll) while the 800x600 menus are shown is
 * drawn onto a blank 16-bit canvas and saved once as
 * <game>\hdart_dump\<hash>_<w>x<h>.png (colour key = transparent), listed in
 * hdart_dump\list.txt. The hash is of the picture's pixels, the same one the
 * released patch uses to find the redrawn picture.
 */
#ifdef POQHD_DEV

#include <windows.h>
#include <stdio.h>
#include "core.h"
#include "poqhd.h"

typedef int(__cdecl* CREATEXBMPPROC)(void* data, BYTE** paper);
typedef BYTE*(__cdecl* CREATESBMPPROC)(int w, int h);
typedef int(__attribute__((thiscall))* PAINTPROC)(BYTE* self, BYTE* dst, int x, int y, DWORD flags, void* clip);
typedef void(__attribute__((thiscall))* DTORPROC)(BYTE* self, int flags);

static CREATEXBMPPROC g_create_xbmp;
static CREATESBMPPROC g_create_sbmp;
static char g_dump_dir[MAX_PATH];
static CRITICAL_SECTION g_dump_cs;

#define DUMP_SEEN 2097152    /* the sprite frames: about 420 thousand */
static DWORD g_seen[DUMP_SEEN];
static int g_seen_n;

/* ---- minimal PNG writer (stored deflate blocks) ---- */

static DWORD g_crc_table[256];

static DWORD png_crc(DWORD c, const BYTE* p, size_t n)
{
    if (!g_crc_table[1])
    {
        for (DWORD i = 0; i < 256; i++)
        {
            DWORD k = i;

            for (int j = 0; j < 8; j++)
                k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1;

            g_crc_table[i] = k;
        }
    }

    for (size_t i = 0; i < n; i++)
        c = g_crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);

    return c;
}

static void png_be32(BYTE* p, DWORD v)
{
    p[0] = (BYTE)(v >> 24); p[1] = (BYTE)(v >> 16); p[2] = (BYTE)(v >> 8); p[3] = (BYTE)v;
}

static void png_chunk(FILE* f, const char* type, const BYTE* data, DWORD n)
{
    BYTE b[4];

    png_be32(b, n);
    fwrite(b, 1, 4, f);
    fwrite(type, 1, 4, f);
    fwrite(data, 1, n, f);

    DWORD c = png_crc(0xFFFFFFFFu, (const BYTE*)type, 4);
    c = png_crc(c, data, n) ^ 0xFFFFFFFFu;
    png_be32(b, c);
    fwrite(b, 1, 4, f);
}

/* rgba: w * h * 4 bytes */
static BOOL png_write(const char* path, const BYTE* rgba, int w, int h)
{
    size_t raw_n = (size_t)(w * 4 + 1) * h;
    BYTE* raw = malloc(raw_n);
    size_t blocks = raw_n / 65535 + 1;
    size_t z_n = 2 + raw_n + blocks * 5 + 4;
    BYTE* z = malloc(z_n);
    FILE* f = NULL;

    if (!raw || !z || !(f = fopen(path, "wb")))
    {
        free(raw);
        free(z);
        return FALSE;
    }

    for (int y = 0; y < h; y++)
    {
        raw[(size_t)y * (w * 4 + 1)] = 0;
        memcpy(raw + (size_t)y * (w * 4 + 1) + 1, rgba + (size_t)y * w * 4, (size_t)w * 4);
    }

    size_t o = 0, left = raw_n, at = 0;
    DWORD a = 1, b = 0;

    z[o++] = 0x78;
    z[o++] = 0x01;

    do
    {
        WORD n = (WORD)(left > 65535 ? 65535 : left);

        z[o++] = left <= 65535 ? 1 : 0;
        z[o++] = (BYTE)n; z[o++] = (BYTE)(n >> 8);
        z[o++] = (BYTE)~n; z[o++] = (BYTE)(~n >> 8);
        memcpy(z + o, raw + at, n);
        o += n;
        at += n;
        left -= n;
    } while (left);

    for (size_t i = 0; i < raw_n; i++)
    {
        a = (a + raw[i]) % 65521;
        b = (b + a) % 65521;
    }

    png_be32(z + o, (b << 16) | a);
    o += 4;

    static const BYTE sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    BYTE ihdr[13];

    png_be32(ihdr, w);
    png_be32(ihdr + 4, h);
    ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;

    fwrite(sig, 1, 8, f);
    png_chunk(f, "IHDR", ihdr, 13);
    png_chunk(f, "IDAT", z, (DWORD)o);
    png_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(raw);
    free(z);
    return TRUE;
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

    saved[saved_n++] = hash;
    _snprintf(path, sizeof(path), "%shdart_lib\\_seen", g_config.game_path);
    CreateDirectoryA(path, NULL);
    _snprintf(path, sizeof(path), "%shdart_lib\\_seen\\%08X_%dx%d.png", g_config.game_path, (unsigned)hash, w, h);

    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
        return;

    BYTE* rgba = malloc((size_t)w * h * 4);

    if (!rgba)
        return;

    for (int i = 0; i < w * h; i++)
    {
        WORD c = px[i];
        BYTE* o = rgba + i * 4;

        o[0] = (BYTE)(((c >> 11) & 31) * 255 / 31);
        o[1] = (BYTE)(((c >> 5) & 63) * 255 / 63);
        o[2] = (BYTE)((c & 31) * 255 / 31);
        o[3] = c == 0xF81F ? 0 : 255;
    }

    png_write(path, rgba, w, h);
    free(rgba);
    poqhd_log("dev: saved %s\n", path);
}

/* saves the picture as dir\<hash>_<w>x<h>.png once; tag goes into dir\list.txt */
static void dev_dump_picture(BYTE* paper, const char* dir, const char* tag)
{
    int w = *(int*)(paper + 0xC), h = *(int*)(paper + 0x10);

    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || !g_create_sbmp)
        return;

    BYTE* canvas = g_create_sbmp(w, h);

    if (!canvas)
        return;

    WORD* px = *(WORD**)(canvas + 0x68);
    const WORD key = 0xF81F;

    for (int i = 0; i < w * h; i++)
        px[i] = key;

    PAINTPROC paint = (PAINTPROC)(*(void***)paper)[0x10 / 4];
    paint(paper, canvas, 0, 0, 0, NULL);

    DWORD hash = 2166136261u;
    const BYTE* p = (const BYTE*)px;

    for (int i = 0; i < w * h * 2; i++)
        hash = (hash ^ p[i]) * 16777619u;

    hash = (hash ^ (DWORD)w) * 16777619u;
    hash = (hash ^ (DWORD)h) * 16777619u;

    EnterCriticalSection(&g_dump_cs);

    /* open addressing set of the hashes saved (0 stands for itself: never stored) */
    BOOL seen = FALSE;
    DWORD slot = (hash * 2654435761u) >> 16;

    while (g_seen[slot & (DUMP_SEEN - 1)] && !seen)
    {
        seen = g_seen[slot & (DUMP_SEEN - 1)] == hash;
        slot++;
    }

    if (!seen && hash && g_seen_n < DUMP_SEEN / 2)
    {
        g_seen[slot & (DUMP_SEEN - 1)] = hash;
        g_seen_n++;

        BYTE* rgba = malloc((size_t)w * h * 4);

        if (rgba)
        {
            int opaque = 0;

            for (int i = 0; i < w * h; i++)
            {
                WORD c = px[i];
                BYTE* o = rgba + i * 4;

                o[0] = (BYTE)(((c >> 11) & 31) * 255 / 31);
                o[1] = (BYTE)(((c >> 5) & 63) * 255 / 63);
                o[2] = (BYTE)((c & 31) * 255 / 31);
                o[3] = c == key ? 0 : 255;
                opaque += c != key;
            }

            char path[MAX_PATH];
            _snprintf(path, sizeof(path), "%s\\%08X_%dx%d.png", dir, (unsigned)hash, w, h);
            png_write(path, rgba, w, h);
            free(rgba);

            _snprintf(path, sizeof(path), "%s\\list.txt", dir);
            FILE* f = fopen(path, "a");

            if (f)
            {
                fprintf(f, "%08X %dx%d type %d opaque %d%% %s\n", (unsigned)hash, w, h, (int)paper[0x40],
                    opaque * 100 / (w * h), tag);
                fclose(f);
            }
        }
    }

    LeaveCriticalSection(&g_dump_cs);

    ((DTORPROC)(*(void***)canvas)[0])(canvas, 1);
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

static void* dev_patch_import(BYTE* base, void* fn, void* hook)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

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
                return fn;
            }
        }
    }

    return NULL;
}

/*
 * Frame trace: with a file named "trace" in the game folder (content: number
 * of frames, default 1), the drawing operations of those frames (between
 * presents) are written to trace.txt in order, and "trace" is deleted. Pictures are named by the hash
 * the patch uses (as in hdart_dump / hdart_lib), surfaces by a short number.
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
static void* g_vt_cdd;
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
                if (c[k] && !dd_is_surface((void*)c[k]) && !IsBadReadPtr(c[k], 0x70) && *(int*)(c[k] + 0xC) == g_watch_bw && *(int*)(c[k] + 0x10) == g_watch_bh)
                    g_watch_b = (BYTE*)c[k];

            BYTE* px = g_watch_b ? *(BYTE**)(g_watch_b + 0x68) : NULL;
            o->watch = px ? ((WORD*)(px + g_watch_y * *(int*)(g_watch_b + 0x5C)))[g_watch_x] : -1;
        }
        else
        o->watch = g_watch_s && g_watch_x >= 0 && g_watch_x < (int)g_watch_s->width && g_watch_y < (int)g_watch_s->height && g_watch_s->surface ?
            ((WORD*)(g_watch_s->surface + g_watch_y * g_watch_s->pitch))[g_watch_x] : -1;
    }
}

/* the picture's hash as in poqhd_hdart.c: drawn onto a key-filled canvas (cached by object and size) */
static struct { const void* p; int w, h; DWORD hash; } g_hash_cache[4096];

static DWORD trace_hash_calc(BYTE* paper);

static DWORD trace_hash(BYTE* paper)
{
    int w = *(int*)(paper + 0xC), h = *(int*)(paper + 0x10);
    unsigned k = ((unsigned)paper >> 4) % 4096;

    if (g_hash_cache[k].p != paper || g_hash_cache[k].w != w || g_hash_cache[k].h != h)
    {
        g_hash_cache[k].p = paper;
        g_hash_cache[k].w = w;
        g_hash_cache[k].h = h;
        g_hash_cache[k].hash = trace_hash_calc(paper);
    }

    return g_hash_cache[k].hash;
}

static DWORD trace_hash_calc(BYTE* paper)
{
    int w = *(int*)(paper + 0xC), h = *(int*)(paper + 0x10);

    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || !g_create_sbmp)
        return 0;

    BYTE* canvas = g_create_sbmp(w, h);

    if (!canvas)
        return 0;

    WORD* px = *(WORD**)(canvas + 0x68);

    for (int i = 0; i < w * h; i++)
        px[i] = 0xF81F;

    LONG state = g_trace_state;
    g_trace_state = 0;
    ((PAINTPROC)(*(void***)paper)[0x10 / 4])(paper, canvas, 0, 0, 0, NULL);
    g_trace_state = state;

    DWORD hash = 2166136261u;
    const BYTE* p = (const BYTE*)px;

    for (int i = 0; i < w * h * 2; i++)
        hash = (hash ^ p[i]) * 16777619u;

    hash = (hash ^ (DWORD)w) * 16777619u;
    hash = (hash ^ (DWORD)h) * 16777619u;
    ((DTORPROC)(*(void***)canvas)[0])(canvas, 1);
    return hash;
}

static const void* g_trace_ids[1024];
static int g_trace_ids_n;

static int trace_id(const void* p)
{
    const void** ids = g_trace_ids;
    int* n = &g_trace_ids_n;
    for (int i = 0; i < *n; i++)
        if (ids[i] == p)
            return i;

    if (*n < 1024)
        ids[(*n)++] = p;

    return *n - 1;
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
    int w = *(int*)(b + 0xC), h = *(int*)(b + 0x10);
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

    if (++tick % 20 == 0 && GetFileAttributesA("trace") != INVALID_FILE_ATTRIBUTES)
    {
        FILE* tf = fopen("trace", "r");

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

        DeleteFileA("trace");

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

static void census_patch(void** slot, void* value)
{
    DWORD old;

    VirtualProtect(slot, 4, PAGE_READWRITE, &old);
    *slot = value;
    VirtualProtect(slot, 4, old, &old);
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

        /* drawing slots only: Paint, PaintNoClip, Rotate, Stretch, Inverse; fills and effects on DBUFs */
        static const BYTE slots[] = { 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x54, 0x58, 0x5C, 0x60, 0x64, 0x68, 0x6C, 0x70, 0x74, 0x78, 0x7C, 0x80 };
        BOOL dbuf = strcmp(cls, "RTBMP") && strcmp(cls, "VPaper");

        if (strcmp(cls, "SBMP") && strcmp(cls, "RTBMP") && strcmp(cls, "CDD") && strcmp(cls, "DBUF") && strcmp(cls, "CDIB"))
            continue;

        for (int j = 0; j < (int)sizeof(slots) && (dbuf || slots[j] <= 0x20); j++)
        {
            int k = slots[j] / 4;

            if (IsBadReadPtr(&vt[k], 4))
                break;

            char name[96];
            _snprintf(name, sizeof(name), "vt %s+%02X", cls, k * 4);

            void* s = census_stub(name, vt[k]);

            if (s)
                census_patch(&vt[k], s);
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
                census_patch(slot, s);

            if (s && !strcmp(n, "?Paint@CDD@@UAEHPAVDBUF@@HHHHHHKPBVGRECT@@@Z"))
            {
                g_cdd_paint = (CDDPAINTPROC)s;
                census_patch(slot, (void*)trace_cdd_paint);
            }
            else if (s && !strcmp(n, "?Clear@DBUF@@UAEXHHHHH@Z"))
            {
                g_clear = (CLEARPROC)s;
                census_patch(slot, (void*)trace_clear);
            }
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

    g_vt_sbmp = (void*)GetProcAddress(gfx, "??_7SBMP@@6B@");
    g_vt_rtbmp = (void*)GetProcAddress(gfx, "??_7RTBMP@@6B@");
    g_vt_cdd = (void*)GetProcAddress(gfx, "??_7CDD@@6B@");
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
    void* fn = (void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "Sleep");

    InitializeCriticalSection(&g_sleeps_cs);
    g_sleep = (SLEEPPROC)fn;

    if (fn && dev_patch_import((BYTE*)GetModuleHandleA(NULL), fn, (void*)dev_sleep))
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

    g_create_sbmp = (CREATESBMPPROC)GetProcAddress(gfx, "?CreateSbmp@@YAPAVSBMP@@HH@Z");
    /* after hdart's hook when it has one; the Lib export reads with the game's own */
    void* create = (void*)GetProcAddress(gfx, "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z");
    void* hd = poqhd_hdart_xbmp_hook();

    g_create_xbmp_next = (CREATEXBMPPROC)dev_patch_import((BYTE*)GetModuleHandleA(NULL), hd ? hd : create, (void*)dev_create_xbmp);
    g_create_xbmp = g_create_xbmp_next ? (CREATEXBMPPROC)create : NULL;

    poqhd_log("dev: art dump %s to %s\n", g_create_xbmp && g_create_sbmp ? "on" : "unavailable", g_dump_dir);

    if (GetFileAttributesA("census") != INVALID_FILE_ATTRIBUTES || getenv("POQHD_CENSUS"))
        census_init(gfx);
}

#endif
