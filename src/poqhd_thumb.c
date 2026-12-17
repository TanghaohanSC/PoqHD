/*
 * Save thumbnails, redrawn.
 *
 * Saving, the game paints its view into a buffer and shrinks it to a 132x100
 * picture (rva 0x1324B0, called at 0xF9D6B), which it writes beside the save
 * as System\<folder>\<name>_NN.scn (SBMP::SaveToXBmpFile); the load and save
 * dialogs read it back (fopen, CreateXBmp) and show it.
 *
 * - The picture is the middle of the view at its own shape (132:100). The game
 *   squeezed the whole view into it: right at 800x600, a wide screen came out
 *   squashed.
 * - The GPU draws the same part of the view from the records it was painted
 *   with (twice the game's size, the redrawn pictures, its own light), as the
 *   frame is drawn. Reduced to the size the dialogs show the picture at, it is
 *   written beside it as <name>_NN.scn.<hash>.png, hash being that of the
 *   picture the dialogs will read: the PNG is that picture's and no other's (a
 *   save written over without it is not shown with an old one).
 * - A dialog reading a .scn makes the PNG beside it with its picture's hash
 *   that picture's redrawn version (poqhd_hdart_redrawn_file).
 * - Saving over a save deletes the old PNGs; deleting one (the dialogs' 删除,
 *   DeleteFileA on each of its files) deletes them with its .scn.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"
#include "render_d3d11.h"
#include "lodepng.h"

#define RVA_THUMB_CALL      0xF9D6B     /* call (thunk to) 0x1324B0: the thumbnail, made while saving */
#define RVA_THUMB_MAKE      0x1324B0    /* push 64h; push 84h; mov ecx, 626178h; call 49BF0h; ret */
#define RVA_THUMB_OBJ       0x226178    /* its object: +0 the buffer the view is painted into */
#define RVA_VIEWS           0x262C48    /* the views: +4 the world's (+34h, +5Ch set while there is one) */
#define RVA_VIEW_PAINT      0x6AF30     /* thiscall (views, buffer): the world painted into the buffer */

#define THUMB_W 132
#define THUMB_H 100
#define MAX_SCALE 6
#define DRAW_SCALE 2                    /* the view drawn at the redrawn pictures' size */

typedef void(__attribute__((thiscall))* VIEWPAINTPROC)(BYTE* views, BYTE* dst);
typedef BYTE*(__cdecl* CREATESBMPPROC)(int w, int h);
typedef int(__attribute__((thiscall))* STRETCHPROC)(BYTE* self, BYTE* dst, int x, int y, int dw, int dh, int sx, int sy,
    DWORD flags, int sw, int sh, void* clip);
typedef BYTE*(__attribute__((thiscall))* PREPAREPROC)(BYTE* self, void* rect);
typedef int(__attribute__((thiscall))* UNPREPAREPROC)(BYTE* self);
typedef LONG(__fastcall* SAVEXBMPROC)(BYTE* self, void* edx, const char* name);
typedef FILE*(__cdecl* FOPENPROC)(const char* name, const char* mode);

static BYTE* g_base;
static CREATESBMPPROC g_create_sbmp;
static SAVEXBMPROC g_save_orig;
static FOPENPROC g_fopen;
static BOOL(WINAPI* g_delete)(const char* name);

/* the thumbnail made, until it is written: what its redrawn version is drawn from */
typedef struct
{
    BYTE* made;
    POQHD_ART_LIST* recs;
    WORD* pixels;
    int w, h;
    RECT part;
    int scale;
} PENDING;

static PENDING g_pending;

typedef struct
{
    DWORD hash;
    int scale;
    char png[MAX_PATH];
    BYTE* rgba;
    int w, h;
} THUMBJOB;

static void thumb_forget()
{
    free(g_pending.recs);
    free(g_pending.pixels);
    memset(&g_pending, 0, sizeof(g_pending));
}

