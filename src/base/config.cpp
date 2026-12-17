#include "base/config.hpp"

#include "base/text.hpp"

#include <charconv>
#include <iterator>

Config g_config;

namespace
{

constexpr wchar_t section[] = L"PoqHD";

/* a value as text (the file is UTF-8) */
std::wstring ini_text(const wchar_t* key, const wchar_t* otherwise)
{
    wchar_t text[MAX_PATH];
    const DWORD n = GetPrivateProfileStringW(section, key, otherwise, text, std::size(text), g_config.ini.c_str());

    /* Windows took the file's bytes for the system's code page */
    return decode(encode({ text, n }, CP_ACP), CP_UTF8);
}

}

int ini_int(const wchar_t* key, int otherwise)
{
    return static_cast<int>(GetPrivateProfileIntW(section, key, otherwise, g_config.ini.c_str()));
}

void ini_write(const wchar_t* key, int value)
{
    WritePrivateProfileStringW(section, key, std::to_wstring(value).c_str(), g_config.ini.c_str());
}

namespace
{

/* a setting read; not there, or not a value it can have: it stays the default */

void read(const wchar_t* key, int& value)
{
    value = ini_int(key, value);
}

void read(const wchar_t* key, LONG& value)
{
    value = ini_int(key, value);
}

void read(const wchar_t* key, bool& value)
{
    value = ini_int(key, value) != 0;
}

void read(const wchar_t* key, std::atomic<bool>& value)
{
    value = ini_int(key, value) != 0;
}

void read(const wchar_t* key, std::wstring& value)
{
    value = ini_text(key, value.c_str());
}

void read(const wchar_t* key, float& value, float least, float most)
{
    const std::string text = utf8(ini_text(key, L""));
    float read;

    if (std::from_chars(text.data(), text.data() + text.size(), read).ec == std::errc() && read >= least && read <= most)
        value = read;
}

/* a choice by number; its last is count */
template <class E> void read(const wchar_t* key, std::atomic<E>& value)
{
    const int read = ini_int(key, static_cast<int>(value.load()));

    if (read >= 0 && read < static_cast<int>(E::count))
        value = static_cast<E>(read);
}

}

void config_locate()
{
    wchar_t module[MAX_PATH];

    g_config.game = std::filesystem::path({ module, GetModuleFileNameW(nullptr, module, std::size(module)) }).parent_path();
    g_config.ini = g_config.game / L"ddraw.ini";
}

void config_load()
{
    Config& c = g_config;

    c.screenshots = c.game / ini_text(L"screenshot_dir", L"Screenshots");
    read(L"screenshot_key", c.screenshot_key);

    read(L"filter", c.filter);
    read(L"vsync", c.vsync);
    read(L"frame_pacing", c.pacing);

    read(L"window_mode", c.windowed);
    read(L"window_x", c.window.left);
    read(L"window_y", c.window.top);
    read(L"window_width", c.window.right);
    read(L"window_height", c.window.bottom);
    read(L"window_maximized", c.window_maximized);

    read(L"hdtext", c.hdtext);
    read(L"text_font", c.text_font);
    read(L"text_scale", c.text_scale, 0.5f, 2.0f);
    read(L"text_weight", c.text_weight);
    read(L"hdart", c.hdart);
    read(L"deband", c.deband);
    read(L"weather_hd", c.weather_hd);
    read(L"effect_glow", c.effect_glow);
    read(L"fps", c.fps);

    read(L"hrtf", c.hrtf);
    read(L"music_loop", c.music_loop);

    read(L"skip_intro", c.skip_intro);
    read(L"video_mp4", c.video_mp4);
}