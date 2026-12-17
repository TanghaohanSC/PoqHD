/*
 * PoqHD - runtime patches for 秦殇 (Prince of Qin, Steam build 8087562).
 *
 * Poq.exe is wrapped by SteamStub, so its code section is only decrypted once
 * the game is running. Patches are therefore applied in memory on the first
 * DirectDrawCreate call instead of on disk.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "core.h"
#include "poqhd.h"

POQHD_CONFIG g_poqhd;

static FILE* g_log;
static BOOL g_applied;

static void poqhd_patch_dialogs();
static void poqhd_block_crash_upload();

void poqhd_log(const char* fmt, ...)
{
    if (!g_log)
        return;

    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fflush(g_log);
}

/*
 * The screen mode switch (two copies: 0x48D20 initial mode set, 0x4A7A0 mode
 * change) sets each mode's size:
 *   mov dword ptr [ebx+228h], imm32   ; width
 *   mov dword ptr [ebx+22Ch], imm32   ; height
 */
BOOL poqhd_patch_size_imms(const DWORD* rvas, const DWORD* old, const DWORD* now, int n)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);

    for (int i = 0; i < n; i++)
    {
        BYTE* ins = base + rvas[i];
        DWORD disp = *(DWORD*)(ins + 2);

        if (ins[0] != 0xC7 || ins[1] != 0x83 || (disp != 0x228 && disp != 0x22C) || *(DWORD*)(ins + 6) != old[i])
        {
            poqhd_log("mode size: unexpected code at rva %08X, unsupported POQ.exe build\n", (unsigned)rvas[i]);
            return FALSE;
        }
    }

    for (int i = 0; i < n; i++)
        poqhd_patch(base + rvas[i] + 6, &now[i], 4);

    return TRUE;
}

/*
 * The mode switch (two copies: initial mode set, mode change). It sets the
 * mode's size and 16 bpp, then walks the display modes D3D9 lists and takes
 * size and depth of a listed mode that is not larger:
 *   mov [ebx+228h], reg          ; width of the listed mode
 *   mov eax, [reg+reg+1Dh]
 *   mov [ebx+22Ch], eax          ; height
 *   mov eax, [reg+reg+21h]
 *   mov [ebx+230h], eax          ; depth
 * So the game only ran at sizes the monitor's driver happens to list (no
 * 1920x1200 on a 16:9 screen) and in 16 or 32 bpp depending on the driver.
 * The display is ours, any size works: the size stays what the game asked
 * for, and the depth is always 32 bpp, which PoqHD is built for (the game
 * still draws in 16 bit back buffers, the 32 bit primary lets the renderer
 * finish the lighting on the GPU at full precision).
 *   mov dword ptr [ebx+230h], 10h  -> 20h
 *   the three stores above         -> mov dword ptr [ebx+230h], 20h and nops
 */
static void poqhd_patch_mode_select(BYTE* base)
{
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    static const BYTE set16[10] = { 0xC7, 0x83, 0x30, 0x02, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00 };
    static const BYTE set32[10] = { 0xC7, 0x83, 0x30, 0x02, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00 };
    BYTE* fixed[2], *listed[2];
    int n_fixed = 0, n_listed = 0;

    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
    {
        if (!(sec->Characteristics & IMAGE_SCN_CNT_CODE))
            continue;

        BYTE* p = base + sec->VirtualAddress + 16;
        BYTE* end = base + sec->VirtualAddress + sec->Misc.VirtualSize - 10;

        for (; p < end; p++)
        {
            if (memcmp(p, set16, 10) == 0)
            {
                if (n_fixed < 2)
                    fixed[n_fixed] = p;

                n_fixed++;
            }
            /* p = mov eax, [reg+reg+21h]; the 16 bytes before it are the width and height stores */
            else if (p[0] == 0x8B && p[1] == 0x44 && p[3] == 0x21 && p[4] == 0x89 && p[5] == 0x83 &&
                *(DWORD*)(p + 6) == 0x230 &&
                p[-16] == 0x89 && (p[-15] & 0xC7) == 0x83 && *(DWORD*)(p - 14) == 0x228 &&
                p[-10] == 0x8B && p[-9] == 0x44 && p[-7] == 0x1D &&
                p[-6] == 0x89 && p[-5] == 0x83 && *(DWORD*)(p - 4) == 0x22C)
            {
                if (n_listed < 2)
                    listed[n_listed] = p - 16;

                n_listed++;
            }
        }
    }

    if (n_fixed != 2 || n_listed != 2)
    {
        poqhd_log("display mode: signature mismatch (%d/%d), left to the game\n", n_fixed, n_listed);
        return;
    }

    BYTE stores[26];

    memcpy(stores, set32, 10);
    memset(stores + 10, 0x90, 16);

    for (int i = 0; i < 2; i++)
    {
        poqhd_patch(fixed[i], set32, 10);
        poqhd_patch(listed[i], stores, 26);
    }

    poqhd_log("display mode: any size, always 32 bpp (rva %X %X %X %X)\n", (unsigned)(fixed[0] - base),
        (unsigned)(fixed[1] - base), (unsigned)(listed[0] - base), (unsigned)(listed[1] - base));
}

