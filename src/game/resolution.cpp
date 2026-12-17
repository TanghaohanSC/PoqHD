#include "game/resolution.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"

#include <algorithm>
#include <array>

namespace resolution
{

namespace
{

/*
 * The mode switch is in POQ.exe twice (0x48D20 the first mode, 0x4A7A0 a mode
 * change). Each case stores its size in the object ebx points to:
 *   mov dword ptr [ebx+228h], width
 *   mov dword ptr [ebx+22Ch], height
 */
constexpr DWORD offset_width = 0x228;
constexpr DWORD offset_height = 0x22C;
constexpr DWORD offset_depth = 0x230;

struct Case
{
    DWORD width_store, height_store;
    Size original;
};

/* a game (显示模式 + 6): full screen and windowed */
constexpr Case game_cases[] = {
    { 0x48E8C, 0x48E96, { 1920, 1080 } },
    { 0x4A8CA, 0x4A8D4, { 1920, 1080 } },
    { 0x48E76, 0x48E80, { 1705, 960 } },
    { 0x4A8B4, 0x4A8BE, { 1705, 960 } },
};

/* the default: the menus */
constexpr Case menu_cases[] = {
    { 0x48EAC, 0x48EA2, { 800, 600 } },
    { 0x4A8EA, 0x4A8E0, { 800, 600 } },
};

/*
 * After it, a 16 bit depth:
 *   mov dword ptr [ebx+230h], 10h
 * and the modes Direct3D 9 lists walked through, each not larger one's size
 * and depth taken:
 *   mov [ebx+228h], reg
 *   mov eax, [reg+reg+1Dh]
 *   mov [ebx+22Ch], eax
 *   mov eax, [reg+reg+21h]
 *   mov [ebx+230h], eax
 * so that the game ran only at sizes the monitor's driver happens to list (no
 * 1920x1200 on a 16:9 screen). Any size can be shown here: the size stays the
 * one the game asked for, the depth 32 bit.
 */
constexpr DWORD depth_stores[] = { 0x48EB6, 0x4A8F4 };
constexpr DWORD listed_stores[] = { 0x49032, 0x4AA61 };

/*
 * The view of the world, made again for a new mode (0x5F028, 0x60A20), takes
 * the screen's size but at four widths, whose height it has from a table: 720
 * at 1280, whatever the screen's is.
 *   cmp eax, 400h; jg ...        ->  jmp to: push [the height]; push eax
 */
constexpr DWORD view_heights[] = { 0x5F02D, 0x60A28 };
constexpr std::array<BYTE, 7> height_table = { 0x3D, 0x00, 0x04, 0x00, 0x00, 0x7F, 0x30 };
constexpr std::array<BYTE, 2> height_as_is = { 0xEB, 0x43 };

/* mov dword ptr [ebx+offset], value */
struct [[gnu::packed]] Store
{
    BYTE op = 0xC7, operand = 0x83;
    DWORD offset;
    DWORD value;

