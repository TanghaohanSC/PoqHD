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
static BOOL g_applied_poq;   /* running inside Poq.exe */

static void poqhd_patch_dialogs();
static void poqhd_block_crash_upload();
static void poqhd_patch_mp_check();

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

typedef struct
{
    DWORD rva;      /* address of the instruction */
    BYTE prefix[6]; /* opcode + modrm + disp32 that must match */
    DWORD orig;     /* original imm32 */
    DWORD* value;   /* replacement */
} IMM_PATCH;

/*
 * Screen mode switch (two copies: 0x48D20 initial mode set, 0x4A7A0 mode change).
 * In-game mode = 显示模式 + 6; mode 8 is 1920x1080 fullscreen / 1705x960 windowed.
 *   mov dword ptr [ebx+228h], imm32   ; width
 *   mov dword ptr [ebx+22Ch], imm32   ; height
 */
static BOOL poqhd_patch_imms(BYTE* base, IMM_PATCH* p, int count)
{
    for (int i = 0; i < count; i++)
    {
        BYTE* ins = base + p[i].rva;

        if (memcmp(ins, p[i].prefix, 6) != 0 || *(DWORD*)(ins + 6) != p[i].orig)
        {
            poqhd_log("signature mismatch at rva %08X, unsupported Poq.exe build\n", (unsigned)p[i].rva);
            return FALSE;
        }
    }

    for (int i = 0; i < count; i++)
    {
        BYTE* ins = base + p[i].rva;
        DWORD old_protect;

        VirtualProtect(ins + 6, 4, PAGE_EXECUTE_READWRITE, &old_protect);
        *(DWORD*)(ins + 6) = *p[i].value;
        VirtualProtect(ins + 6, 4, old_protect, &old_protect);
        poqhd_log("rva %08X: %u -> %u\n", (unsigned)p[i].rva, (unsigned)p[i].orig, (unsigned)*p[i].value);
    }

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

    for (int i = 0; i < 2; i++)
    {
        DWORD old_protect;

        VirtualProtect(fixed[i], 10, PAGE_EXECUTE_READWRITE, &old_protect);
        memcpy(fixed[i], set32, 10);
        VirtualProtect(fixed[i], 10, old_protect, &old_protect);

        VirtualProtect(listed[i], 26, PAGE_EXECUTE_READWRITE, &old_protect);
        memcpy(listed[i], set32, 10);
        memset(listed[i] + 10, 0x90, 16);
        VirtualProtect(listed[i], 26, old_protect, &old_protect);
    }

    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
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
 * Automatic in-game size: 1920x1080, or 1920x1200 for a 16:10 shape (smaller
 * screens: their native size), scaled up to the screen. Every screen shows the
 * same part of the world; text, light, weather and the UI are still drawn at the
 * monitor's resolution, the UI size is a share of the screen.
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

    *h = min(mh, shape < 1.7f ? POQHD_MENU_MAX_HEIGHT : 1080);
    *w = aspect == POQHD_ASPECT_DISPLAY && mh <= *h ? mw : poqhd_aspect_width(aspect, *h);
    poqhd_limit_size(w, h);
}