/* the shape of the primary monitor, width / height */
float poqhd_display_aspect()
{
    MONITORINFO mi = { sizeof(mi) };
    POINT origin = { 0, 0 };

    if (!GetMonitorInfoA(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &mi) || mi.rcMonitor.bottom <= mi.rcMonitor.top)
        return 16.0f / 9.0f;

    return (float)(mi.rcMonitor.right - mi.rcMonitor.left) / (mi.rcMonitor.bottom - mi.rcMonitor.top);
}

/*
 * Automatic in-game size: 1080 high (1200 for shapes narrower than 16:9), as
 * wide as the shape (1920x1080 at 16:9, wider screens wider; smaller screens:
 * their native size), scaled up to the screen: screens of a shape show the
 * same part of the world. Text, light, weather and the UI are still drawn at
 * the monitor's resolution, the UI size is a share of the screen.
 */
void poqhd_auto_size(int aspect, int* w, int* h)
{
    MONITORINFO mi = { sizeof(mi) };
    POINT origin = { 0, 0 };
    int mw = 1920, mh = 1080;

    if (GetMonitorInfoA(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &mi) && mi.rcMonitor.bottom > mi.rcMonitor.top)
    {
        mw = mi.rcMonitor.right - mi.rcMonitor.left;
        mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    }

    float shape = aspect == POQHD_ASPECT_DISPLAY ? (float)mw / mh : aspect == POQHD_ASPECT_16_10 ? 1.6f : 16.0f / 9.0f;

    *h = min(mh, shape < 1.7f ? POQHD_AUTO_HEIGHT_NARROW : POQHD_AUTO_HEIGHT);
    *w = aspect == POQHD_ASPECT_DISPLAY && mh <= *h ? mw : poqhd_aspect_width(aspect, *h);
    poqhd_limit_size(w, h);
}

/*
 * Up to 3200 wide (at 3840 the camera can no longer pan left): a wider size
 * (automatic on a very wide screen, or by hand in ddraw.ini) keeps its shape at
 * 3200. The settings panel's sizes go up to 1920 wide.
 */
void poqhd_limit_size(int* w, int* h)
{
    if (*w > POQHD_MAX_WIDTH)
    {
        *h = (*h * POQHD_MAX_WIDTH / *w) & ~1;
        *w = POQHD_MAX_WIDTH;
    }
}

/* in-game width for a shape (POQHD_ASPECT_*) and height, a multiple of 8 */
int poqhd_aspect_width(int aspect, int height)
{
    float a = aspect == POQHD_ASPECT_16_10 ? 16.0f / 10.0f :
        aspect == POQHD_ASPECT_16_9 ? 16.0f / 9.0f : poqhd_display_aspect();

    return ((int)(height * a + 4) / 8) * 8;
}

/* the shape ddraw.ini sets: by hand (-1) only with both sizes given, an unknown one automatic */
int poqhd_aspect_of(int aspect, int width, int height)
{
    if (aspect == POQHD_ASPECT_CUSTOM)
        return width > 0 && height > 0 ? POQHD_ASPECT_CUSTOM : POQHD_ASPECT_DISPLAY;

    return aspect > POQHD_ASPECT_DISPLAY && aspect < POQHD_ASPECT_COUNT ? aspect : POQHD_ASPECT_DISPLAY;
}