/* the size the dialogs show it at: screen pixels per picture pixel, rounded up (2 .. 6) */
static int thumb_scale()
{
    float view = (float)g_ddraw.render.viewport.height;
    float in_game = g_ddraw.height ? view / g_ddraw.height * g_poqhd.ui_scale : 1.0f;
    float menus = view / 720.0f;
    int s = (int)ceilf(max(in_game, menus) - 0.05f);

    return s < 2 ? 2 : s > MAX_SCALE ? MAX_SCALE : s;
}

/* "<name>.<hash>.png" beside a .scn: its hash, 0 if the file is not one */
static DWORD thumb_png_hash(const char* scn_name, const char* file)
{
    size_t n = strlen(scn_name);
    unsigned hash = 0;
    char rest[8] = { 0 };

    if (_strnicmp(file, scn_name, n) != 0 || file[n] != '.' || sscanf(file + n + 1, "%8X%7s", &hash, rest) != 2 ||
        _stricmp(rest, ".png") != 0)
    {
        return 0;
    }

    return hash;
}

/* the PNGs beside a .scn (full path): each given to hdart, or deleted */
static void thumb_pngs(const char* scn, BOOL forget)
{
    char pattern[MAX_PATH], path[MAX_PATH];
    const char* name = strrchr(scn, '\\');
    WIN32_FIND_DATAA fd;

    name = name ? name + 1 : scn;

    if (_snprintf(pattern, sizeof(pattern), "%s.*.png", scn) >= (int)sizeof(pattern))
        return;

    HANDLE h = FindFirstFileA(pattern, &fd);

    if (h == INVALID_HANDLE_VALUE)
        return;

    do
    {
        DWORD hash = thumb_png_hash(name, fd.cFileName);

        if (!hash || _snprintf(path, sizeof(path), "%.*s%s", (int)(name - scn), scn, fd.cFileName) >= (int)sizeof(path))
            continue;

        if (forget)
            DeleteFileA(path);
        else
            poqhd_hdart_redrawn_file(hash, path);
    } while (FindNextFileA(h, &fd));

    FindClose(h);
}

/* the dialogs read a thumbnail: its redrawn versions known to hdart */
static FILE* __cdecl thumb_fopen(const char* name, const char* mode)
{
    FILE* f = g_fopen(name, mode);
    size_t n = name ? strlen(name) : 0;
    char full[MAX_PATH];

    if (f && n > 4 && _stricmp(name + n - 4, ".scn") == 0 && mode && mode[0] == 'r')
    {
        DWORD len = GetFullPathNameA(name, sizeof(full), full, NULL);

        if (len && len < sizeof(full))
            thumb_pngs(full, FALSE);
    }

    return f;
}

/* a save deleted (the dialogs' 删除 deletes its files one by one): its redrawn thumbnails with its .scn */
static BOOL WINAPI thumb_delete(const char* name)
{
    BOOL ok = g_delete(name);
    size_t n = name ? strlen(name) : 0;
    char full[MAX_PATH];

    if (n > 4 && _stricmp(name + n - 4, ".scn") == 0)
    {
        DWORD len = GetFullPathNameA(name, sizeof(full), full, NULL);

        if (len && len < sizeof(full))
            thumb_pngs(full, TRUE);
    }

    return ok;
}

/* reduced to the size it is shown at, written and given to hdart */
static DWORD WINAPI thumb_encode(LPVOID param)
{
    THUMBJOB* j = (THUMBJOB*)param;
    int k = min(j->scale, j->h / THUMB_H);
    int w = THUMB_W * k, h = THUMB_H * k;
    BYTE* out = k > 0 ? poqhd_rgba_reduce(j->rgba, j->w, j->h, w, h) : NULL;

    if (out)
    {
        /* opaque: RGB */
        for (int i = 0; i < w * h; i++)
            memmove(out + i * 3, out + i * 4, 3);

        unsigned error = lodepng_encode24_file(j->png, out, w, h);

        if (!error)
            poqhd_hdart_redrawn_file(j->hash, j->png);

        poqhd_log("thumb: %s %s\n", j->png, error ? lodepng_error_text(error) : "written");
    }

    free(out);
    free(j->rgba);
    free(j);
    return 0;
}