/*
 * The settings panel and the automatic size go up to 1920x1080 / 1920x1200; larger
 * sizes only by hand in ddraw.ini, up to 3200 wide (at 3840 the camera can no
 * longer pan left): a wider one keeps its shape at 3200.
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
static int g_pending_aspect, g_pending_height, g_pending_w, g_pending_h, g_pending_ui;

void poqhd_set_size(int aspect, int height, int ui_size)
{
    int w = 0, h = height;

    /* a size set by hand in ddraw.ini stays as it is (only the UI size changes) */
    if (aspect < POQHD_ASPECT_DISPLAY || aspect >= POQHD_ASPECT_COUNT)
    {
        aspect = POQHD_ASPECT_CUSTOM;
        w = g_poqhd.width;
        h = g_poqhd.height;
    }
    else if (h <= 0)
        poqhd_auto_size(aspect, &w, &h);
    else
        w = poqhd_aspect_width(aspect, h);

    poqhd_limit_size(&w, &h);

    g_pending_aspect = aspect;
    g_pending_height = height;
    g_pending_w = w;
    g_pending_h = h;
    g_pending_ui = max(50, min(ui_size, 200));
    g_size_pending = TRUE;

    for (int i = 0; i < 8 && g_res_sites[i]; i++)
    {
        DWORD old_protect;

        VirtualProtect(g_res_sites[i], 4, PAGE_EXECUTE_READWRITE, &old_protect);
        *g_res_sites[i] = (i % 2) ? (DWORD)h : (DWORD)w;
        VirtualProtect(g_res_sites[i], 4, old_protect, &old_protect);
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
    g_poqhd.height_auto = g_pending_height <= 0;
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

    /* aspect missing: width and height as written (older ddraw.ini, or any size by hand) */
    g_poqhd.aspect = GetPrivateProfileIntA("PoqHD", "aspect", POQHD_ASPECT_CUSTOM, ini);

    /* a written size that is one of the shapes counts as that shape (the monitor's first) */
    for (int a = POQHD_ASPECT_DISPLAY; g_poqhd.aspect == POQHD_ASPECT_CUSTOM && g_poqhd.height > 0 && a < POQHD_ASPECT_COUNT; a++)
    {
        if (abs(poqhd_aspect_width(a, g_poqhd.height) - g_poqhd.width) <= 8)
            g_poqhd.aspect = a;
    }

    if (g_poqhd.aspect >= POQHD_ASPECT_DISPLAY && g_poqhd.aspect < POQHD_ASPECT_COUNT)
    {
        /* height 0: automatic */
        g_poqhd.height_auto = g_poqhd.height <= 0;

        if (g_poqhd.height_auto)
            poqhd_auto_size(g_poqhd.aspect, &g_poqhd.width, &g_poqhd.height);
        else
            g_poqhd.width = poqhd_aspect_width(g_poqhd.aspect, g_poqhd.height);
    }
    else
    {
        g_poqhd.aspect = POQHD_ASPECT_CUSTOM;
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
    g_poqhd.music_loop = GetPrivateProfileIntA("PoqHD", "music_loop", 0, ini);
    g_poqhd.skip_intro = GetPrivateProfileIntA("PoqHD", "skip_intro", 0, ini);
    g_poqhd.fps = GetPrivateProfileIntA("PoqHD", "fps", 0, ini);
    g_poqhd.light_smooth = GetPrivateProfileIntA("PoqHD", "light_smooth", 2, ini);

    /* the GPU draws the scene from its records and lights them itself: the CPU lighting (0, 1) is for the game's own frame (gpu_draw=0) */
    if (g_poqhd.gpu_draw && g_poqhd.light_smooth != 2)
    {
        poqhd_log("PoqHD: light_smooth=%d is for gpu_draw=0; the GPU lights the scene\n", g_poqhd.light_smooth);
        g_poqhd.light_smooth = 2;
    }

    g_poqhd.filter_stretch = GetPrivateProfileIntA("PoqHD", "filter_stretch", 1, ini);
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

    /* UI size in percent of the screen it covers; older ddraw.ini: ui_scale, relative to the world */
    int h = g_poqhd.height > 0 ? g_poqhd.height : 1080;
    g_poqhd.ui_size = GetPrivateProfileIntA("PoqHD", "ui_size", 0, ini);

    if (g_poqhd.ui_size <= 0)
    {
        GetPrivateProfileStringA("PoqHD", "ui_scale", "1.5", buf, sizeof(buf), ini);
        g_poqhd.ui_size = (int)(atof(buf) * 720.0 / h * 100.0 / 10.0 + 0.5) * 10;
    }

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

    g_applied_poq = TRUE;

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
#endif
#ifdef POQHD_DEV
    poqhd_dev_init();
#endif
    poqhd_patch_dialogs();
    poqhd_block_crash_upload();
    poqhd_patch_mp_check();
    poqhd_patch_mode_select(base);
    poqhd_menus_init();
    poqhd_data_init();
    poqhd_thumb_init();     /* after the menus: its fopen goes on to theirs */

    if (g_poqhd.width > 0 && g_poqhd.height > 0)
    {
        static const BYTE w228[6] = { 0xC7, 0x83, 0x28, 0x02, 0x00, 0x00 };
        static const BYTE h22c[6] = { 0xC7, 0x83, 0x2C, 0x02, 0x00, 0x00 };
        DWORD* w = (DWORD*)&g_poqhd.width;
        DWORD* h = (DWORD*)&g_poqhd.height;

        IMM_PATCH res[] = {
            { 0x48E8C, {0}, 1920, w }, { 0x48E96, {0}, 1080, h },
            { 0x4A8CA, {0}, 1920, w }, { 0x4A8D4, {0}, 1080, h },
            { 0x48E76, {0}, 1705, w }, { 0x48E80, {0}, 960, h },
            { 0x4A8B4, {0}, 1705, w }, { 0x4A8BE, {0}, 960, h },
        };

        for (int i = 0; i < (int)(sizeof(res) / sizeof(res[0])); i++)
            memcpy(res[i].prefix, (i % 2) ? h22c : w228, 6);

        if (poqhd_patch_imms(base, res, sizeof(res) / sizeof(res[0])))
        {
            for (int i = 0; i < 8; i++)
                g_res_sites[i] = (DWORD*)(base + res[i].rva + 6);

            poqhd_log("in-game resolution patched to %dx%d\n", g_poqhd.width, g_poqhd.height);
        }
    }
}

/*
 * Some prompts (e.g. "save will be overwritten") are real Win32 dialogs created
 * through MFC, drawn by Windows on top of the game at their 96 DPI pixel size,
 * which is tiny on a high DPI screen since cnc-ddraw makes the process DPI
 * aware. Popup dialogs are created DPI unaware with GDI scaling instead, so
 * Windows scales them to the monitor DPI and still renders their text sharply.
 */
typedef HWND(WINAPI* CREATEDIALOGINDIRECTPARAMWPROC)(HINSTANCE, LPCDLGTEMPLATEW, HWND, DLGPROC, LPARAM);
typedef HWND(WINAPI* CREATEDIALOGINDIRECTPARAMAPROC)(HINSTANCE, LPCDLGTEMPLATEA, HWND, DLGPROC, LPARAM);
typedef DPI_AWARENESS_CONTEXT(WINAPI* SETTHREADDPIAWARENESSCONTEXTPROC)(DPI_AWARENESS_CONTEXT);

static CREATEDIALOGINDIRECTPARAMWPROC g_create_dialog_w;
static CREATEDIALOGINDIRECTPARAMAPROC g_create_dialog_a;
static SETTHREADDPIAWARENESSCONTEXTPROC g_set_thread_dpi;

static BOOL poqhd_dialog_is_popup(const void* tmpl)
{
    if (!tmpl)
        return FALSE;

    /* DLGTEMPLATEEX starts with dlgVer = 1, signature = 0xFFFF; its style is at +12 */
    const WORD* w = tmpl;
    DWORD style = (w[0] == 1 && w[1] == 0xFFFF) ? *(const DWORD*)((const BYTE*)tmpl + 12) : ((const DLGTEMPLATE*)tmpl)->style;

    return !(style & WS_CHILD);
}

static HWND WINAPI poqhd_CreateDialogIndirectParamW(HINSTANCE inst, LPCDLGTEMPLATEW tmpl, HWND parent, DLGPROC proc, LPARAM param)
{
    if (!g_set_thread_dpi || !poqhd_dialog_is_popup(tmpl))
        return g_create_dialog_w(inst, tmpl, parent, proc, param);

    DPI_AWARENESS_CONTEXT prev = g_set_thread_dpi(DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED);
    HWND hwnd = g_create_dialog_w(inst, tmpl, parent, proc, param);
    g_set_thread_dpi(prev);
    return hwnd;
}

static HWND WINAPI poqhd_CreateDialogIndirectParamA(HINSTANCE inst, LPCDLGTEMPLATEA tmpl, HWND parent, DLGPROC proc, LPARAM param)
{
    if (!g_set_thread_dpi || !poqhd_dialog_is_popup(tmpl))
        return g_create_dialog_a(inst, tmpl, parent, proc, param);

    DPI_AWARENESS_CONTEXT prev = g_set_thread_dpi(DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED);
    HWND hwnd = g_create_dialog_a(inst, tmpl, parent, proc, param);
    g_set_thread_dpi(prev);
    return hwnd;
}

/* replaces a module's import of dll!func, returns the previous target */
void* poqhd_patch_import(HMODULE mod, const char* dll, const char* func, void* hook)
{
    BYTE* base = (BYTE*)mod;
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
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;

            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);

            if (strcmp((char*)ibn->Name, func) == 0)
            {
                void* prev = (void*)iat->u1.Function;
                DWORD old_protect;

                VirtualProtect(&iat->u1.Function, 4, PAGE_READWRITE, &old_protect);
                iat->u1.Function = (DWORD)hook;
                VirtualProtect(&iat->u1.Function, 4, old_protect, &old_protect);
                return prev;
            }
        }
    }

    return NULL;
}