/* UI windows relative to the world for a UI size in percent: 100% = the UI covers the same part of the screen at any resolution */
float poqhd_ui_scale_for(int percent, int height)
{
    float k = percent / 100.0f * (height > 0 ? height : 1080) / 720.0f;
    return k < 1.0f ? 1.0f : k > 6.0f ? 6.0f : k;
}

/*
 * Size changes from the settings panel: the game takes the in-game size from the
 * patched instructions every time it enters a game, so new values are written
 * there at once and take over (with the UI scale) at the next mode switch to
 * that size, i.e. when a save is loaded. No restart.
 */
static DWORD* g_res_sites[8];       /* imm32 of the patched instructions: width, height, ... */
static BOOL g_size_pending;
static int g_pending_aspect, g_pending_w, g_pending_h, g_pending_ui;

void poqhd_set_size(int aspect, int height, int ui_size)
{
    int w = 0, h = height;

    /* a size set by hand in ddraw.ini stays as it is (only the UI size changes) */
    if (aspect == POQHD_ASPECT_CUSTOM)
    {
        w = g_poqhd.width;
        h = g_poqhd.height;
    }
    else if (h <= 0)
        poqhd_auto_size(aspect, &w, &h);
    else
        w = poqhd_aspect_width(aspect, h);

    poqhd_limit_size(&w, &h);

    g_pending_aspect = aspect;
    g_pending_w = w;
    g_pending_h = h;
    g_pending_ui = max(50, min(ui_size, 200));
    g_size_pending = TRUE;

    for (int i = 0; i < 8 && g_res_sites[i]; i++)
    {
        DWORD v = (i % 2) ? (DWORD)h : (DWORD)w;

        poqhd_patch(g_res_sites[i], &v, 4);
    }

    poqhd_log("PoqHD: next game %dx%d, UI %d%%\n", w, h, g_pending_ui);
}

/* the game switches the display mode (ddraw SetDisplayMode) */
void poqhd_size_commit(int w, int h)
{
    if (!g_size_pending || w != g_pending_w || h != g_pending_h)
        return;

    g_size_pending = FALSE;
    g_poqhd.aspect = g_pending_aspect;
    g_poqhd.width = w;
    g_poqhd.height = h;
    g_poqhd.ui_size = g_pending_ui;
    g_poqhd.ui_scale = poqhd_ui_scale_for(g_pending_ui, h);
    poqhd_log("PoqHD: in game %dx%d, UI %d%% (%.2fx the world)\n", w, h, g_poqhd.ui_size, g_poqhd.ui_scale);
}

