/*
 * PoqHD's settings in the game's own settings panel (游戏设置, JM31).
 *
 * The panel gets a section of its own below its boxes ("画面与增强"): its
 * picture is made taller (hdart/settings_panel.py, DBF1DEC0_page.png), the
 * buttons under it move down (poqhd_menus.c lays the panel out), and its
 * controls are the game's own kinds, added to the panel's lines in
 * DialogInfo.ini: text labels, ◀ value ▶ choosers like 光影效果, check boxes
 * like 血腥开关. The game's 分辨率 chooser shows PoqHD's sizes.
 *
 * The panel works as the game's own settings do: ◀ ▶ and the check boxes
 * change what the panel shows, 确定 applies it all, 取消 forgets it,
 * 默认设置 sets the defaults. The panel's class is the game's: its data
 * exchange, init and message map (MFC-like) are extended through its vtable.
 */
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include "core.h"
#include "poqhd.h"

/* the section's geometry in the panel (568x373; the section: POQHD_SETTINGS_Y0, POQHD_SETTINGS_ADD rows); hdart/settings_panel.py reads it */
#define SETTINGS_TITLE_Y        344     /* the title strip, 14 rows */
#define SETTINGS_CHOICE_X       40      /* choosers: label, then the value box below it */
#define SETTINGS_CHOICE_Y       366
#define SETTINGS_CHOICE_DX      262
#define SETTINGS_CHOICE_DY      56
#define SETTINGS_CHOICE_COLS    2
#define SETTINGS_CHOICE_COUNT   5       /* a last row not full: centred */
#define SETTINGS_BOX_DX         26      /* the value box (164x36, the 光影效果 one) from the chooser's place */
#define SETTINGS_BOX_DY         18
#define SETTINGS_TOGGLE_X       44      /* check boxes: the emblem (22x22, the 血腥开关 one), its label right of it */
#define SETTINGS_TOGGLE_Y       542
#define SETTINGS_TOGGLE_DX      126
#define SETTINGS_TOGGLE_DY      30
#define SETTINGS_TOGGLE_COLS    4
#define SETTINGS_TOGGLE_ROWS    2

/* the game's settings panel class and what it uses */
#define RVA_PANEL_VTABLE    0x1FA10C
#define RVA_PANEL_MAP       0x1FA0B0    /* its message map: { base map, entries } */
#define RVA_PANEL_GET_MAP   0x147450    /* its GetMessageMap: mov eax, <its map>; ret */
#define RVA_GET_DLG_ITEM    0x180F80    /* thiscall (id) -> control */
#define RVA_DDX_CHECK       0x184260    /* cdecl (data exchange, id, int* value) */
#define RVA_SET_STATE       0x8A30      /* a control's state (a check box: checked), thiscall (state); a jump */
#define RVA_GET_STATE       0x5376      /* thiscall () -> state; a jump */
#define RVA_CHECK_BOX       0x3DF5      /* a button made a check box, thiscall (1); a jump (the panel does it for its own in its init) */
#define SLOT_DDX            34          /* DoDataExchange (data exchange) */
#define SLOT_INIT           55          /* OnInitDialog () */
#define SLOT_MAP            51          /* GetMessageMap () */
#define SLOT_SET_TEXT       5           /* a control's text (const char*, GBK) */

#define ID_RESOLUTION       433         /* the game's 分辨率 chooser: its value, ◀, ▶ */
#define ID_RESOLUTION_PREV  445
#define ID_RESOLUTION_NEXT  446
#define ID_DEFAULTS         448
#define ID_CHOICE           9000        /* + 3 * chooser: value, ◀, ▶ */
#define ID_TOGGLE           9100        /* + check box */
#define ID_TOGGLE_LABEL     9200        /* + check box: its label */

/* night lighting is not a choice: the GPU draws the frame and lights the scene (light_smooth 2) */
enum { CH_WINDOW, CH_ASPECT, CH_UI_SIZE, CH_FILTER, CH_PACING, CH_COUNT };
enum { TG_WEATHER, TG_GLOW, TG_MUSIC_LOOP, TG_DEBAND, TG_FPS, TG_HRTF, TG_SKIP_INTRO, TG_HDTEXT, TG_COUNT };