static void poqhd_patch_dialogs()
{
    HMODULE mfc = GetModuleHandleA("mfc140.dll");
    g_set_thread_dpi = (SETTHREADDPIAWARENESSCONTEXTPROC)GetProcAddress(GetModuleHandleA("user32.dll"), "SetThreadDpiAwarenessContext");

    if (!mfc || !g_set_thread_dpi)
        return;

    g_create_dialog_w = poqhd_patch_import(mfc, "USER32.dll", "CreateDialogIndirectParamW", (void*)poqhd_CreateDialogIndirectParamW);
    g_create_dialog_a = poqhd_patch_import(mfc, "USER32.dll", "CreateDialogIndirectParamA", (void*)poqhd_CreateDialogIndirectParamA);

    if (!g_create_dialog_a)
        g_create_dialog_a = (CREATEDIALOGINDIRECTPARAMAPROC)GetProcAddress(GetModuleHandleA("user32.dll"), "CreateDialogIndirectParamA");

    poqhd_log("dialogs: DPI scaled popups (A %s, W %s)\n", g_create_dialog_a ? "ok" : "-", g_create_dialog_w ? "ok" : "-");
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
    void** slot = (void**)((BYTE*)GetModuleHandleA(NULL) + 0x557D74);   /* POQ.exe import of WININET!InternetOpenA */
    HMODULE wininet = GetModuleHandleA("wininet.dll");
    void* real = wininet ? (void*)GetProcAddress(wininet, "InternetOpenA") : NULL;
    DWORD old_protect;

    if (!real || *slot != real)
    {
        poqhd_log("crash upload: import mismatch, not blocked\n");
        return;
    }

    VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect);
    *slot = (void*)poqhd_InternetOpenA;
    VirtualProtect(slot, 4, old_protect, &old_protect);
    poqhd_log("crash upload: blocked (local dumps kept)\n");
}

