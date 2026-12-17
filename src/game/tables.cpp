#include "game/tables.hpp"

#include "base/log.hpp"
#include "base/text.hpp"

#include <algorithm>
#include <charconv>
#include <ranges>
#include <span>
#include <vector>

namespace tables
{

namespace
{

/*
 * A table: lines of cells, the first the column names. Rows are named by
 * their first cell (attribT, music) or their third (items, characters).
 * Texts are GBK; the fixes' are written in UTF-8 here.
 */
class Table
{
public:
    Table(std::string_view name, std::string_view text) : name(name)
    {
        for (auto line : text | std::views::split('\n'))
        {
            std::string_view cells(line);

            if (cells.ends_with('\r'))
                cells.remove_suffix(1);

            rows.emplace_back(std::from_range, cells | std::views::split('\t') | std::views::transform([](auto c) { return std::string(std::string_view(c)); }));
        }
    }

    std::string text() const
    {
        return rows | std::views::transform([](const Row& r) { return r | std::views::join_with('\t') | std::ranges::to<std::string>(); }) |
            std::views::join_with(std::string_view("\r\n")) | std::ranges::to<std::string>();
    }

    /* a cell of the row with this key */
    void cell(size_t key_column, std::string_view key, size_t column, std::string_view from, std::string_view to)
    {
        auto row = find(rows.begin(), key_column, gbk_of(key));
        const bool as_expected = row != rows.end() && column < row->size() && (*row)[column] == gbk_of(from);

        if (as_expected)
            (*row)[column] = gbk_of(to);

        made(key, as_expected);
    }

    /* the first of two rows with one name is another's */
    void rename(std::string_view from, std::string_view to)
    {
        auto row = find(rows.begin(), 0, from);
        const bool as_expected = row != rows.end() && find(row + 1, 0, from) != rows.end() && find(rows.begin(), 0, to) == rows.end();

        if (as_expected)
            row->front() = to;

        made(to, as_expected);
    }

    /* a row missing, as another, whose cells with a value (count of them) have another */
    void add(std::string_view to, std::string_view as, std::string_view from, std::string_view value, std::ptrdiff_t count)
    {
        auto row = find(rows.begin(), 0, as);
        const bool as_expected = row != rows.end() && std::ranges::count(*row, from) == count && find(rows.begin(), 0, to) == rows.end();

        if (as_expected)
        {
            Row added = *row;

            std::ranges::replace(added, from, value);
            added.front() = to;
            rows.insert(row + 1, std::move(added));
        }

        made(to, as_expected);
    }

    /* a second row with this name, with this value in a column: left out (the first is the one read) */
    void drop_second(std::string_view key, size_t column, std::string_view value)
    {
        auto first = find(rows.begin(), 0, key);
        auto row = first != rows.end() ? find(first + 1, 0, key) : first;
        const bool as_expected = row != rows.end() && column < row->size() && (*row)[column] == value;

        if (as_expected)
        {
            /* with the empty line after it: the rows stay one line apart */
            auto next = row + 1;

            rows.erase(row, next != rows.end() && next->size() == 1 && next->front().empty() ? next + 1 : next);
        }

        made(key, as_expected);
    }

    /* the cells of a column (count of them, from row first) that hold text in place of a number */
    void number(size_t first, size_t column, std::string_view value, std::ptrdiff_t count)
    {
        auto notes = rows | std::views::drop(first) | std::views::filter([=](const Row& r) { return column < r.size() && is_note(r[column]); });
        const bool as_expected = std::ranges::distance(notes) == count;

        /* (a view over what is_note finds is not changed while it is walked) */
        if (as_expected)
            for (Row& r : rows | std::views::drop(first))
                if (column < r.size() && is_note(r[column]))
                    r[column] = value;

        made("its notes for numbers", as_expected);
    }

    int fixes = 0;

private:
    using Row = std::vector<std::string>;
    using Rows = std::vector<Row>;

    Rows::iterator find(Rows::iterator from, size_t column, std::string_view key)
    {
        return std::find_if(from, rows.end(), [=](const Row& r) { return column < r.size() && r[column] == key; });
    }

    static bool is_note(const std::string& cell)
    {
        double value;
        const char* end = cell.data() + cell.size();
        const auto [rest, error] = std::from_chars(cell.data(), end, value);

        return !cell.empty() && (error != std::errc() || rest != end);
    }

    void made(std::string_view what, bool done)
    {
        fixes += done;

        if (!done)
            log_line("tables: {}: {} is not as expected, left as it is", name, what);
    }