static void poqhd_load_config()
{
    char* ini = g_config.ini_path;

    g_poqhd.width = GetPrivateProfileIntA("PoqHD", "width", 0, ini);
    g_poqhd.height = GetPrivateProfileIntA("PoqHD", "height", 0, ini);

    /* aspect -1: any size by hand, width and height as written */
    g_poqhd.aspect = poqhd_aspect_of(GetPrivateProfileIntA("PoqHD", "aspect", POQHD_ASPECT_DISPLAY, ini), g_poqhd.width, g_poqhd.height);

    if (g_poqhd.aspect != POQHD_ASPECT_CUSTOM)
    {
        /* height 0: automatic */
        if (g_poqhd.height <= 0)
            poqhd_auto_size(g_poqhd.aspect, &g_poqhd.width, &g_poqhd.height);
        else
            g_poqhd.width = poqhd_aspect_width(g_poqhd.aspect, g_poqhd.height);
    }

    if (g_poqhd.width > POQHD_MAX_WIDTH && g_poqhd.height > 0)
    {
        poqhd_log("PoqHD: %dx%d is wider than %d, the game cannot pan left there\n", g_poqhd.width, g_poqhd.height, POQHD_MAX_WIDTH);
        poqhd_limit_size(&g_poqhd.width, &g_poqhd.height);
    }
    g_poqhd.hdtext = GetPrivateProfileIntA("PoqHD", "hdtext", 1, ini);
    g_poqhd.hdart = GetPrivateProfileIntA("PoqHD", "hdart", 1, ini);
    g_poqhd.gpu_draw = GetPrivateProfileIntA("PoqHD", "gpu_draw", 1, ini);
    g_poqhd.deband = GetPrivateProfileIntA("PoqHD", "deband", 8, ini);
    g_poqhd.music_stream = GetPrivateProfileIntA("PoqHD", "music_stream", 1, ini);
    g_poqhd.music_loop = GetPrivateProfileIntA("PoqHD", "music_loop", 1, ini);
    g_poqhd.skip_intro = GetPrivateProfileIntA("PoqHD", "skip_intro", 0, ini);
    g_poqhd.fps = GetPrivateProfileIntA("PoqHD", "fps", 0, ini);
    g_poqhd.light_smooth = GetPrivateProfileIntA("PoqHD", "light_smooth", 2, ini);

    /* the GPU draws the scene from its records and lights them itself: the CPU lighting (0, 1) is for the game's own frame (gpu_draw=0) */
    if (g_poqhd.gpu_draw && g_poqhd.light_smooth != 2)
    {
        poqhd_log("PoqHD: light_smooth=%d is for gpu_draw=0; the GPU lights the scene\n", g_poqhd.light_smooth);
        g_poqhd.light_smooth = 2;
    }

    g_poqhd.video_mp4 = GetPrivateProfileIntA("PoqHD", "video_mp4", 1, ini);
    g_poqhd.weather_hd = GetPrivateProfileIntA("PoqHD", "weather_hd", 1, ini);
    g_poqhd.effect_glow = GetPrivateProfileIntA("PoqHD", "effect_glow", 1, ini);
    g_poqhd.frame_pacing = GetPrivateProfileIntA("PoqHD", "frame_pacing", 0, ini);

    if (g_poqhd.frame_pacing < 0 || g_poqhd.frame_pacing > 2)
        g_poqhd.frame_pacing = 0;
    g_poqhd.text_weight = GetPrivateProfileIntA("PoqHD", "text_weight", FW_NORMAL, ini);

    char buf[64];
    GetPrivateProfileStringA("PoqHD", "text_font", "Microsoft YaHei", buf, sizeof(buf), ini);
    MultiByteToWideChar(CP_UTF8, 0, buf, -1, g_poqhd.text_font, 64);

    GetPrivateProfileStringA("PoqHD", "text_scale", "1.0", buf, sizeof(buf), ini);
    g_poqhd.text_scale = (float)atof(buf);

    if (g_poqhd.text_scale < 0.5f || g_poqhd.text_scale > 2.0f)
        g_poqhd.text_scale = 1.0f;

    /* UI size in percent of the screen it covers */
    int h = g_poqhd.height > 0 ? g_poqhd.height : 1080;
    g_poqhd.ui_size = GetPrivateProfileIntA("PoqHD", "ui_size", 100, ini);

    g_poqhd.ui_size = max(50, min(g_poqhd.ui_size, 200));
    g_poqhd.ui_scale = poqhd_ui_scale_for(g_poqhd.ui_size, h);
}