static const char* g_choice_label[CH_COUNT] = { "显示方式", "画面比例", "界面大小", "画面放大", "帧同步" };
static const char* g_toggle_label[TG_COUNT] = { "高清雨雪", "特效发光", "音乐无缝循环", "暗部去色带", "显示帧率", "耳机3D音效", "跳过片头", "高清文字" };

static const WCHAR* const FILTERS[] = { L"最近邻", L"双线性", L"双三次", L"Lanczos" };      /* FILTER_* */
static const WCHAR* const PACINGS[] = { L"标准", L"可变刷新率", L"锁定刷新率" };           /* frame_pacing */
#define COUNT_OF(a) (int)(sizeof(a) / sizeof((a)[0]))
_Static_assert(COUNT_OF(FILTERS) == FILTER_LANCZOS + 1, "a name per filter");

static const int UI_SIZES[] = { 60, 70, 80, 90, 100, 110, 120, 130, 140, 150 };
#define UI_SIZE_COUNT 10
static const int HEIGHTS[] = { 0 /* automatic */, 720, 900, 1080, 1200 };
#define HEIGHT_COUNT 5

/* what the panel shows */
_Static_assert(CH_COUNT == SETTINGS_CHOICE_COUNT, "the panel picture has a box per chooser");
static int g_choice[CH_COUNT];      /* CH_ASPECT: POQHD_ASPECT_*, CH_UI_SIZE: percent, the others an index */
static int g_height;                /* 0: automatic */
static int g_custom_width;          /* a size by hand (POQHD_ASPECT_CUSTOM): its width */
static int g_toggle[TG_COUNT];

typedef struct
{
    DWORD msg, code, id, last, sig;
    void* fn;
} MAP_ENTRY;

typedef struct
{
    const void* base;
    const MAP_ENTRY* entries;
} MESSAGE_MAP;

typedef void* (__fastcall* GETITEMPROC)(void* dlg, void* edx, int id);
typedef void(__cdecl* DDXCHECKPROC)(void* dx, int id, int* value);
typedef void(__fastcall* DDXPROC)(void* dlg, void* edx, void* dx);
typedef int(__fastcall* INITPROC)(void* dlg, void* edx);
typedef int(__fastcall* GETSTATEPROC)(void* ctl, void* edx);
typedef void(__fastcall* HANDLERPROC)(void* dlg, void* edx);
typedef void(__fastcall* SETSTATEPROC)(void* ctl, void* edx, int state);

static GETITEMPROC g_get_item;
static DDXCHECKPROC g_ddx_check;
static DDXPROC g_ddx;
static INITPROC g_init;
static HANDLERPROC g_defaults;
static SETSTATEPROC g_set_state;
static SETSTATEPROC g_check_box;
static GETSTATEPROC g_get_state;
static MESSAGE_MAP g_map;

/* ---- the settings ---- */

static int settings_ini_get(const char* key, int def)
{
    return GetPrivateProfileIntA("PoqHD", key, def, g_config.ini_path);
}

/* headphone 3D sound: OpenAL Soft (DSOAL) reads alsoft.ini from the game folder; -1: DSOAL not there */
static int settings_hrtf()
{
    char path[MAX_PATH], buf[64];
    _snprintf(path, sizeof(path) - 1, "%sdsound.dll", g_config.game_path);

    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return -1;

    _snprintf(path, sizeof(path) - 1, "%salsoft.ini", g_config.game_path);
    GetPrivateProfileStringA("general", "stereo-encoding", "", buf, sizeof(buf), path);
    return _stricmp(buf, "hrtf") == 0;
}

