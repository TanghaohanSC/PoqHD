/*
 * PoqHD settings overlay (F11) and frame rate counter.
 *
 * The overlay is drawn by the Direct3D 11 renderer on top of the game. While
 * it is open it takes the keyboard and mouse buttons: Up/Down select, Left/
 * Right/Enter change, Esc or F11 close. Changes are written to ddraw.ini right
 * away; display settings apply at once, the others on the next start.
 */
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include "render_d3d11.h"
#include "core.h"
#include "poqhd.h"

enum
{
    IT_WINDOW,
    IT_FILTER,
    IT_PACING,
    IT_DEBAND,
    IT_LIGHT,
    IT_WEATHER,
    IT_GLOW,
    IT_FPS,
    IT_MUSIC_LOOP,
    IT_HRTF,
    IT_SKIP_INTRO,
    IT_ASPECT,
    IT_RESOLUTION,
    IT_UI_SIZE,
    IT_HDTEXT,
    IT_COUNT
};

/* UI size in percent of the screen it covers (100 = default, 120 = like the 800x600 original) */
static const int UI_SIZES[] = { 60, 70, 80, 90, 100, 110, 120, 130, 140, 150 };
#define UI_SIZE_COUNT 10

/*
 * In-game (logical) heights; the width follows the chosen shape. The game lays
 * out any size, the menu offers up to 1920x1200, larger sizes by hand in ddraw.ini.
 */
static const int HEIGHTS[] = { 0 /* automatic */, 720, 900, 1080, 1200 };
#define HEIGHT_COUNT 5
static CRITICAL_SECTION g_cs;
static BOOL g_cs_ready;
static BOOL g_open;
static int g_sel;
static BOOL g_dirty = TRUE;

/* settings that only apply on the next start */
static int g_ui_size_next;
static int g_aspect_next;
static int g_skip_intro_next;
static int g_width_next, g_height_next;

static POQHD_IMAGE g_menu_img;
static POQHD_IMAGE g_fps_img;

static DWORD g_fps_tick;
static int g_fps_frames;
static int g_fps_shown = -1;

static void poqhd_menu_lock()
{
    if (!g_cs_ready)
    {
        InitializeCriticalSection(&g_cs);
        g_cs_ready = TRUE;
        g_ui_size_next = g_poqhd.ui_size;
        g_aspect_next = g_poqhd.aspect;
        g_skip_intro_next = g_poqhd.skip_intro;
        g_width_next = g_poqhd.width;
        g_height_next = g_poqhd.height_auto ? 0 : g_poqhd.height;
    }

    EnterCriticalSection(&g_cs);
}

static void poqhd_menu_unlock()
{
    LeaveCriticalSection(&g_cs);
}

static void poqhd_ini_int(const char* section, const char* key, int value)
{
    char buf[16];
    _snprintf(buf, sizeof(buf), "%d", value);
    WritePrivateProfileStringA(section, key, buf, g_config.ini_path);
}

/* headphone 3D sound: OpenAL Soft (used by DSOAL for the sound effects) reads alsoft.ini from the game folder */
static int poqhd_hrtf_state()
{
    char path[MAX_PATH], buf[64];
    _snprintf(path, sizeof(path) - 1, "%sdsound.dll", g_config.game_path);

    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES)
        return -1;

    _snprintf(path, sizeof(path) - 1, "%salsoft.ini", g_config.game_path);
    GetPrivateProfileStringA("general", "stereo-encoding", "", buf, sizeof(buf), path);
    return _stricmp(buf, "hrtf") == 0;
}

static void poqhd_hrtf_set(BOOL on)
{
    char path[MAX_PATH];
    _snprintf(path, sizeof(path) - 1, "%salsoft.ini", g_config.game_path);

    WritePrivateProfileStringA("general", "channels", "stereo", path);
    WritePrivateProfileStringA("general", "stereo-mode", on ? "headphones" : "speakers", path);
    WritePrivateProfileStringA("general", "stereo-encoding", on ? "hrtf" : "panpot", path);
}