void poqhd_init()
{
    if (g_applied)
        return;

    g_applied = TRUE;

    if (_strcmpi(g_config.process_file_name, "poq") != 0)
        return;

    char path[MAX_PATH];
    _snprintf(path, sizeof(path) - 1, "%spoqhd.log", g_config.game_path);
    g_log = fopen(path, "w");

    poqhd_load_config();
    poqhd_log("PoqHD: in game %dx%d, UI %d%% (%.2fx the world)\n", g_poqhd.width, g_poqhd.height, g_poqhd.ui_size, g_poqhd.ui_scale);

    BYTE* base = (BYTE*)GetModuleHandleA(NULL);

    poqhd_log("locale: ANSI code page %u, %s\n", GetACP(),
        poqhd_locale_active() ? "game text converted as GBK" : "already GBK, nothing to do");

    poqhd_text_init();
    poqhd_ui_init();
    poqhd_hdart_init();
    poqhd_video_init();
    poqhd_audio_init();
    poqhd_light_init();
    poqhd_fix_init();
    poqhd_pacing_init();
    poqhd_weather_init();
    poqhd_glow_init();
    poqhd_laa_init();
    poqhd_memlog_init();
#ifdef POQHD_DEV
    poqhd_hang_init();
    poqhd_dev_init();
#endif
    poqhd_patch_dialogs();
    poqhd_block_crash_upload();
    poqhd_patch_mode_select(base);
    poqhd_menus_init();
    poqhd_data_init();
    poqhd_thumb_init();     /* after the menus: its fopen goes on to theirs */

    if (g_poqhd.width > 0 && g_poqhd.height > 0)
    {
        /* in-game mode = 显示模式 + 6; mode 8, 1920x1080 full screen and 1705x960 windowed, in both copies */
        static const DWORD rvas[8] = { 0x48E8C, 0x48E96, 0x4A8CA, 0x4A8D4, 0x48E76, 0x48E80, 0x4A8B4, 0x4A8BE };
        static const DWORD old[8] = { 1920, 1080, 1920, 1080, 1705, 960, 1705, 960 };
        DWORD now[8];

        for (int i = 0; i < 8; i++)
            now[i] = (i % 2) ? (DWORD)g_poqhd.height : (DWORD)g_poqhd.width;

        if (poqhd_patch_size_imms(rvas, old, now, 8))
        {
            for (int i = 0; i < 8; i++)
                g_res_sites[i] = (DWORD*)(base + rvas[i] + 6);

            poqhd_log("in-game resolution patched to %dx%d\n", g_poqhd.width, g_poqhd.height);
        }
    }
}

/*
 * Some prompts (e.g. "save will be overwritten") are real Win32 dialogs created
 * through MFC, drawn by Windows on top of the game at their 96 DPI pixel size,
 * which is tiny on a high DPI screen since the process is per monitor DPI
 * aware (core.c). Popup dialogs are created DPI unaware with GDI scaling instead, so
 * Windows scales them to the monitor DPI and still renders their text sharply.
 * (mfc140, the game's MBCS MFC, creates them with the A function only.)
 */
typedef HWND(WINAPI* CREATEDIALOGINDIRECTPARAMAPROC)(HINSTANCE, LPCDLGTEMPLATEA, HWND, DLGPROC, LPARAM);

static CREATEDIALOGINDIRECTPARAMAPROC g_create_dialog;

static BOOL poqhd_dialog_is_popup(const void* tmpl)
{
    if (!tmpl)
        return FALSE;

    /* DLGTEMPLATEEX starts with dlgVer = 1, signature = 0xFFFF; its style is at +12 */
    const WORD* w = tmpl;
    DWORD style = (w[0] == 1 && w[1] == 0xFFFF) ? *(const DWORD*)((const BYTE*)tmpl + 12) : ((const DLGTEMPLATE*)tmpl)->style;

    return !(style & WS_CHILD);
}

static HWND WINAPI poqhd_CreateDialogIndirectParamA(HINSTANCE inst, LPCDLGTEMPLATEA tmpl, HWND parent, DLGPROC proc, LPARAM param)
{
    if (!poqhd_dialog_is_popup(tmpl))
        return g_create_dialog(inst, tmpl, parent, proc, param);

    DPI_AWARENESS_CONTEXT prev = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED);
    HWND hwnd = g_create_dialog(inst, tmpl, parent, proc, param);
    SetThreadDpiAwarenessContext(prev);
    return hwnd;
}

const BYTE g_poqhd_bayer[4][4] =
{
    {   8, 136,  40, 168 },
    { 200,  72, 232, 104 },
    {  56, 184,  24, 152 },
    { 248, 120, 216,  88 },
};

BOOL poqhd_patch(void* at, const void* bytes, int n)
{
    DWORD old_protect;

    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old_protect))
        return FALSE;

    memcpy(at, bytes, n);
    VirtualProtect(at, n, old_protect, &old_protect);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return TRUE;
}

void* poqhd_patch_ptr(void* slot, void* value)
{
    void* prev = *(void**)slot;

    return poqhd_patch(slot, &value, sizeof(value)) ? prev : NULL;
}