static void settings_hrtf_set(BOOL on)
{
    char path[MAX_PATH];
    _snprintf(path, sizeof(path) - 1, "%salsoft.ini", g_config.game_path);

    WritePrivateProfileStringA("general", "channels", "stereo", path);
    WritePrivateProfileStringA("general", "stereo-mode", on ? "headphones" : "speakers", path);
    WritePrivateProfileStringA("general", "stereo-encoding", on ? "hrtf" : "panpot", path);
}

/* the settings as they are (the size ones as saved: they apply on loading) */
static void settings_load()
{
    g_choice[CH_WINDOW] = g_config.windowed ? 1 : 0;
    g_choice[CH_FILTER] = g_config.filter;
    g_choice[CH_PACING] = g_poqhd.frame_pacing;
    g_custom_width = settings_ini_get("width", 0);
    g_height = settings_ini_get("height", 0);
    g_choice[CH_ASPECT] = poqhd_aspect_of(settings_ini_get("aspect", POQHD_ASPECT_DISPLAY), g_custom_width, g_height);
    g_choice[CH_UI_SIZE] = settings_ini_get("ui_size", g_poqhd.ui_size);

    g_toggle[TG_WEATHER] = g_poqhd.weather_hd;
    g_toggle[TG_GLOW] = g_poqhd.effect_glow;
    g_toggle[TG_MUSIC_LOOP] = g_poqhd.music_loop;
    g_toggle[TG_DEBAND] = g_poqhd.deband > 0;
    g_toggle[TG_FPS] = g_poqhd.fps;
    g_toggle[TG_HRTF] = settings_hrtf() == 1;
    g_toggle[TG_SKIP_INTRO] = settings_ini_get("skip_intro", g_poqhd.skip_intro);
    g_toggle[TG_HDTEXT] = g_poqhd.hdtext;
}

static void settings_defaults()
{
    g_choice[CH_WINDOW] = 0;
    g_choice[CH_FILTER] = FILTER_LANCZOS;
    g_choice[CH_PACING] = 0;
    g_choice[CH_ASPECT] = POQHD_ASPECT_DISPLAY;
    g_choice[CH_UI_SIZE] = 100;
    g_height = 0;

    g_toggle[TG_WEATHER] = 1;
    g_toggle[TG_GLOW] = 1;
    g_toggle[TG_MUSIC_LOOP] = 1;
    g_toggle[TG_DEBAND] = 1;
    g_toggle[TG_FPS] = 0;
    g_toggle[TG_HRTF] = 0;
    g_toggle[TG_SKIP_INTRO] = 0;
    g_toggle[TG_HDTEXT] = 1;
}

/* the sizes the panel offers for a shape: automatic, then the heights whose picture the game handles */
static int settings_height_count(int aspect)
{
    int count = 1;

    while (count < HEIGHT_COUNT && poqhd_aspect_width(aspect, HEIGHTS[count]) <= POQHD_MENU_MAX_WIDTH)
        count++;

    return count;
}

static int settings_shape()
{
    return g_choice[CH_ASPECT] < 0 ? POQHD_ASPECT_DISPLAY : g_choice[CH_ASPECT];
}

static void settings_step(int item, int dir)
{
    static const int counts[CH_COUNT] = { [CH_WINDOW] = 2, [CH_ASPECT] = POQHD_ASPECT_COUNT, [CH_FILTER] = COUNT_OF(FILTERS), [CH_PACING] = COUNT_OF(PACINGS) };

    if (item == CH_UI_SIZE)
    {
        int i = 0;

        while (i < UI_SIZE_COUNT - 1 && UI_SIZES[i] < g_choice[item])
            i++;

        if (UI_SIZES[i] == g_choice[item])
            i = (i + dir + UI_SIZE_COUNT) % UI_SIZE_COUNT;

        g_choice[item] = UI_SIZES[i];
        return;
    }

    /* a custom shape (ddraw.ini by hand) steps into the common ones */
    g_choice[item] = g_choice[item] < 0 ? 0 : (g_choice[item] + dir + counts[item]) % counts[item];

    /* a wider shape: the largest size it offers */
    if (item == CH_ASPECT)
    {
        int count = settings_height_count(settings_shape());

        if (g_height > HEIGHTS[count - 1])
            g_height = HEIGHTS[count - 1];
    }
}

