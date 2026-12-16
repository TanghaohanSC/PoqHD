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

#define DUMP_SEEN 65536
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
 */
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

        for (DWORD i = 0; i < n && 0x100 + (i + 1) * 8 <= size; i++)
        {
            DWORD o = *(DWORD*)(d + 0x100 + i * 8), s = *(DWORD*)(d + 0x104 + i * 8);

            if (s < 0x40 || o + s > size || memcmp(d + o, "xbm", 4))
                continue;

            BYTE* paper = NULL;
            char tag[48];

            if (!g_create_xbmp(d + o, &paper) || !paper)
            {
                failed++;
                continue;
            }

            _snprintf(tag, sizeof(tag), "%s #%u", name, (unsigned)i);
            dev_dump_picture(paper, dir, tag);
            pictures++;
            ((DTORPROC)(*(void***)paper)[0])(paper, 1);
        }

        poqhd_log("dev: %s: %u entries, %u pictures saved to %s (%u failed)\n", line, (unsigned)n, (unsigned)pictures, dir, (unsigned)failed);
    }

    fclose(lf);
}
static int __cdecl dev_create_xbmp(void* data, BYTE** paper)
{
    int r = g_create_xbmp(data, paper);

    /* the menus run at 800x600; in a game the world's sprites are not wanted */
    if (r && paper && *paper && g_ddraw.width <= 800)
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

void poqhd_dev_init()
{
    HMODULE gfx = GetModuleHandleA("Gfx3D.dll");

    if (!gfx)
        return;

    InitializeCriticalSection(&g_dump_cs);
    _snprintf(g_dump_dir, sizeof(g_dump_dir), "%shdart_dump", g_config.game_path);
    CreateDirectoryA(g_dump_dir, NULL);

    g_create_sbmp = (CREATESBMPPROC)GetProcAddress(gfx, "?CreateSbmp@@YAPAVSBMP@@HH@Z");
    g_create_xbmp = (CREATEXBMPPROC)dev_patch_import((BYTE*)GetModuleHandleA(NULL),
        (void*)GetProcAddress(gfx, "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z"), (void*)dev_create_xbmp);

    poqhd_log("dev: art dump %s to %s\n", g_create_xbmp && g_create_sbmp ? "on" : "unavailable", g_dump_dir);
}

#endif
