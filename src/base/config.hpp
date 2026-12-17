/*
 * PoqHD's settings: ddraw.ini's [PoqHD], as read at the start, and as changed
 * in the game's settings panel since (src/game/settings.cpp). What the panel
 * changes while the render thread and the sound read it is atomic. The values
 * here are the defaults. The in-game picture's size: src/game/resolution.hpp.
 */
#pragma once

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <string>

/* the picture's upscaling (gpu.hlsl) */
enum class Filter : int { nearest, linear, cubic, lanczos, count };

/* the in-game picture's shape */
enum class Aspect : int
{
    custom = -1,    /* width and height as written in ddraw.ini */
    display,        /* the monitor's */
    wide,           /* 16:9 */
    wide_10,        /* 16:10 */
    count,
};

enum class Pacing : int { standard, variable, locked, count };     /* locked: the game's clock to the display's */

struct Config
{
    std::filesystem::path game;         /* the game's folder */
    std::filesystem::path ini;
    std::filesystem::path screenshots;
    int screenshot_key = VK_SNAPSHOT;

    std::atomic<Filter> filter = Filter::lanczos;
    bool vsync = false;
    std::atomic<Pacing> pacing = Pacing::standard;

    bool windowed = false;                      /* a normal resizable window; else borderless full screen */
    RECT window = { CW_USEDEFAULT, CW_USEDEFAULT, 0, 0 };   /* its place (left, top) and client size (right, bottom) */
    bool window_maximized = false;

    std::atomic<bool> hdtext = true;            /* the game's text drawn from a font, else its bitmap font */
    std::wstring text_font = L"Microsoft YaHei";
    float text_scale = 1;                       /* relative to the bitmap font's cell */
    int text_weight = FW_NORMAL;
    bool hdart = true;                          /* the redrawn pictures (PoqHD\hdart) */
    std::atomic<bool> deband = true;            /* dark gradients smoothed */
    std::atomic<bool> weather_hd = true;        /* rain and snow drawn at the display's resolution */
    std::atomic<bool> effect_glow = true;       /* 50% translucent effects blended by brightness */
    std::atomic<bool> fps = false;              /* the frame rate shown */

    std::atomic<bool> hrtf = false;             /* headphone 3D sound */
    std::atomic<bool> music_loop = true;        /* without a pause, else the original's replay after one */

    std::atomic<bool> skip_intro = false;
    bool video_mp4 = true;                      /* movie_hd\*.mp4 in place of the game's videos */
};

extern Config g_config;

/* where the game is */
void config_locate();

void config_load();

int ini_int(const wchar_t* key, int otherwise);
void ini_write(const wchar_t* key, int value);