static int g_hrtf_at_start = -2;

/* the in-game size the menu shows for its current choice (0 = automatic) */
static int poqhd_menu_height()
{
    int w, h;

    if (g_height_next > 0)
        return g_height_next;

    poqhd_auto_size(g_aspect_next < 0 ? POQHD_ASPECT_DISPLAY : g_aspect_next, &w, &h);
    return h;
}

static void poqhd_menu_size_update()
{
    int aspect = g_aspect_next < 0 ? POQHD_ASPECT_DISPLAY : g_aspect_next;
    int w, h;

    if (g_height_next > 0)
        g_width_next = poqhd_aspect_width(aspect, g_height_next);
    else
    {
        poqhd_auto_size(aspect, &w, &h);
        g_width_next = w;
    }

    poqhd_ini_int("PoqHD", "aspect", g_aspect_next);
    poqhd_ini_int("PoqHD", "height", g_height_next);
    poqhd_ini_int("PoqHD", "width", g_width_next);
    poqhd_set_size(g_aspect_next, g_height_next, g_ui_size_next);
}

/* the window mode is switched after the menu lock is released: the switch restarts the renderer, which takes that lock */
static BOOL g_toggle_window;

static void poqhd_menu_label(int item, WCHAR* label, WCHAR* value, int n)
{
    static const WCHAR* filters[] = { L"清晰（最近邻）", L"柔和（双线性）", L"锐利（双三次）", L"更锐利（Lanczos）" };
    const WCHAR* restart = L"（重启后生效）";
    const WCHAR* reload = L"（读档后生效）";

    switch (item)
    {
    case IT_WINDOW:
        wcscpy(label, L"显示方式");
        wcscpy(value, g_config.windowed ? L"窗口（可调大小）" : L"无边框全屏");
        break;
    case IT_FILTER:
        wcscpy(label, L"画面放大滤镜");
        wcscpy(value, filters[g_config.filter >= 0 && g_config.filter <= 3 ? g_config.filter : 2]);
        break;
    case IT_PACING:
        wcscpy(label, L"帧同步");
        poqhd_pacing_describe(value, n);
        break;
    case IT_DEBAND:
        wcscpy(label, L"暗部色带平滑");
        wcscpy(value, g_poqhd.deband > 0 ? L"开" : L"关");
        break;
    case IT_LIGHT:
        wcscpy(label, L"夜间光照");
        wcscpy(value, g_poqhd.light_smooth == 2 ? L"高精度（GPU）" : g_poqhd.light_smooth ? L"平滑（CPU）" : L"原版（4×4 色块）");
        break;
    case IT_WEATHER:
        wcscpy(label, L"雨雪效果");
        wcscpy(value, g_poqhd.weather_hd ? L"高清（半透明雨丝、柔和雪花）" : L"原版");
        break;
    case IT_GLOW:
        wcscpy(label, L"特效半透明");
        wcscpy(value, g_poqhd.effect_glow ? L"发光（亮处提亮）" : L"原版（50% 混合）");
        break;
    case IT_FPS:
        wcscpy(label, L"显示帧率");
        wcscpy(value, g_poqhd.fps ? L"开" : L"关");
        break;
    case IT_MUSIC_LOOP:
        wcscpy(label, L"音乐");
        wcscpy(value, g_poqhd.music_loop ? L"无缝循环" : L"原版（播完稍停后重播）");
        break;
    case IT_HRTF:
    {
        int s = poqhd_hrtf_state();

        if (g_hrtf_at_start == -2)
            g_hrtf_at_start = s;

        wcscpy(label, L"耳机 3D 音效");
        _snwprintf(value, n, L"%s%s", s < 0 ? L"未安装 DSOAL" : s ? L"开（HRTF）" : L"关",
            s >= 0 && s != g_hrtf_at_start ? restart : L"");
        break;
    }
    case IT_SKIP_INTRO:
        wcscpy(label, L"启动商标动画");
        _snwprintf(value, n, L"%s%s", g_skip_intro_next ? L"跳过" : L"播放",
            g_skip_intro_next != g_poqhd.skip_intro ? restart : L"");
        break;
    case IT_ASPECT:
    {
        WCHAR shape[32];

        if (g_aspect_next == POQHD_ASPECT_DISPLAY)
        {
            float a = poqhd_display_aspect();
            _snwprintf(shape, 32, L"跟随显示器（%s）", a > 1.7f ? L"16:9" : a > 1.5f ? L"16:10" : L"4:3");
        }
        else
        {
            wcscpy(shape, g_aspect_next == POQHD_ASPECT_16_9 ? L"16:9" : g_aspect_next == POQHD_ASPECT_16_10 ? L"16:10" : L"自定义（ddraw.ini）");
        }

        wcscpy(label, L"画面比例");
        _snwprintf(value, n, L"%s%s", shape, g_aspect_next != g_poqhd.aspect ? reload : L"");
        break;
    }
    case IT_RESOLUTION:
    {
        BOOL changed = g_height_next != (g_poqhd.height_auto ? 0 : g_poqhd.height) || g_aspect_next != g_poqhd.aspect;

        wcscpy(label, L"游戏内分辨率");
        _snwprintf(value, n, L"%s%d×%d%s%s", g_height_next ? L"" : L"自动（", g_width_next, poqhd_menu_height(),
            g_height_next ? L"" : L"）", changed ? reload : L"");
        break;
    }
    case IT_UI_SIZE:
        wcscpy(label, L"界面大小");
        _snwprintf(value, n, L"%d%%%s%s", g_ui_size_next, g_ui_size_next == 120 ? L"（同 800×600 原版）" : L"",
            g_ui_size_next != g_poqhd.ui_size ? reload : L"");
        break;
    case IT_HDTEXT:
        /* on: the game's text drawn from a font at the screen's resolution; off: the game's own bitmap font */
        wcscpy(label, L"高清文字");
        wcscpy(value, g_poqhd.hdtext ? L"开" : L"关（原版位图字）");
        break;
    }
}