/*
 * The multiplayer button asks the publisher's server whether multiplayer is
 * activated for this machine (UIWndEx.dll ordinal 7: an HTTP request with the
 * machine's MAC address, made on the window's thread). The multiplayer
 * service is closed: the answer was always "no", after many seconds in which
 * the window stopped answering. It is now "no" at once, and nothing is sent;
 * the game shows its own "not open yet" message as before.
 */
static char __cdecl poqhd_mp_check()
{
    poqhd_log("multiplayer: closed (the publisher's service is gone), not asked\n");
    return 0;
}
static void poqhd_patch_mp_check()
{
    void** slot = (void**)((BYTE*)GetModuleHandleA(NULL) + 0x557B34);   /* POQ.exe import of UIWndEx.dll ordinal 7 */
    HMODULE ui = GetModuleHandleA("UIWndEx.dll");
    void* real = ui ? (void*)GetProcAddress(ui, "UIWndEx_IsEnableMutliPlayer") : NULL;
    DWORD old_protect;

    if (!real || *slot != real)
    {
        poqhd_log("multiplayer: import mismatch, check left as it was\n");
        return;
    }

    VirtualProtect(slot, 4, PAGE_READWRITE, &old_protect);
    *slot = (void*)poqhd_mp_check;
    VirtualProtect(slot, 4, old_protect, &old_protect);
}
HMODULE poqhd_gfx_module()
{
    return GetModuleHandleA("Gfx3D.dll");
}