static void settings_step_height(int dir)
{
    int count = settings_height_count(settings_shape());
    int i = 0;

    while (i < count - 1 && HEIGHTS[i] < g_height)
        i++;

    /* from a custom size the first step lands on the nearest one */
    if (HEIGHTS[i] == g_height)
        i = (i + dir + count) % count;

    if (g_choice[CH_ASPECT] < 0)
        g_choice[CH_ASPECT] = POQHD_ASPECT_DISPLAY;

    g_height = HEIGHTS[i];
}

static void settings_text(int item, WCHAR* s, int n)
{
    int v = g_choice[item];

    switch (item)
    {
    case CH_WINDOW:
        wcsncpy(s, v ? L"窗口" : L"无边框全屏", n);
        break;
    case CH_FILTER:
        wcsncpy(s, FILTERS[v], n);
        break;
    case CH_PACING:
        wcsncpy(s, PACINGS[v], n);
        break;
    case CH_ASPECT:
        if (v == POQHD_ASPECT_DISPLAY)
        {
            /* the common shape nearest the monitor's */
            static const struct { float a; const WCHAR* name; } shapes[] =
            {
                { 4 / 3.0f, L"4:3" }, { 16 / 10.0f, L"16:10" }, { 16 / 9.0f, L"16:9" }, { 21 / 9.0f, L"21:9" }, { 32 / 9.0f, L"32:9" },
            };
            float a = poqhd_display_aspect();
            int k = 0;

            for (int i = 1; i < COUNT_OF(shapes); i++)
                if (fabsf(shapes[i].a - a) < fabsf(shapes[k].a - a))
                    k = i;

            _snwprintf(s, n, L"自动 %s", shapes[k].name);
        }
        else
            wcsncpy(s, v == POQHD_ASPECT_16_9 ? L"16:9" : v == POQHD_ASPECT_16_10 ? L"16:10" : L"自定义", n);
        break;
    case CH_UI_SIZE:
        _snwprintf(s, n, L"%d%%", v);
        break;
    }

    s[n - 1] = 0;
}

static void settings_height_text(WCHAR* s, int n)
{
    int w, h;

    if (g_choice[CH_ASPECT] == POQHD_ASPECT_CUSTOM)
        _snwprintf(s, n, L"%d×%d", g_custom_width, g_height);
    else if (g_height > 0)
        _snwprintf(s, n, L"%d×%d", poqhd_aspect_width(settings_shape(), g_height), g_height);
    else
    {
        poqhd_auto_size(settings_shape(), &w, &h);
        _snwprintf(s, n, L"自动 %d×%d", w, h);
    }

    s[n - 1] = 0;
}