/* the view drawn (render thread): reduced and written on a thread of its own */
static void thumb_drawn(BYTE* rgba, int w, int h, void* ctx)
{
    THUMBJOB* j = (THUMBJOB*)ctx;

    j->rgba = rgba;
    j->w = w;
    j->h = h;

    HANDLE t = rgba ? CreateThread(NULL, 0, thumb_encode, j, 0, NULL) : NULL;

    if (t)
    {
        CloseHandle(t);
        return;
    }

    free(rgba);
    free(j);
}

/* the thumbnail written (game thread): its redrawn version drawn beside it */
static void thumb_written(const char* name)
{
    char full[MAX_PATH];
    DWORD len = GetFullPathNameA(name, sizeof(full), full, NULL);

    if (!len || len >= sizeof(full))
        return;

    /* the ones of the save written over */
    thumb_pngs(full, TRUE);

    if (!g_pending.recs || !g_pending.pixels || !g_ddraw.render.thread)
        return;

    /* the picture as the dialogs will read it */
    FILE* f = g_fopen(name, "rb");
    BYTE* data = NULL;
    long size = 0;

    if (f && fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0 &&
        (data = malloc(size)) && fread(data, 1, size, f) != (size_t)size)
    {
        free(data);
        data = NULL;
    }

    if (f)
        fclose(f);

    DWORD hash = data ? poqhd_hdart_xbm_hash(data) : 0;
    THUMBJOB* j = hash ? calloc(1, sizeof(THUMBJOB)) : NULL;

    free(data);

    if (!j || _snprintf(j->png, sizeof(j->png), "%s.%08X.png", full, (unsigned)hash) >= (int)sizeof(j->png))
    {
        free(j);
        return;
    }

    j->hash = hash;
    j->scale = g_pending.scale;

    /* the renderer takes the records and pixels over */
    d3d11_records_capture(g_pending.recs, g_pending.pixels, g_pending.w, g_pending.h, &g_pending.part, DRAW_SCALE, thumb_drawn, j);
    g_pending.recs = NULL;
    g_pending.pixels = NULL;
}

static LONG __fastcall thumb_save(BYTE* self, void* edx, const char* name)
{
    LONG r = g_save_orig(self, edx, name);

    if (self == g_pending.made && name)
        thumb_written(name);

    if (self == g_pending.made)
        thumb_forget();

    return r;
}

/* a 16 bit buffer's pixels (malloc), NULL if it is not one */
static WORD* thumb_pixels(BYTE* buf, int w, int h)
{
    if (buf[0x40] != 16)
        return NULL;

    WORD* px = malloc((size_t)w * h * 2);
    BYTE* p = px ? ((PREPAREPROC)(*(void***)buf)[0x44 / 4])(buf, NULL) : NULL;
    int pitch = *(int*)(buf + 0x5C);

    if (p && abs(pitch) >= w * 2)
    {
        for (int y = 0; y < h; y++)
            memcpy(px + (size_t)y * w, p + y * pitch, (size_t)w * 2);
    }
    else
    {
        free(px);
        px = NULL;
    }

    if (p)
        ((UNPREPAREPROC)(*(void***)buf)[0x48 / 4])(buf);

    return px;
}