static void poqhd_menu_change(int item, int dir)
{
    switch (item)
    {
    case IT_WINDOW:
        g_toggle_window = TRUE;
        break;
    case IT_FILTER:
        g_config.filter = ((g_config.filter > 3 ? 2 : g_config.filter) + dir + 4) % 4;
        poqhd_ini_int("PoqHD", "filter", g_config.filter);
        break;
    case IT_PACING:
        g_poqhd.frame_pacing = (g_poqhd.frame_pacing + dir + 3) % 3;
        poqhd_ini_int("PoqHD", "frame_pacing", g_poqhd.frame_pacing);
        break;
    case IT_DEBAND:
        g_poqhd.deband = g_poqhd.deband > 0 ? 0 : 8;
        poqhd_ini_int("PoqHD", "deband", g_poqhd.deband);
        break;
    case IT_LIGHT:
        g_poqhd.light_smooth = (g_poqhd.light_smooth + dir + 3) % 3;
        poqhd_ini_int("PoqHD", "light_smooth", g_poqhd.light_smooth);
        break;
    case IT_WEATHER:
        g_poqhd.weather_hd = !g_poqhd.weather_hd;
        poqhd_ini_int("PoqHD", "weather_hd", g_poqhd.weather_hd);
        break;
    case IT_GLOW:
        g_poqhd.effect_glow = !g_poqhd.effect_glow;
        poqhd_ini_int("PoqHD", "effect_glow", g_poqhd.effect_glow);
        break;
    case IT_FPS:
        g_poqhd.fps = !g_poqhd.fps;
        poqhd_ini_int("PoqHD", "fps", g_poqhd.fps);
        break;
    case IT_MUSIC_LOOP:
        g_poqhd.music_loop = !g_poqhd.music_loop;
        poqhd_ini_int("PoqHD", "music_loop", g_poqhd.music_loop);
        break;
    case IT_HRTF:
    {
        int s = poqhd_hrtf_state();

        if (g_hrtf_at_start == -2)
            g_hrtf_at_start = s;

        if (s >= 0)
            poqhd_hrtf_set(!s);

        break;
    }
    case IT_SKIP_INTRO:
        g_skip_intro_next = !g_skip_intro_next;
        poqhd_ini_int("PoqHD", "skip_intro", g_skip_intro_next);
        break;
    case IT_ASPECT:
        /* custom sizes are only set by hand, the menu cycles the shapes */
        g_aspect_next = g_aspect_next < 0 ? POQHD_ASPECT_DISPLAY : (g_aspect_next + dir + POQHD_ASPECT_COUNT) % POQHD_ASPECT_COUNT;

        /* a wider shape may push the size over the limit: the largest height that fits */
        while (g_height_next > 0 && g_height_next > HEIGHTS[1] &&
            poqhd_aspect_width(g_aspect_next, g_height_next) > POQHD_MENU_MAX_WIDTH)
        {
            int i = HEIGHT_COUNT - 1;

            while (i > 1 && HEIGHTS[i] >= g_height_next)
                i--;

            g_height_next = HEIGHTS[i];
        }

        poqhd_menu_size_update();
        break;
    case IT_RESOLUTION:
    {
        int aspect = g_aspect_next < 0 ? POQHD_ASPECT_DISPLAY : g_aspect_next;
        int i = 0, count = 1;

        /* automatic, then the heights whose picture is not wider than the game handles */
        while (count < HEIGHT_COUNT && poqhd_aspect_width(aspect, HEIGHTS[count]) <= POQHD_MENU_MAX_WIDTH)
            count++;

        while (i < count - 1 && HEIGHTS[i] < g_height_next)
            i++;

        /* from a custom size the first step lands on the nearest height */
        if (g_aspect_next >= 0 || HEIGHTS[i] == g_height_next)
            i = (i + dir + count) % count;

        /* the UI size is a share of the screen: it stays, only its scale relative to the world changes */
        g_aspect_next = aspect;
        g_height_next = HEIGHTS[i];
        poqhd_menu_size_update();
        break;
    }    case IT_UI_SIZE:
    {
        int i = 0;

        while (i < UI_SIZE_COUNT - 1 && UI_SIZES[i] < g_ui_size_next)
            i++;

        if (UI_SIZES[i] == g_ui_size_next)
            i = (i + dir + UI_SIZE_COUNT) % UI_SIZE_COUNT;

        g_ui_size_next = UI_SIZES[i];
        poqhd_ini_int("PoqHD", "ui_size", g_ui_size_next);

        /* replaced by ui_size */
        WritePrivateProfileStringA("PoqHD", "ui_scale", NULL, g_config.ini_path);
        poqhd_set_size(g_aspect_next, g_height_next, g_ui_size_next);
        break;
    }
    case IT_HDTEXT:
        /* at once: each line of text the game draws from now on (poqhd_text.c) */
        g_poqhd.hdtext = !g_poqhd.hdtext;
        poqhd_ini_int("PoqHD", "hdtext", g_poqhd.hdtext);
        break;
    }
}