/* 确定: what the panel shows becomes the settings */
static void settings_apply()
{
    int height = settings_ini_get("height", 0);
    int aspect = poqhd_aspect_of(settings_ini_get("aspect", POQHD_ASPECT_DISPLAY), settings_ini_get("width", 0), height);
    int ui_size = settings_ini_get("ui_size", g_poqhd.ui_size);

    if (g_choice[CH_FILTER] != g_config.filter)
    {
        g_config.filter = g_choice[CH_FILTER];
        core_ini_int("filter", g_config.filter);
    }

    if (g_choice[CH_PACING] != g_poqhd.frame_pacing)
    {
        g_poqhd.frame_pacing = g_choice[CH_PACING];
        core_ini_int("frame_pacing", g_poqhd.frame_pacing);
    }

    /* the size: on loading (one by hand stays as written: only the UI size) */
    if (g_choice[CH_ASPECT] != aspect || g_height != height || g_choice[CH_UI_SIZE] != ui_size)
    {
        if (g_choice[CH_ASPECT] != POQHD_ASPECT_CUSTOM)
        {
            int w, h;

            if (g_height > 0)
                w = poqhd_aspect_width(g_choice[CH_ASPECT], g_height);
            else
                poqhd_auto_size(g_choice[CH_ASPECT], &w, &h);

            core_ini_int("aspect", g_choice[CH_ASPECT]);
            core_ini_int("height", g_height);
            core_ini_int("width", w);
        }

        core_ini_int("ui_size", g_choice[CH_UI_SIZE]);
        poqhd_set_size(g_choice[CH_ASPECT], g_height, g_choice[CH_UI_SIZE]);
    }

    if (g_toggle[TG_WEATHER] != g_poqhd.weather_hd)
        core_ini_int("weather_hd", g_poqhd.weather_hd = g_toggle[TG_WEATHER]);

    if (g_toggle[TG_GLOW] != g_poqhd.effect_glow)
        core_ini_int("effect_glow", g_poqhd.effect_glow = g_toggle[TG_GLOW]);

    if (g_toggle[TG_MUSIC_LOOP] != g_poqhd.music_loop)
        core_ini_int("music_loop", g_poqhd.music_loop = g_toggle[TG_MUSIC_LOOP]);

    if (g_toggle[TG_DEBAND] != (g_poqhd.deband > 0))
        core_ini_int("deband", g_poqhd.deband = g_toggle[TG_DEBAND] ? 8 : 0);

    if (g_toggle[TG_FPS] != g_poqhd.fps)
        core_ini_int("fps", g_poqhd.fps = g_toggle[TG_FPS]);

    if (settings_hrtf() >= 0 && g_toggle[TG_HRTF] != settings_hrtf())
        settings_hrtf_set(g_toggle[TG_HRTF]);

    /* on the next start */
    core_ini_int("skip_intro", g_toggle[TG_SKIP_INTRO]);

    if (g_toggle[TG_HDTEXT] != g_poqhd.hdtext)
        core_ini_int("hdtext", g_poqhd.hdtext = g_toggle[TG_HDTEXT]);

    /* last: it restarts the renderer */
    if (g_choice[CH_WINDOW] != (g_config.windowed ? 1 : 0))
        core_set_windowed(g_choice[CH_WINDOW]);

    poqhd_log("settings: applied from the game's panel\n");
}

/* ---- the panel ---- */

static void settings_set_text(void* dlg, int id, const WCHAR* text)
{
    void* ctl = g_get_item(dlg, NULL, id);
    char gbk[128];

    if (!ctl || WideCharToMultiByte(936, 0, text, -1, gbk, sizeof(gbk), NULL, NULL) <= 0)
        return;

    ((void(__fastcall*)(void*, void*, const char*))(*(void***)ctl)[SLOT_SET_TEXT])(ctl, NULL, gbk);
}

static void settings_show(void* dlg)
{
    WCHAR s[64];

    for (int i = 0; i < CH_COUNT; i++)
    {
        settings_text(i, s, 64);
        settings_set_text(dlg, ID_CHOICE + 3 * i, s);
    }

    settings_height_text(s, 64);
    settings_set_text(dlg, ID_RESOLUTION, s);
}

static void __fastcall settings_ddx(void* dlg, void* edx, void* dx)
{
    g_ddx(dlg, edx, dx);

    /* the panel as the game lays it out (our layout not read): without our controls */
    if (!poqhd_menus_laid_out())
        return;

    BOOL save = ((int*)dx)[1] != 0;
    POQHD_DEV_LOG("settings: data exchange %s, check box %p\n", save ? "from the panel" : "to the panel", g_get_item(dlg, NULL, ID_TOGGLE));

    if (!save)
        settings_load();

    for (int i = 0; i < TG_COUNT; i++)
        g_ddx_check(dx, ID_TOGGLE + i, &g_toggle[i]);

    if (save)
        settings_apply();
}

static int __fastcall settings_init(void* dlg, void* edx)
{
    int r = g_init(dlg, edx);

    if (!poqhd_menus_laid_out())
        return r;

    /* the check boxes: as the panel makes its own */
    for (int i = 0; i < TG_COUNT; i++)
    {
        void* ctl = g_get_item(dlg, NULL, ID_TOGGLE + i);

        if (ctl)
        {
            g_check_box(ctl, NULL, 1);
            g_set_state(ctl, NULL, g_toggle[i]);
        }
    }

    settings_show(dlg);
    return r;
}