    bool operator==(const Store&) const = default;
};

struct [[gnu::packed]] ListedStores
{
    Store depth;
    BYTE nops[16];
};

bool holds(const Case& c)
{
    return at<Store>(exe, c.width_store) == Store{ .offset = offset_width, .value = static_cast<DWORD>(c.original.w) } &&
        at<Store>(exe, c.height_store) == Store{ .offset = offset_height, .value = static_cast<DWORD>(c.original.h) };
}

void set(const Case& c, Size size)
{
    patch::write_value(exe + c.width_store, Store{ .offset = offset_width, .value = static_cast<DWORD>(size.w) });
    patch::write_value(exe + c.height_store, Store{ .offset = offset_height, .value = static_cast<DWORD>(size.h) });
}

bool as_expected()
{
    return std::ranges::all_of(game_cases, holds) && std::ranges::all_of(menu_cases, holds) &&
        std::ranges::all_of(view_heights, [](DWORD rva) { return at<decltype(height_table)>(exe, rva) == height_table; }) &&
        std::ranges::all_of(depth_stores, [](DWORD rva) { return at<Store>(exe, rva) == Store{ .offset = offset_depth, .value = 16 }; }) &&
        std::ranges::all_of(listed_stores, [](DWORD rva) {
            const BYTE* code = exe + rva;

            return code[0] == 0x89 && at<DWORD>(code, 2) == offset_width && at<DWORD>(code, 12) == offset_height &&
                at<DWORD>(code, 22) == offset_depth;
        });
}

float shape_of(Aspect aspect)
{
    return aspect == Aspect::wide_10 ? 16 / 10.0f : aspect == Aspect::wide ? 16 / 9.0f : display_aspect();
}

/* too large a size (written by hand) keeps its shape */
Size limited(Size size)
{
    const float k = std::min({ 1.0f, static_cast<float>(max_size.w) / size.w, static_cast<float>(max_size.h) / size.h });

    return k < 1 ? Size{ static_cast<int>(size.w * k) & ~7, static_cast<int>(size.h * k) & ~1 } : size;
}

/*
 * The size for a shape where none is set: 1080 high (1200 for shapes narrower
 * than 16:9), not higher than the screen. Screens of one shape show the same
 * part of the world; text, light, weather and the UI are drawn at the
 * screen's resolution all the same.
 */
Size automatic(Aspect aspect)
{
    const Size display = display_size();
    const int height = std::min(display.h, shape_of(aspect) < 1.7f ? 1200 : 1080);

    /* a smaller screen: its own size */
    return { aspect == Aspect::display && height == display.h ? display.w : width_for(aspect, height), height };
}

bool g_patched;
Size g_custom;          /* written by hand */
Choice g_choice;
Picture g_in_game, g_next;

void take_next()
{
    g_in_game = g_next;
    log_line("resolution: in game {}x{}, UI {}% ({:.2f}x the world)", g_in_game.size.w, g_in_game.size.h, g_in_game.ui_size, g_in_game.ui_scale);
}

/* the picture as chosen, from the next time the game sets its mode */
void set_next()
{
    const Size size = size_of(g_choice);

    g_next = { size, g_choice.ui_size, ui_scale(g_choice.ui_size, size.h) };

    if (g_patched)
        for (const Case& c : game_cases)
            set(c, size);
}

}

Size display_size()
{
    MONITORINFO monitor = { .cbSize = sizeof(monitor) };

    if (!GetMonitorInfoW(MonitorFromPoint({}, MONITOR_DEFAULTTOPRIMARY), &monitor))
        return { 1920, 1080 };

    const RECT& r = monitor.rcMonitor;

    return { r.right - r.left, r.bottom - r.top };
}

float display_aspect()
{
    const Size d = display_size();

    return static_cast<float>(d.w) / d.h;
}

int width_for(Aspect aspect, int height)
{
    return static_cast<int>(height * shape_of(aspect) + 4) / 8 * 8;
}

Size size_of(const Choice& c)
{
    if (c.aspect == Aspect::custom)
        return limited(g_custom);

    return limited(c.height > 0 ? Size{ width_for(c.aspect, c.height), c.height } : automatic(c.aspect));
}

float ui_scale(int percent, int height)
{
    return std::clamp(percent / 100.0f * height / 720.0f, 1.0f, 6.0f);
}

const Picture& in_game()
{
    return g_in_game;
}

const Choice& chosen()
{
    return g_choice;
}

bool choose(const Choice& choice)
{
    if (choice == g_choice)
        return false;

    g_choice = choice;

    /* a size by hand stays as written */
    if (choice.aspect != Aspect::custom)
    {
        ini_write(L"aspect", static_cast<int>(choice.aspect));
        ini_write(L"height", choice.height);
    }

    ini_write(L"ui_size", choice.ui_size);
    set_next();
    log_line("resolution: {}x{}, UI {}% chosen", g_next.size.w, g_next.size.h, g_next.ui_size);
    return true;
}

void mode_set(Size size)
{
    if (size == g_next.size && (size != g_in_game.size || g_next.ui_size != g_in_game.ui_size))
        take_next();
}

bool init()
{
    const int aspect = ini_int(L"aspect", 0);

    g_custom = { ini_int(L"width", 0), ini_int(L"height", 0) };
    g_choice.height = std::max(g_custom.h, 0);
    g_choice.ui_size = std::clamp(ini_int(L"ui_size", g_choice.ui_size), 50, 200);

    /* custom only with both sizes given, an unknown one the display's */
    if (aspect == static_cast<int>(Aspect::custom) ? g_custom.w > 0 && g_custom.h > 0 : aspect > 0 && aspect < static_cast<int>(Aspect::count))
        g_choice.aspect = static_cast<Aspect>(aspect);

    g_patched = as_expected();
    set_next();
    take_next();

    if (!g_patched)
    {
        log_line("resolution: POQ.exe's mode switch is not as expected, its sizes left as they are");
        return false;
    }

    for (const Case& c : menu_cases)
        set(c, menu_size);

    const Store depth = { .offset = offset_depth, .value = 32 };
    ListedStores listed = { .depth = depth };

    std::ranges::fill(listed.nops, 0x90);

    for (DWORD rva : depth_stores)
        patch::write_value(exe + rva, depth);

    for (DWORD rva : listed_stores)
        patch::write_value(exe + rva, listed);

    for (DWORD rva : view_heights)
        patch::write(exe + rva, height_as_is);

    return true;
}

}
