#include "game/settings.hpp"

#include "base/config.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/menus.hpp"
#include "game/resolution.hpp"
#include "sound/sound.hpp"
#include "window/window.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <ranges>
#include <span>
#include <utility>

namespace settings
{

namespace
{

using resolution::Aspect;

/* ---- what is set ---- */

/* what can only be one of two: a check box */
struct Toggle
{
    const char* label;
    const wchar_t* key;
    std::atomic<bool> Config::*setting;
    void (*changed)() = nullptr;        /* it is to apply at once and nobody looks at it meanwhile */
};

constexpr Toggle toggles[] = {
    { "高清雨雪", L"weather_hd", &Config::weather_hd },
    { "特效发光", L"effect_glow", &Config::effect_glow },
    { "音乐无缝循环", L"music_loop", &Config::music_loop },
    { "显示帧率", L"fps", &Config::fps },
    { "耳机3D音效", L"hrtf", &Config::hrtf, sound::hrtf_apply },
    { "跳过片头", L"skip_intro", &Config::skip_intro },
    { "高清文字", L"hdtext", &Config::hdtext },
};

/* what the panel shows, the settings' when it opens */
struct Shown
{
    bool windowed;
    Filter filter;
    Pacing pacing;
    resolution::Choice picture;
    std::array<int, std::size(toggles)> toggles;        /* (ints: the game's data exchange) */
};

Shown g_shown;

Shown settings_of(const Config& c, const resolution::Choice& picture)
{
    Shown s = { c.windowed, c.filter, c.pacing, picture, {} };

    std::ranges::transform(toggles, s.toggles.begin(), [&](const Toggle& t) { return (c.*t.setting).load(); });
    return s;
}

/* 确定 */
void apply()
{
    const Shown before = settings_of(g_config, resolution::chosen());
    const Shown& now = g_shown;

    if (now.filter != before.filter)
    {
        g_config.filter = now.filter;
        ini_write(L"filter", static_cast<int>(now.filter));
    }

    if (now.pacing != before.pacing)
    {
        g_config.pacing = now.pacing;
        ini_write(L"frame_pacing", static_cast<int>(now.pacing));
    }

    for (size_t i = 0; i < std::size(toggles); i++)
    {
        if (now.toggles[i] == before.toggles[i])
            continue;

        g_config.*toggles[i].setting = now.toggles[i] != 0;
        ini_write(toggles[i].key, now.toggles[i]);

        if (toggles[i].changed)
            toggles[i].changed();
    }

    if (now.windowed != before.windowed)
        window::set_windowed(now.windowed);

    /* (the pacing may ask for another refresh rate of the display) */
    window::fit_display();

    if (resolution::choose(now.picture))
        menus::remake_picture();

    log_line("settings: applied from the game's panel");
}

/* ---- the choosers ---- */

/* one step on among n, around at the ends */
int around(int value, int step, int n)
{
    return (value + step + n) % n;
}

template <class E> E around(E value, int step)
{
    return static_cast<E>(around(static_cast<int>(value), step, static_cast<int>(E::count)));
}

/* one step on in a list in order; a value that is not in it (set by hand) goes to the next larger one */
int step_in(std::span<const int> list, int value, int step)
{
    const auto next = std::ranges::lower_bound(list, value);

    if (next == list.end())
        return list.back();

    if (*next != value)
        return *next;

    return list[around(static_cast<int>(next - list.begin()), step, static_cast<int>(list.size()))];
}

/* the heights for a shape: automatic, and those whose picture the monitor holds */
std::span<const int> heights_for(Aspect aspect)
{
    static constexpr int all[] = { 0, 720, 900, 1080, 1200, 1440, 1600, 2160 };
    const Size display = resolution::display_size();
    const auto end = std::ranges::find_if(all, [=](int h) { return h > display.h || resolution::width_for(aspect, h) > display.w; });

    return { all, end };
}

void step_height(int step)
{
    resolution::Choice& p = g_shown.picture;

    /* from a size by hand to the common ones */
    if (p.aspect == Aspect::custom)
        p.aspect = Aspect::display;

    p.height = step_in(heights_for(p.aspect), p.height, step);
}

std::wstring height_text()
{
    const resolution::Choice& p = g_shown.picture;
    const Size size = resolution::size_of(p);

    return std::format(L"{}{}×{}", p.height ? L"" : L"自动 ", size.w, size.h);
}

void step_aspect(int step)
{
    resolution::Choice& p = g_shown.picture;

    p.aspect = p.aspect == Aspect::custom ? Aspect::display : around(p.aspect, step);
    p.height = std::min(p.height, heights_for(p.aspect).back());
}

std::wstring aspect_text()
{
    switch (g_shown.picture.aspect)
    {
    case Aspect::wide:
        return L"16:9";
    case Aspect::wide_10:
        return L"16:10";
    case Aspect::display:
        break;
    default:
        return L"自定义";
    }

    /* the common shape nearest the monitor's */
    static constexpr std::pair<float, const wchar_t*> shapes[] = {
        { 4 / 3.0f, L"4:3" }, { 16 / 10.0f, L"16:10" }, { 16 / 9.0f, L"16:9" }, { 21 / 9.0f, L"21:9" }, { 32 / 9.0f, L"32:9" },
    };
    const float shape = resolution::display_aspect();
    const auto nearest = std::ranges::min_element(shapes, {}, [=](const auto& s) { return std::abs(s.first - shape); });

    return std::format(L"自动 {}", nearest->second);
}

void step_ui_size(int step)
{
    static constexpr int sizes[] = { 60, 70, 80, 90, 100, 110, 120, 130, 140, 150 };

    g_shown.picture.ui_size = step_in(sizes, g_shown.picture.ui_size, step);
}

template <class E> std::wstring name_of(E value, const wchar_t* const (&names)[static_cast<int>(E::count)])
{
    return names[static_cast<int>(value)];
}

struct Chooser
{
    const char* label;
    void (*step)(int step);
    std::wstring (*text)();
};

constexpr Chooser choosers[] = {
    { "显示方式", [](int) { g_shown.windowed = !g_shown.windowed; },
        [] { return std::wstring(g_shown.windowed ? L"窗口" : L"无边框全屏"); } },
    { "画面比例", step_aspect, aspect_text },
    { "界面大小", step_ui_size,
        [] { return std::format(L"{}%", g_shown.picture.ui_size); } },
    { "画面放大", [](int step) { g_shown.filter = around(g_shown.filter, step); },
        [] { return name_of(g_shown.filter, { L"最近邻", L"双线性", L"双三次", L"Lanczos" }); } },
    { "帧同步", [](int step) { g_shown.pacing = around(g_shown.pacing, step); },
        [] { return name_of(g_shown.pacing, { L"标准", L"可变刷新率", L"锁定刷新率" }); } },
};

static_assert(std::size(choosers) == panel::choice_count && std::size(toggles) == panel::toggle_count,
    "the panel's picture has a box for each");

/* ---- the game's panel ---- */

/* its class, and what it uses */
constexpr DWORD panel_vtable = 0x1FA10C;
constexpr DWORD panel_map = 0x1FA0B0;           /* its message map */
constexpr DWORD panel_get_map = 0x147450;       /* its GetMessageMap: mov eax, its map; ret */
constexpr int slot_get_map = 51;
constexpr int slot_exchange = 34;               /* DoDataExchange */
constexpr int slot_init = 55;                   /* OnInitDialog */
constexpr int slot_set_text = 5;                /* a control's */

using GetItem = void* __thiscall(void* dialog, int id);
using SetState = void __thiscall(void* control, int state);
using GetState = int __thiscall(void* control);

GetItem* const get_item = exe_function<GetItem>(0x180F80);
SetState* const set_state = exe_function<SetState>(0x8A30);         /* a check box: checked */
GetState* const get_state = exe_function<GetState>(0x5376);
SetState* const make_check_box = exe_function<SetState>(0x3DF5);    /* a button a check box (1), as the panel does for its own */
auto* const exchange_check = exe_function<void __cdecl(void* exchange, int id, int* value)>(0x184260);

/* the game's 分辨率 chooser */
constexpr int id_resolution = 433, id_resolution_previous = 445, id_resolution_next = 446;
constexpr int id_defaults = 448;

/* ours */
constexpr int id_chooser(int i) { return 9000 + 3 * i; }           /* the value, then ◀, ▶ */
constexpr int id_toggle(int i) { return 9100 + i; }
constexpr int id_label(int i) { return 9200 + i; }

using panel::toggle_count;

/*
 * The label of a check box is a button too: clicking it is clicking the box.
 * The game's own labels are in the panel's picture: a button without text
 * lies over each (x, y: the game's box).
 */
struct GameLabel
{
    int box, x, y, w;
};

constexpr GameLabel game_labels[] = {
    { 431, 71, 32, 84 },        /* 透明效果 */
    { 437, 59, 261, 84 },       /* 血腥开关 */
    { 438, 59, 294, 84 },       /* 自动存盘 */
    { 439, 223, 254, 84 },      /* 发现敌人 */
    { 440, 403, 254, 84 },      /* 发现陷井 */
    { 441, 223, 283, 104 },     /* 目标被摧毁 */
    { 442, 403, 283, 104 },     /* 生命值过低 */
};

constexpr int label_count = toggle_count + std::size(game_labels);

/* the box of label i */
constexpr int box_of(int i)
{
    return i < toggle_count ? id_toggle(i) : game_labels[i - toggle_count].box;
}

void set_text(void* dialog, int id, const std::wstring& text)
{
    if (void* control = get_item(dialog, id))
        call_virtual(control, slot_set_text, encode(text, code_page_gbk).c_str());
}

/* the choosers' values */
void show(void* dialog)
{
    for (int i = 0; i < panel::choice_count; i++)
        set_text(dialog, id_chooser(i), choosers[i].text());

    set_text(dialog, id_resolution, height_text());
}

/* the check boxes as shown */
void check(void* dialog)
{
    for (int i = 0; i < toggle_count; i++)
        if (void* box = get_item(dialog, id_toggle(i)))
            set_state(box, g_shown.toggles[i]);
}

/* ---- its messages ---- */

using Handler = void __thiscall(void* dialog);

struct Message
{
    DWORD message, code, id, last_id, signature;
    Handler* handler;
};

struct MessageMap
{
    const MessageMap* base;
    const Message* messages;
};

constexpr Message clicked(int id, Handler* handler)
{
    const DWORD n = id;

    return { 0x101, 0x200, n, n, 1, handler };
}

Handler* g_game_defaults;

void __thiscall defaults(void* dialog)
{
    if (g_game_defaults)
        g_game_defaults(dialog);

    g_shown = settings_of(Config(), {});
    check(dialog);
    show(dialog);
}

template <void (*Step)(int), int Direction> void __thiscall step(void* dialog)
{
    Step(Direction);
    show(dialog);
}

template <int I> void __thiscall label(void* dialog)
{
    if (void* box = get_item(dialog, box_of(I)))
        set_state(box, !get_state(box));
}

/* a chooser's ◀ and ▶; its value: the next one, as 光影效果's does */
template <void (*Step)(int)> constexpr std::array<Message, 3> chooser(int value, int previous, int next)
{
    return { clicked(previous, step<Step, -1>), clicked(next, step<Step, 1>), clicked(value, step<Step, 1>) };
}

const auto messages = []<int... Chooser, int... Label>(std::integer_sequence<int, Chooser...>, std::integer_sequence<int, Label...>) {
    std::array<std::array<Message, 3>, sizeof...(Chooser) + 1> all = {
        chooser<choosers[Chooser].step>(id_chooser(Chooser), id_chooser(Chooser) + 1, id_chooser(Chooser) + 2)...,
        chooser<step_height>(id_resolution, id_resolution_previous, id_resolution_next),
    };
    std::array<Message, all.size() * 3 + sizeof...(Label) + 2> list = {};
    auto end = std::ranges::copy(all | std::views::join, list.begin()).out;

    end = std::ranges::copy(std::array{ clicked(id_label(Label), label<Label>)... }, end).out;
    *end = clicked(id_defaults, defaults);

    /* (the last stays empty: the end) */
    return list;
}(std::make_integer_sequence<int, panel::choice_count>(), std::make_integer_sequence<int, label_count>());

const MessageMap& g_game_map = at<MessageMap>(exe, panel_map);
const MessageMap g_map = { &g_game_map, messages.data() };

/* ---- its methods; laid out as the game's (menus::laid_out), it is without our controls ---- */

using Exchange = void __thiscall(void* dialog, void* exchange);
using Init = int __thiscall(void* dialog);
using GetMap = const MessageMap* __thiscall(void* dialog);

Exchange* g_exchange;
Init* g_init;

void __thiscall exchange(void* dialog, void* data)
{
    g_exchange(dialog, data);

    if (!menus::laid_out())
        return;

    const bool from_panel = at<int>(data, 4) != 0;

    if (!from_panel)
        g_shown = settings_of(g_config, resolution::chosen());

    for (int i = 0; i < toggle_count; i++)
        exchange_check(data, id_toggle(i), &g_shown.toggles[i]);

    if (from_panel)
        apply();
}

int __thiscall init_dialog(void* dialog)
{
    const int result = g_init(dialog);

    if (!menus::laid_out())
        return result;

    for (int i = 0; i < toggle_count; i++)
        if (void* box = get_item(dialog, id_toggle(i)))
            make_check_box(box, 1);

    check(dialog);
    show(dialog);
    return result;
}

const MessageMap* __thiscall get_map(void*)
{
    return menus::laid_out() ? &g_map : &g_game_map;
}

}

/* ---- its controls ---- */

/*
 * 分辨率 shows the game's three sizes as pictures, one for each state: it
 * becomes a text value like 光影效果's, for PoqHD's sizes. Its state stays as
 * it was, so the game changes nothing on 确定.
 */
std::optional<std::string_view> replacement(std::string_view name)
{
    if (name == "m_pResolution")
        return "m_pResolution=2,134,140,125,18,58740761,433,,4451,0,0,0,0,0,分辨率,宋体,1,0,0";

    return std::nullopt;
}

std::vector<std::string> controls()
{
    using namespace panel;

    std::vector<std::string> lines = {
        std::format("m_pPoqTitle=10,34,{},500,14,25166105,0,,0,0,0,0,0,0,画 面 与 增 强,宋体,1,dfe1d0,0", title_y)
    };

    for (int i = 0; i < choice_count; i++)
    {
        const int row = i / choice_cols, first = row * choice_cols, in_row = std::min(choice_cols, choice_count - first);
        const int x = choice_x + (i - first) * choice_dx + (choice_cols - in_row) * choice_dx / 2, y = choice_y + row * choice_dy;
        const int box_x = x + box_dx, box_y = y + box_dy, id = id_chooser(i);

        lines.push_back(std::format("m_pPoqLabel{}=10,{},{},140,16,25166105,0,,0,0,0,0,0,0,{},宋体,1,dfe1d0,0", i, x + 14, y, choosers[i].label));
        lines.push_back(std::format("m_pPoqPrev{}=2,{},{},0,0,9,{},,4426,0,0,0,0,0,Control,宋体,0,0,0", i, box_x - 9, box_y + 10, id + 1));
        lines.push_back(std::format("m_pPoqValue{}=2,{},{},125,18,58740761,{},,4451,0,0,0,0,0,Control,宋体,1,0,0", i, box_x + 19, box_y + 7, id));
        lines.push_back(std::format("m_pPoqNext{}=2,{},{},0,0,9,{},,4430,0,0,0,0,0,Control,宋体,0,0,0", i, box_x + 165, box_y + 9, id + 2));
    }

    for (int i = 0; i < toggle_count; i++)
    {
        const int x = toggle_x + i % toggle_cols * toggle_dx, y = toggle_y + i / toggle_cols * toggle_dy;

        lines.push_back(std::format("m_pPoqCheck{}=2,{},{},0,0,4105,{},,4440,0,0,0,0,0,Control,宋体,0,0,0", i, x + 2, y + 3, id_toggle(i)));
        lines.push_back(std::format("m_pPoqCheckLabel{}=2,{},{},96,18,25182233,{},,4451,0,0,0,0,0,{},宋体,1,dfe1d0,0", i, x + 26, y + 2,
            id_label(i), toggles[i].label));
    }

    for (int i = toggle_count; i < label_count; i++)
    {
        const GameLabel& l = game_labels[i - toggle_count];

        lines.push_back(std::format("m_pPoqGameLabel{}=2,{},{},{},20,25182233,{},,4451,0,0,0,0,0,,宋体,1,0,0", i, l.x + 24, l.y + 1, l.w, id_label(i)));
    }

    return lines;
}

void init()
{
    void** vtable = &at<void*>(exe, panel_vtable);
    const BYTE* game_get_map = exe + panel_get_map;

    if (patch::jump_target(static_cast<BYTE*>(vtable[slot_get_map])) != game_get_map || game_get_map[0] != 0xB8 ||
        at<const MessageMap*>(game_get_map, 1) != &g_game_map)
    {
        log_line("settings: the game's settings panel is not as expected, PoqHD's settings not added");
        return;
    }

    for (const Message* m = g_game_map.messages; m->message; m++)
        if (m->id == id_defaults)
            g_game_defaults = m->handler;

    g_exchange = patch::pointer(&vtable[slot_exchange], exchange);
    g_init = patch::pointer(&vtable[slot_init], init_dialog);
    patch::pointer(&vtable[slot_get_map], get_map);
}

}