/* the ◀ ▶ handlers: one function per button (the map calls them with the dialog only) */
#define CHOOSER(i) \
    static void __fastcall settings_prev_##i(void* dlg, void* edx) { settings_step(i, -1); settings_show(dlg); } \
    static void __fastcall settings_next_##i(void* dlg, void* edx) { settings_step(i, 1); settings_show(dlg); }

CHOOSER(0) CHOOSER(1) CHOOSER(2) CHOOSER(3) CHOOSER(4)

/*
 * Check box labels: clicking one is clicking its box. Ours are buttons with
 * the label's text; the game's labels are in the panel's picture, so a button
 * without text lies over each (x, y: the game's box, from DialogInfo).
 */
typedef struct
{
    int box, x, y, w;
} GAME_LABEL;

static const GAME_LABEL g_game_labels[] =
{
    { 431, 71, 32, 84 },        /* 透明效果 */
    { 437, 59, 261, 84 },       /* 血腥开关 */
    { 438, 59, 294, 84 },       /* 自动存盘 */
    { 439, 223, 254, 84 },      /* 发现敌人 */
    { 440, 403, 254, 84 },      /* 发现陷井 */
    { 441, 223, 283, 104 },     /* 目标被摧毁 */
    { 442, 403, 283, 104 },     /* 生命值过低 */
};
#define GAME_LABEL_COUNT COUNT_OF(g_game_labels)
#define LABEL_COUNT (TG_COUNT + GAME_LABEL_COUNT)

/* the panel's message map: ◀ ▶ and the value of each chooser, the size chooser's three, the labels, 默认设置, the end */
static MAP_ENTRY g_entries[3 * CH_COUNT + 3 + LABEL_COUNT + 1 + 1];

static int settings_label_box(int i)
{
    return i < TG_COUNT ? ID_TOGGLE + i : g_game_labels[i - TG_COUNT].box;
}

#define TOGGLER(i) \
    static void __fastcall settings_label_##i(void* dlg, void* edx) \
    { \
        void* ctl = g_get_item(dlg, NULL, settings_label_box(i)); \
        if (ctl) \
            g_set_state(ctl, NULL, !g_get_state(ctl, NULL)); \
    }

TOGGLER(0) TOGGLER(1) TOGGLER(2) TOGGLER(3) TOGGLER(4) TOGGLER(5) TOGGLER(6) TOGGLER(7)
TOGGLER(8) TOGGLER(9) TOGGLER(10) TOGGLER(11) TOGGLER(12) TOGGLER(13) TOGGLER(14)

static void* const g_label[LABEL_COUNT] = { settings_label_0, settings_label_1, settings_label_2, settings_label_3,
    settings_label_4, settings_label_5, settings_label_6, settings_label_7, settings_label_8, settings_label_9,
    settings_label_10, settings_label_11, settings_label_12, settings_label_13, settings_label_14 };
static void* const g_prev[CH_COUNT] = { settings_prev_0, settings_prev_1, settings_prev_2, settings_prev_3, settings_prev_4 };
static void* const g_next[CH_COUNT] = { settings_next_0, settings_next_1, settings_next_2, settings_next_3, settings_next_4 };

static void __fastcall settings_height_prev(void* dlg, void* edx)
{
    settings_step_height(-1);
    settings_show(dlg);
}

static void __fastcall settings_height_next(void* dlg, void* edx)
{
    settings_step_height(1);
    settings_show(dlg);
}

static void __fastcall settings_on_defaults(void* dlg, void* edx)
{
    if (g_defaults)
        g_defaults(dlg, edx);

    settings_defaults();

    /* the check boxes show the defaults */
    for (int i = 0; i < TG_COUNT; i++)
    {
        void* ctl = g_get_item(dlg, NULL, ID_TOGGLE + i);

        if (ctl)
            g_set_state(ctl, NULL, g_toggle[i]);
    }

    settings_show(dlg);
}