BOOL poqhd_menu_is_open()
{
    return g_open;
}

/* a setting shown in the menu changed elsewhere (Alt+Enter) */
void poqhd_menu_refresh()
{
    g_dirty = TRUE;
}

/* WM_KEYDOWN, returns TRUE if the key was used by the overlay */
BOOL poqhd_menu_key(WPARAM vk)
{
    /* drawn by the Direct3D 11 renderer only */
    if (g_ddraw.renderer != d3d11_render_main)
        return FALSE;

    if (!g_open && vk != VK_F11)
        return FALSE;

    poqhd_menu_lock();

    switch (vk)
    {
    case VK_F11:
        g_open = !g_open;
        break;
    case VK_ESCAPE:
        g_open = FALSE;
        break;
    case VK_UP:
        g_sel = (g_sel + IT_COUNT - 1) % IT_COUNT;
        break;
    case VK_DOWN:
        g_sel = (g_sel + 1) % IT_COUNT;
        break;
    case VK_LEFT:
        poqhd_menu_change(g_sel, -1);
        break;
    case VK_RIGHT:
    case VK_RETURN:
    case VK_SPACE:
        poqhd_menu_change(g_sel, 1);
        break;
    }

    BOOL toggle = g_toggle_window;
    g_toggle_window = FALSE;
    g_dirty = TRUE;
    poqhd_menu_unlock();

    if (toggle)
        core_set_windowed(!g_config.windowed);

    ReleaseSemaphore(g_ddraw.render.sem, 1, NULL);
    return TRUE;
}