void* poqhd_patch_rel32(BYTE* at, void* target)
{
    BYTE* prev = at + 5 + *(int*)(at + 1);
    int rel = (int)((BYTE*)target - (at + 5));

    return poqhd_patch(at + 1, &rel, 4) ? prev : NULL;
}

void* poqhd_patch_detour(BYTE* fn, const BYTE* prologue, int n, void* hook)
{
    BYTE* tramp;
    BYTE jmp[5] = { 0xE9 };

    if (n < 5 || n > 11 || memcmp(fn, prologue, n) != 0 ||
        !(tramp = VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)))
        return NULL;

    memcpy(tramp, prologue, n);
    tramp[n] = 0xE9;
    *(int*)(tramp + n + 1) = (int)((fn + n) - (tramp + n + 5));
    *(int*)(jmp + 1) = (int)((BYTE*)hook - (fn + 5));
    return poqhd_patch(fn, jmp, 5) ? tramp : NULL;
}

BYTE* poqhd_jump_target(BYTE* at)
{
    return at[0] == 0xE9 ? at + 5 + *(int*)(at + 1) : at;
}

void* poqhd_patch_thunk(BYTE* module, DWORD thunk_rva, DWORD target_rva, void* hook)
{
    BYTE* t = module + thunk_rva;

    return t[0] == 0xE9 && poqhd_jump_target(t) == module + target_rva ? poqhd_patch_rel32(t, hook) : NULL;
}

void* poqhd_patch_import(HMODULE mod, const char* dll, const char* func, void* hook)
{
    void** slot = poqhd_import_slot(mod, dll, func);

    return slot ? poqhd_patch_ptr(slot, hook) : NULL;
}

void** poqhd_import_slot(HMODULE mod, const char* dll, const char* func)
{
    BYTE* base = (BYTE*)mod;

    if (!mod)
        return NULL;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

    if (!dir->VirtualAddress)
        return NULL;

    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir->VirtualAddress); d->Name; d++)
    {
        if (_strcmpi((char*)(base + d->Name), dll) != 0 || !d->OriginalFirstThunk)
            continue;

        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);

        for (; names->u1.AddressOfData; names++, iat++)
        {
            BOOL match = IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) ?
                IS_INTRESOURCE(func) && IMAGE_ORDINAL(names->u1.Ordinal) == (WORD)(UINT_PTR)func :
                !IS_INTRESOURCE(func) && strcmp((char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, func) == 0;

            if (match)
                return (void**)&iat->u1.Function;
        }
    }

    return NULL;
}

static void poqhd_patch_dialogs()
{
    HMODULE mfc = GetModuleHandleA("mfc140.dll");

    if (!mfc)
        return;

    g_create_dialog = poqhd_patch_import(mfc, "USER32.dll", "CreateDialogIndirectParamA", (void*)poqhd_CreateDialogIndirectParamA);
    poqhd_log("dialogs: DPI scaled popups %s\n", g_create_dialog ? "yes" : "NO (CreateDialogIndirectParamA import not found)");
}

/*
 * The game's BugTrap crash handler (0xAF1FB0) saves a dump locally and then
 * uploads it by FTP to a hard-coded server with credentials from Game.ini.
 * InternetOpenA is only used there; failing it skips the upload (the handler
 * checks the handle and cleans up), the local dump is still written.
 */
static void* WINAPI poqhd_InternetOpenA(LPCSTR agent, DWORD access, LPCSTR proxy, LPCSTR bypass, DWORD flags)
{
    poqhd_log("crash report upload blocked\n");
    SetLastError(ERROR_ACCESS_DENIED);
    return NULL;
}

static void poqhd_block_crash_upload()
{
    if (poqhd_patch_import(GetModuleHandleA(NULL), "WININET.dll", "InternetOpenA", (void*)poqhd_InternetOpenA))
        poqhd_log("crash upload: blocked (local dumps kept)\n");
    else
        poqhd_log("crash upload: import not found, not blocked\n");
}

HMODULE poqhd_gfx_module()
{
    return GetModuleHandleA("Gfx3D.dll");
}