    std::string_view name;
    Rows rows;
};

/* ---- the fixes, found by checking the tables against each other ---- */

/* the affixes and effects */
void attribT(Table& t)
{
    /*
     * The fire attack +40% rows are named _30, the same as the +30% rows
     * after them, so the +40% fire attack property (Umap4%_40) pointed at
     * nothing. Their values are the other four elements' _40 values.
     */
    t.rename("Tmap4min%_30", "Tmap4min%_40");
    t.rename("Tmap4max%_30", "Tmap4max%_40");

    /* 糖葫芦's effect (100 life) is not defined, 150 and up are */
    t.add("Tfoodhp100", "Tfoodhp300", "300", "100", 18);

    /* the notes of three unique armours were one off from the items that use them */
    t.cell(0, "Unique26_6b", 4, "连环锁子甲", "札甲");
    t.cell(0, "Unique26_7a", 4, "鱼鳞甲", "连环锁子甲");
    t.cell(0, "Unique26_8a", 4, "札甲", "鱼鳞甲");
}

/* 十全大补丸 lay on the ground as a bronze halberd: the pills' picture, as the other medicines */
void item_51(Table& t)
{
    t.cell(2, "dabuwan", 32, "2131", "2011");
}

/*
 * 金丝锁子甲 (level 38, 2430) is of grade 7 and 连环锁子甲 (31, 1344) of grade
 * 8, the only grades against the level order in all the item tables; their
 * unique rows (8b / 7a) are by the right grades.
 */
void item_26(Table& t)
{
    t.cell(2, "lianhuansuozijia", 0, "8", "7");
    t.cell(2, "jinsisuozijia", 0, "7", "8");
}

/* 普通短戈's Tcon_50 had no chance (empty: 0), so it never came: 20, as 巴蜀柳叶刀's */
void item_22(Table& t)
{
    t.cell(2, "putongduange", 24, "", "20");
}

/* so had 龙鳞刀's Tmpmax_150, which no other has: 8, as the second affix of the blades next to it (吴越金钩, 百炼刀 8; 烈焰锯 10) */
void item_8(Table& t)
{
    t.cell(2, "longlindao", 24, "", "8");
}

/*
 * The column 移动速度 is a move speed bonus (POQ.exe: speed x (100 +
 * v*150/(v+150)) / 100); 391 fighters have 6 (+5%). The bosses, the story
 * people and five monsters have planning notes there instead (lv35, 秦法师,
 * team...), read as 0: 5% slower than their kind. 6, as all the others.
 */
void move_speeds(Table& t, std::ptrdiff_t notes)
{
    t.number(4, 3, "6", notes);
}

void npc_jr(Table& t)
{
    /*
     * 超级朱厌 has 朱厌_攻击 and 朱厌_血舞狂风, skills that exist only by
     * element (金 / 土): it could not attack. 土, the element of its magic
     * attack, as 朱厌 A, whose looks and other skills it shares.
     */
    t.cell(2, "zhuyan_super", 51, "朱厌_攻击", "朱厌_攻击土");
    t.cell(2, "zhuyan_super", 52, "朱厌_血舞狂风", "朱厌_血舞狂风土");

    /* 宋季's life is 210 with the factor 140; the factor is 0.35 (or 0.25) of the life everywhere else, 140 always of 400 */
    t.cell(2, "songji", 5, "210", "400");
    move_speeds(t, 42);
}

/* the summoned 朱厌, as the 超级朱厌: 金, as 朱厌 B */
void npc_zhs(Table& t)
{
    t.cell(2, "zhuyan", 51, "朱厌_攻击", "朱厌_攻击金");
    t.cell(2, "zhuyan", 52, "朱厌_血舞狂风", "朱厌_血舞狂风金");
}

void npc_bxw(Table& t)
{
    move_speeds(t, 5);
}

/*
 * 赵高府邸's three levels come twice; the first rows (its own music, fights 1
 * / 2 / 4) are the ones read, the later ones (no music, fight 1) a leftover
 * that only misleads.
 */
void music(Table& t)
{
    for (std::string_view level : { "zgfd_level1", "zgfd_level2", "zgfd_level3" })
        t.drop_second(level, 2, "fight1");
}

struct Fixes
{
    std::string_view table;
    void (*make)(Table&);
};

constexpr Fixes all[] = {
    { "attribT.txt", attribT },
    { "item_8.txt", item_8 },
    { "item_22.txt", item_22 },
    { "item_26.txt", item_26 },
    { "item_51.txt", item_51 },
    { "music.txt", music },
    { "npc_bxw.txt", npc_bxw },
    { "npc_jr.txt", npc_jr },
    { "npc_zhs.txt", npc_zhs },
};

const Fixes* fixes_of(std::string_view name)
{
    const auto same = [=](const Fixes& f) { return f.table.size() == name.size() && _strnicmp(f.table.data(), name.data(), name.size()) == 0; };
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
    Table table(name, text);

    fixes_of(name)->make(table);
    log_line("tables: {} mended ({} fixes)", name, table.fixes);

    if (!table.fixes)
        return std::nullopt;

    return table.text();
}

}