static BOOL poqhd_image_alloc(POQHD_IMAGE* img, int w, int h)
{
    if (img->w != w || img->h != h || !img->pixels)
    {
        free(img->pixels);
        img->pixels = calloc((size_t)w * h, 4);
        img->w = img->pixels ? w : 0;
        img->h = img->pixels ? h : 0;
    }

    return img->pixels != NULL;
}

typedef struct
{
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old_bmp;
    DWORD* bits;
    int w, h;
} TEXTCANVAS;

/* white on black, grayscale antialiased: the coverage ends up in every channel */
static BOOL poqhd_canvas_begin(TEXTCANVAS* c, int w, int h)
{
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;

    c->w = w;
    c->h = h;
    c->dc = CreateCompatibleDC(NULL);
    c->bmp = c->dc ? CreateDIBSection(c->dc, &bi, DIB_RGB_COLORS, (void**)&c->bits, NULL, 0) : NULL;

    if (!c->bmp)
    {
        if (c->dc)
            DeleteDC(c->dc);

        return FALSE;
    }

    c->old_bmp = SelectObject(c->dc, c->bmp);
    memset(c->bits, 0, (size_t)w * h * 4);
    SetBkMode(c->dc, TRANSPARENT);
    SetTextColor(c->dc, RGB(255, 255, 255));
    return TRUE;
}

static void poqhd_canvas_end(TEXTCANVAS* c)
{
    SelectObject(c->dc, c->old_bmp);
    DeleteObject(c->bmp);
    DeleteDC(c->dc);
}

static HFONT poqhd_font(int px, int weight)
{
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, g_poqhd.text_font);
}

/* composes coverage in rows [y0, y1) of the canvas over img in the given colour */
static void poqhd_canvas_blend(TEXTCANVAS* c, POQHD_IMAGE* img, int y0, int y1, DWORD rgb)
{
    DWORD r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;

    for (int y = max(y0, 0); y < min(y1, c->h); y++)
    {
        for (int x = 0; x < c->w; x++)
        {
            DWORD a = c->bits[y * c->w + x] & 0xFF;

            if (!a)
                continue;

            DWORD* d = &img->pixels[y * img->w + x];
            DWORD ia = 255 - a;
            DWORD da = (*d >> 24) & 0xFF, dr = (*d >> 16) & 0xFF, dg = (*d >> 8) & 0xFF, db = *d & 0xFF;

            *d = ((a + da * ia / 255) << 24) | ((r * a / 255 + dr * ia / 255) << 16) |
                ((g * a / 255 + dg * ia / 255) << 8) | (b * a / 255 + db * ia / 255);
        }
    }
}