static const void* __fastcall settings_map(void* dlg, void* edx)
{
    return poqhd_menus_laid_out() ? &g_map : g_map.base;
}

/* ---- the panel's lines in DialogInfo.ini ---- */

static int settings_put(char* buf, int size, int n, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int k = n < size ? _vsnprintf(buf + n, size - n, fmt, ap) : -1;
    va_end(ap);
    return k < 0 ? size : n + k;
}

/*
 * A control of the game's replaced (UTF-8), NULL: as it is. The 分辨率
 * chooser shows its three sizes as pictures, one per state: it becomes a text
 * value like 光影效果's, for PoqHD's sizes; its state stays as it was, so the
 * game changes nothing on 确定.
 */
const char* poqhd_settings_replace(const char* section, const char* key, int key_n)
{
    if (strncmp(section, "JM31_", 5) == 0 && key_n == 13 && strncmp(key, "m_pResolution", 13) == 0)
        return "m_pResolution=2,134,140,125,18,58740761,433,,4451,0,0,0,0,0,分辨率,宋体,1,0,0";

    return NULL;
}

/* the controls added to a dialog (UTF-8, one per line); 0: none */
int poqhd_settings_lines(const char* section, char* buf, int size)
{
    int n = 0;

    if (strncmp(section, "JM31_", 5) != 0)
        return 0;

    n = settings_put(buf, size, n, "m_pPoqTitle=10,%d,%d,%d,14,25166105,0,,0,0,0,0,0,0,画 面 与 增 强,宋体,1,dfe1d0,0\n",
        34, SETTINGS_TITLE_Y, 568 - 2 * 34);

    for (int i = 0; i < CH_COUNT; i++)
    {
        int row = i / SETTINGS_CHOICE_COLS, first = row * SETTINGS_CHOICE_COLS;
        int in_row = min(SETTINGS_CHOICE_COLS, CH_COUNT - first);
        int x = SETTINGS_CHOICE_X + (i - first) * SETTINGS_CHOICE_DX + (SETTINGS_CHOICE_COLS - in_row) * SETTINGS_CHOICE_DX / 2;
        int y = SETTINGS_CHOICE_Y + row * SETTINGS_CHOICE_DY;
        int bx = x + SETTINGS_BOX_DX, by = y + SETTINGS_BOX_DY;

        n = settings_put(buf, size, n, "m_pPoqLabel%d=10,%d,%d,140,16,25166105,0,,0,0,0,0,0,0,%s,宋体,1,dfe1d0,0\n",
            i, x + 14, y, g_choice_label[i]);
        n = settings_put(buf, size, n, "m_pPoqPrev%d=2,%d,%d,0,0,9,%d,,4426,0,0,0,0,0,Control,宋体,0,0,0\n",
            i, bx - 9, by + 10, ID_CHOICE + 3 * i + 1);
        n = settings_put(buf, size, n, "m_pPoqValue%d=2,%d,%d,125,18,58740761,%d,,4451,0,0,0,0,0,Control,宋体,1,0,0\n",
            i, bx + 19, by + 7, ID_CHOICE + 3 * i);
        n = settings_put(buf, size, n, "m_pPoqNext%d=2,%d,%d,0,0,9,%d,,4430,0,0,0,0,0,Control,宋体,0,0,0\n",
            i, bx + 165, by + 9, ID_CHOICE + 3 * i + 2);
    }

    for (int i = 0; i < TG_COUNT; i++)
    {
        int x = SETTINGS_TOGGLE_X + (i % SETTINGS_TOGGLE_COLS) * SETTINGS_TOGGLE_DX;
        int y = SETTINGS_TOGGLE_Y + (i / SETTINGS_TOGGLE_COLS) * SETTINGS_TOGGLE_DY;

        n = settings_put(buf, size, n, "m_pPoqCheck%d=2,%d,%d,0,0,4105,%d,,4440,0,0,0,0,0,Control,宋体,0,0,0\n",
            i, x + 2, y + 3, ID_TOGGLE + i);
        n = settings_put(buf, size, n, "m_pPoqCheckLabel%d=2,%d,%d,96,18,25182233,%d,,4451,0,0,0,0,0,%s,宋体,1,dfe1d0,0\n",
            i, x + 26, y + 2, ID_TOGGLE_LABEL + i, g_toggle_label[i]);
    }

    for (int i = 0; i < GAME_LABEL_COUNT; i++)
    {
        const GAME_LABEL* l = &g_game_labels[i];

        n = settings_put(buf, size, n, "m_pPoqGameLabel%d=2,%d,%d,%d,20,25182233,%d,,4451,0,0,0,0,0,,宋体,1,0,0\n",
            i, l->x + 24, l->y + 1, l->w, ID_TOGGLE_LABEL + TG_COUNT + i);
    }

    return n < size ? n : 0;
}