/* the thumbnail made (game thread, instead of 0x1324B0) */
static BYTE* __cdecl thumb_make(void)
{
    BYTE* views = g_base + RVA_VIEWS;
    BYTE* world = *(BYTE**)(views + 4);

    thumb_forget();

    if (!world || !*(int*)(world + 0x5C) || !*(int*)(world + 0x34))
        return NULL;

    BYTE* src = *(BYTE**)(g_base + RVA_THUMB_OBJ);

    ((VIEWPAINTPROC)(g_base + RVA_VIEW_PAINT))(views, src);

    BYTE* dst = g_create_sbmp(THUMB_W, THUMB_H);

    if (!dst)
        return NULL;

    /* the middle of the view at the picture's shape */
    int sw = *(int*)(src + 0xC), sh = *(int*)(src + 0x10);
    int cw = sw, ch = sh;

    if (sw * THUMB_H > sh * THUMB_W)
        cw = (sh * THUMB_W + THUMB_H / 2) / THUMB_H;
    else
        ch = (sw * THUMB_H + THUMB_W / 2) / THUMB_W;

    int cx = (sw - cw) / 2, cy = (sh - ch) / 2;

    ((STRETCHPROC)(*(void***)src)[0x1C / 4])(src, dst, 0, 0, THUMB_W, THUMB_H, cx, cy, 0, cw, ch, NULL);

    /* its writing watched: SBMP::SaveToXBmpFile, once */
    void** vtbl = *(void***)dst;

    if (!g_save_orig)
    {
        DWORD old_protect;

        g_save_orig = (SAVEXBMPROC)vtbl[0x40 / 4];
        VirtualProtect(&vtbl[0x40 / 4], 4, PAGE_READWRITE, &old_protect);
        vtbl[0x40 / 4] = (void*)thumb_save;
        VirtualProtect(&vtbl[0x40 / 4], 4, old_protect, &old_protect);
    }

    /* what the GPU draws it from: the view's records and pixels */
    if (poqhd_gpu_draw())
    {
        g_pending.recs = poqhd_hdart_buffer_records(src);
        g_pending.pixels = g_pending.recs ? thumb_pixels(src, sw, sh) : NULL;
        g_pending.w = sw;
        g_pending.h = sh;
        SetRect(&g_pending.part, cx, cy, cx + cw, cy + ch);
        g_pending.scale = thumb_scale();
        g_pending.made = dst;

        if (!g_pending.recs || !g_pending.pixels)
            poqhd_log("thumb: the view (%dx%d) has %s, not redrawn\n", sw, sh, g_pending.recs ? "no pixels" : "no records");
    }

    return dst;
}

void poqhd_thumb_init()
{
    g_base = (BYTE*)GetModuleHandleA(NULL);

    HMODULE gfx = GetModuleHandleA("Gfx3D.dll");
    BYTE* call = g_base + RVA_THUMB_CALL;
    BYTE* target = call[0] == 0xE8 ? call + 5 + *(int*)(call + 1) : NULL;

    /* through its jump */
    if (target && target[0] == 0xE9)
        target = target + 5 + *(int*)(target + 1);

    g_create_sbmp = gfx ? (CREATESBMPPROC)GetProcAddress(gfx, "?CreateSbmp@@YAPAVSBMP@@HH@Z") : NULL;

    if (target != g_base + RVA_THUMB_MAKE || !g_create_sbmp)
    {
        poqhd_log("thumb: not where expected, the game's own\n");
        return;
    }

    g_fopen = (FOPENPROC)poqhd_patch_import((HMODULE)g_base, "api-ms-win-crt-stdio-l1-1-0.dll", "fopen", (void*)thumb_fopen);

    if (!g_fopen)
    {
        poqhd_log("thumb: fopen import not found, the game's own\n");
        return;
    }

    g_delete = (BOOL(WINAPI*)(const char*))poqhd_patch_import((HMODULE)g_base, "KERNEL32.dll", "DeleteFileA", (void*)thumb_delete);

    if (!g_delete)
        poqhd_log("thumb: DeleteFileA import not found, a deleted save's redrawn thumbnails stay\n");

    DWORD old_protect;

    VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old_protect);
    *(int*)(call + 1) = (int)((BYTE*)thumb_make - (call + 5));
    VirtualProtect(call, 5, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    poqhd_log("thumb: the middle of the view, redrawn beside the save\n");
}