/* a small filled triangle pointing left (dir -1) or right (dir 1), antialiased by 4x4 supersampling */
static void poqhd_menu_arrow(POQHD_IMAGE* img, int cx, int cy, int size, int dir, DWORD rgb)
{
    float half = size / 2.0f;

    for (int y = cy - size / 2 - 1; y <= cy + size / 2 + 1; y++)
    {
        for (int x = cx - size / 2 - 1; x <= cx + size / 2 + 1; x++)
        {
            if (x < 0 || y < 0 || x >= img->w || y >= img->h)
                continue;

            int hits = 0;

            for (int sy = 0; sy < 4; sy++)
            {
                for (int sx = 0; sx < 4; sx++)
                {
                    float px = (x + (sx + 0.5f) / 4 - cx) * dir, py = y + (sy + 0.5f) / 4 - cy;

                    /* tip at +half, base at -half; height = width */
                    hits += px >= -half && px <= half && fabsf(py) <= (half - px) / 2;
                }
            }

            if (!hits)
                continue;

            DWORD a = hits * 255 / 16, ia = 255 - a;
            DWORD* d = &img->pixels[y * img->w + x];
            DWORD da = (*d >> 24) & 0xFF, dr = (*d >> 16) & 0xFF, dg = (*d >> 8) & 0xFF, db = *d & 0xFF;

            *d = ((a + da * ia / 255) << 24) | ((((rgb >> 16) & 0xFF) * a / 255 + dr * ia / 255) << 16) |
                ((((rgb >> 8) & 0xFF) * a / 255 + dg * ia / 255) << 8) | ((rgb & 0xFF) * a / 255 + db * ia / 255);
        }
    }
}

