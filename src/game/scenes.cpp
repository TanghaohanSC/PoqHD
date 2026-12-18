#include "game/scenes.hpp"

#include "base/log.hpp"
#include "base/text.hpp"

#include <algorithm>
#include <format>
#include <ranges>
#include <utility>
#include <vector>

namespace scenes
{

namespace
{

/*
 * A scene's characters (.ONT): after the counts, one after another, each from
 * its iType line on: 模板ID (the model), 地图坐标X / Y (the cell), ...,
 * 事件ID. A character of the story is not made by this file: a script adds
 * it under a name, and the game puts it where the file has a character of
 * that 事件ID, not yet taken; without one, nowhere (it is not made). Texts
 * are GBK; the fixes' are written in UTF-8 here.
 */
class Characters
{
public:
    Characters(std::string_view name, std::string_view text) : name(name), lines(std::from_range, text | std::views::split(std::string_view("\r\n")) | std::views::transform([](auto line) { return std::string(std::string_view(line)); }))
    {
    }

    std::string text() const
    {
        return lines | std::views::join_with(std::string_view("\r\n")) | std::ranges::to<std::string>();
    }

    /* the character of a model in a cell: the name a script adds it under */
    void call(int model, int x, int y, std::string_view from, std::string_view to)
    {
        if (const auto character = find(model, x, y, from))
            *character->called = called_line(to);
    }

    /* the character of a model in a cell, added under a name: its model */
    void model(int from, int x, int y, std::string_view called, int to)
    {
        if (const auto character = find(from, x, y, called))
            *character->model = model_line(to);
    }

    int fixes = 0;

private:
    /* a character's lines */
    struct Character
    {
        std::string* model;
        std::string* called;
    };

    static std::string model_line(int model)
    {
        return gbk_of(std::format("模板ID={}", model));
    }

    static std::string called_line(std::string_view called)
    {
        return gbk_of(std::format("事件ID={}", called));
    }

    /* the character of a model in a cell, added under a name, to fix; none: the file is not as expected there */
    std::optional<Character> find(int model, int x, int y, std::string_view called)
    {
        const std::string head[] = { model_line(model), gbk_of(std::format("地图坐标X={}", x)), gbk_of(std::format("地图坐标Y={}", y)) };
        const std::string start = "iType=", name_line = called_line(called);
        const auto found = std::ranges::search(lines, head);
        const auto end = std::ranges::find_if(found.end(), lines.end(), [&](const std::string& line) { return line.starts_with(start); });
        const auto line = found.empty() ? end : std::ranges::find(found.end(), end, name_line);

        if (line == end)
        {
            log_line("scenes: {} is not as expected at {} ({}, {}), left as it is", name, model, x, y);
            return std::nullopt;
        }

        ++fixes;
        return Character{ &*found.begin(), &*line };
    }

    std::string_view name;
    std::vector<std::string> lines;
};

/*
 * 衡山村's cave behind the hill. Its script adds two pits (地牢, as dilao)
 * and seven rains of burning arrows (火箭雨, as huojianyu); the file has six
 * huojianyu, and by the cave's mouth two pits' models (1501) and an arrow
 * rain's (1504) under the name the scene editor gives of itself (the model's,
 * 地牢) or none: the three were never named, and were not there.
 */
void hshc_cave1(Characters& c)
{
    c.call(1501, 44, 53, "", "dilao");
    c.call(1501, 48, 50, "地牢", "dilao");
    c.call(1504, 46, 51, "地牢", "huojianyu");
}

/*
 * 始皇陵内城. Its script adds what the file had when the script was written,
 * kind by kind in the file's order: 20 whirlwinds, 27 ropes (困索1, as
 * kunsuo1), 18 rings and 21 walls of fire, 12 ghost fires. The file has just
 * these, but 23 ropes, and after them all four gas traps (the model 1514,
 * 毒气, 始皇陵外城's kind) under the model's name: four ropes were taken out
 * later and four gas traps put in, never named, the script not told. So four
 * of its ropes have no place, and the gas traps were not there. Named as
 * 始皇陵外城's 43 are; scripts.cpp has the room add them, and four ropes less.
 */
void shhl_neicheng(Characters& c)
{
    c.call(1514, 13, 12, "毒气", "duqixianjing_a");
    c.call(1514, 13, 15, "毒气", "duqixianjing_a");
    c.call(1514, 87, 17, "毒气", "duqixianjing_a");
    c.call(1514, 80, 13, "毒气", "duqixianjing_a");
}

/*
 * 始皇陵外城. A trap is a character of npc_xj.txt, which gives each kind its
 * one model: a boulder (陷阱滚石, added as gunshi_a) 1502, an arrow trap
 * (无情箭阱, as jianjing_a) 1503, a rain of burning arrows (火箭雨, as
 * huojianyu_a) 1504, a poisoned stake (陷地毒签, as duqian_a) 1510. The model
 * is what is seen, the character what strikes. Nine of the file's 179 have
 * the model of one kind and the name of another, so one trap was seen and
 * another struck. Each is of the kind its place tells:
 *
 * - Seven arrow traps' models named as boulders, one after another in the
 *   file between the boulders and the arrow traps: the name was not changed
 *   with the model. Three stand side by side (114, 17 to 19), as arrow traps
 *   do here (six lines of them) and boulders never (the twelve others stand
 *   alone); (111, 83) stands behind the gap the arrow traps of (112 to 114,
 *   80) leave by the wall; the three others stand alone in their corridors,
 *   where the ground would do for either kind, and five arrow traps stand
 *   so. Arrow traps, all seven.
 * - A boulder's model named as an arrow trap (30, 12), one among the arrow
 *   traps of the file: alone, in the corner of a hall with thirteen cells to
 *   roll, as a boulder stands at the end of its corridor. A boulder.
 * - A poisoned stake's model named as a rain of burning arrows (69, 34),
 *   before the three such of (70 to 72, 34) in the file: with it their row
 *   goes from wall to wall, and none of the scene's other 33 rows is of two
 *   kinds. A rain of burning arrows.
 *
 * scripts.cpp has the room add as many of each kind as there are so.
 */
void shhl_waicheng1(Characters& c)
{
    for (const auto [x, y] : { std::pair(87, 123), std::pair(105, 100), std::pair(111, 83), std::pair(114, 17), std::pair(114, 18), std::pair(114, 19), std::pair(93, 29) })
        c.call(1503, x, y, "gunshi_a", "jianjing_a");

    c.call(1502, 30, 12, "jianjing_a", "gunshi_a");
    c.model(1510, 69, 34, "huojianyu_a", 1504);
}

struct Fixes
{
    std::string_view file;
    void (*make)(Characters&);
};

constexpr Fixes all[] = {
    { "hshc_cave1.ONT", hshc_cave1 },
    { "shhl_neicheng.ONT", shhl_neicheng },
    { "shhl_waicheng1.ONT", shhl_waicheng1 },
};

const Fixes* fixes_of(std::string_view name)
{
    const auto same = [=](const Fixes& f) { return f.file.size() == name.size() && _strnicmp(f.file.data(), name.data(), name.size()) == 0; };
    const auto found = std::ranges::find_if(all, same);

    return found != std::end(all) ? found : nullptr;
}

}

bool mends(std::string_view name)
{
    return fixes_of(name);
}

std::optional<std::string> mend(std::string_view name, std::string_view text)
{
    Characters characters(name, text);

    fixes_of(name)->make(characters);
    log_line("scenes: {} mended ({} fixes)", name, characters.fixes);

    if (!characters.fixes)
        return std::nullopt;

    return characters.text();
}

}