/* ---- hooks ---- */

void poqhd_settings_init()
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    void** vtable = (void**)(base + RVA_PANEL_VTABLE);
    const MESSAGE_MAP* game_map = (const MESSAGE_MAP*)(base + RVA_PANEL_MAP);
    BYTE* map_fn = base + RVA_PANEL_GET_MAP;

    /* the panel's class as expected: its vtable's GetMessageMap (through its jump) returns its map */
    if (poqhd_jump_target(vtable[SLOT_MAP]) != map_fn || map_fn[0] != 0xB8 || *(const void**)(map_fn + 1) != game_map)
    {
        poqhd_log("settings: the game's settings panel is not as expected, PoqHD's settings not added\n");
        return;
    }

    g_get_item = (GETITEMPROC)(base + RVA_GET_DLG_ITEM);
    g_ddx_check = (DDXCHECKPROC)(base + RVA_DDX_CHECK);
    g_set_state = (SETSTATEPROC)(base + RVA_SET_STATE);
    g_get_state = (GETSTATEPROC)(base + RVA_GET_STATE);
    g_check_box = (SETSTATEPROC)(base + RVA_CHECK_BOX);

    /* 默认设置: the game's handler first */
    for (const MAP_ENTRY* e = game_map->entries; e->fn || e->msg; e++)
    {
        if (e->id == ID_DEFAULTS)
            g_defaults = (HANDLERPROC)e->fn;
    }

    int k = 0;

    for (int i = 0; i < CH_COUNT; i++)
    {
        g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_CHOICE + 3 * i + 1, ID_CHOICE + 3 * i + 1, 1, g_prev[i] };
        g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_CHOICE + 3 * i + 2, ID_CHOICE + 3 * i + 2, 1, g_next[i] };

        /* the value: the next one, as the game's 光影效果 value does */
        g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_CHOICE + 3 * i, ID_CHOICE + 3 * i, 1, g_next[i] };
    }

    g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_RESOLUTION_PREV, ID_RESOLUTION_PREV, 1, settings_height_prev };
    g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_RESOLUTION_NEXT, ID_RESOLUTION_NEXT, 1, settings_height_next };
    g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_RESOLUTION, ID_RESOLUTION, 1, settings_height_next };

    for (int i = 0; i < LABEL_COUNT; i++)
        g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_TOGGLE_LABEL + i, ID_TOGGLE_LABEL + i, 1, g_label[i] };
    g_entries[k++] = (MAP_ENTRY){ 0x101, 0x200, ID_DEFAULTS, ID_DEFAULTS, 1, settings_on_defaults };
    g_entries[k] = (MAP_ENTRY){ 0 };
    g_map.base = game_map;
    g_map.entries = g_entries;

    g_ddx = poqhd_patch_ptr(&vtable[SLOT_DDX], (void*)settings_ddx);
    g_init = poqhd_patch_ptr(&vtable[SLOT_INIT], (void*)settings_init);
    poqhd_patch_ptr(&vtable[SLOT_MAP], (void*)settings_map);
    poqhd_log("settings: PoqHD's settings in the game's settings panel\n");
}