static void poqhd_menu_draw(float scale)
{
    int pad = (int)(28 * scale);
    int row = (int)(46 * scale);
    int font_px = (int)(26 * scale);
    int w = (int)(820 * scale);
    int h = pad * 2 + row * (IT_COUNT + 3);

    if (!poqhd_image_alloc(&g_menu_img, w, h))
        return;

    /* panel: dark, slightly translucent, with a thin gold frame */
    for (int y = 0; y < h; y++)
    {
        for (int x = 0; x < w; x++)
        {
            BOOL frame = x < 2 || y < 2 || x >= w - 2 || y >= h - 2;
            g_menu_img.pixels[y * w + x] = frame ? 0xFFA08850 : 0xE0101418;
        }
    }

    int sel_y = pad + row * (2 + g_sel);

    for (int y = sel_y - row / 8; y < sel_y + row - row / 8; y++)
        for (int x = pad / 2; x < w - pad / 2; x++)
            g_menu_img.pixels[y * w + x] = 0xE8302A1C;

    TEXTCANVAS c;

    if (!poqhd_canvas_begin(&c, w, h))
        return;

    HFONT font = poqhd_font(font_px, FW_NORMAL);
    HFONT title = poqhd_font((int)(font_px * 1.15f), FW_BOLD);
    HFONT small = poqhd_font((int)(font_px * 0.8f), FW_NORMAL);
    HGDIOBJ old_font = SelectObject(c.dc, title);

    RECT rc = { pad, pad, w - pad, pad + row };
    DrawTextW(c.dc, L"PoqHD 设置", -1, &rc, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    poqhd_canvas_blend(&c, &g_menu_img, rc.top, rc.bottom, 0xE8C878);
    memset(c.bits, 0, (size_t)w * h * 4);

    SelectObject(c.dc, font);

    for (int i = 0; i < IT_COUNT; i++)
    {
        WCHAR label[64], value[64];
        poqhd_menu_label(i, label, value, 64);

        RECT lr = { pad, pad + row * (2 + i), w / 2, pad + row * (3 + i) };
        int arrow = max(7, font_px * 3 / 5);
        RECT vr = { w * 2 / 5 + arrow * 2, lr.top, w - pad, lr.bottom };

        DrawTextW(c.dc, label, -1, &lr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        poqhd_canvas_blend(&c, &g_menu_img, lr.top, lr.bottom, i == g_sel ? 0xFFFFFF : 0xC8C8C8);
        memset(c.bits + lr.top * w, 0, (size_t)w * row * 4);

        DrawTextW(c.dc, value, -1, &vr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        poqhd_canvas_blend(&c, &g_menu_img, vr.top, vr.bottom, i == g_sel ? 0xF0D070 : 0xA0B4C8);

        /* the selected setting: arrows either side of its value, it is changed with Left / Right */
        if (i == g_sel)
        {
            SIZE ext = { 0, 0 };
            GetTextExtentPoint32W(c.dc, value, (int)wcslen(value), &ext);

            int cy = vr.top + ext.cy / 2;
            poqhd_menu_arrow(&g_menu_img, vr.left - arrow - arrow / 3, cy, arrow, -1, 0xF0D070);
            poqhd_menu_arrow(&g_menu_img, vr.left + ext.cx + arrow + arrow / 3, cy, arrow, 1, 0xF0D070);
        }
        memset(c.bits + lr.top * w, 0, (size_t)w * row * 4);
    }

    SelectObject(c.dc, small);

    rc.top = pad + row * (IT_COUNT + 2) + row / 4;
    rc.bottom = h - pad / 2;
    DrawTextW(c.dc, L"↑↓ 选择　←→ / 回车 修改　Esc / F11 关闭　Alt+回车 窗口　PrtSc 截图", -1, &rc,
        DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    poqhd_canvas_blend(&c, &g_menu_img, rc.top, rc.bottom, 0x909090);

    SelectObject(c.dc, old_font);
    DeleteObject(font);
    DeleteObject(title);
    DeleteObject(small);
    poqhd_canvas_end(&c);

    g_menu_img.serial++;
}

/* the overlay at display scale (render height / 1080), NULL when closed */
POQHD_IMAGE* poqhd_menu_image(float scale)
{
    if (!g_open)
        return NULL;

    poqhd_menu_lock();

    if (g_dirty || g_menu_img.scale != scale)
    {
        g_menu_img.scale = scale;
        poqhd_menu_draw(scale);
        g_dirty = FALSE;
    }

    poqhd_menu_unlock();
    return g_menu_img.pixels ? &g_menu_img : NULL;
}

/* called once per presented frame; game_frame = the game delivered a new frame */
POQHD_IMAGE* poqhd_fps_image(BOOL game_frame, float scale)
{
    if (game_frame)
        g_fps_frames++;

    DWORD now = GetTickCount();

    if (now - g_fps_tick >= 1000)
    {
        int fps = (int)(g_fps_frames * 1000 / (now - g_fps_tick ? now - g_fps_tick : 1));

        g_fps_tick = now;
        g_fps_frames = 0;

        if (g_poqhd.fps && (fps != g_fps_shown || g_fps_img.scale != scale))
        {
            int font_px = (int)(22 * scale);
            int w = font_px * 5, h = (int)(font_px * 1.5f);
            TEXTCANVAS c;

            g_fps_shown = fps;
            g_fps_img.scale = scale;

            if (poqhd_image_alloc(&g_fps_img, w, h) && poqhd_canvas_begin(&c, w, h))
            {
                for (int i = 0; i < w * h; i++)
                    g_fps_img.pixels[i] = 0xA0000000;

                HFONT font = poqhd_font(font_px, FW_BOLD);
                HGDIOBJ old_font = SelectObject(c.dc, font);
                WCHAR text[16];
                RECT rc = { 0, 0, w, h };

                _snwprintf(text, 16, L"%d fps", fps);
                DrawTextW(c.dc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                poqhd_canvas_blend(&c, &g_fps_img, 0, h, 0x80FF80);

                SelectObject(c.dc, old_font);
                DeleteObject(font);
                poqhd_canvas_end(&c);
                g_fps_img.serial++;
            }
        }
    }

    return g_poqhd.fps && g_fps_img.pixels ? &g_fps_img : NULL;
}
