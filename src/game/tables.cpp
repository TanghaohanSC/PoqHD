#include "game/tables.hpp"

#include "base/log.hpp"
#include "base/text.hpp"
#include "game/library.hpp"

#include <algorithm>
#include <charconv>
#include <ranges>
#include <string>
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
            rows.erase(row);

        made(key, as_expected);
    }

    /* the cells of a column (count of them, from row first) that hold text in place of a number */
    void number(size_t first, size_t column, std::string_view value, std::ptrdiff_t count)
    {
        fill(first, column, value, count, "its notes for numbers", is_note);
    }

    /* the cells of a column (count of them, from row first) left empty */
    void blank(size_t first, size_t column, std::string_view value, std::ptrdiff_t count)
    {
        fill(first, column, value, count, "its empty cells", [](const std::string& cell) { return cell.empty(); });
    }

    /* the cells of a column (count of them, from row first) with a value that is another's */
    void value(size_t first, size_t column, std::string_view from, std::string_view to, std::ptrdiff_t count)
    {
        fill(first, column, to, count, from, [=](const std::string& cell) { return cell == from; });
    }

    int fixes = 0;

private:
    using Row = std::vector<std::string>;
    using Rows = std::vector<Row>;

    /* the cells of a column, from row first, that are wrong (count of them) */
    template <class Wrong> void fill(size_t first, size_t column, std::string_view value, std::ptrdiff_t count, std::string_view what, Wrong wrong)
    {
        const auto is_wrong = [=](const Row& r) { return column < r.size() && wrong(r[column]); };
        const bool as_expected = std::ranges::count_if(rows | std::views::drop(first), is_wrong) == count;

        /* (not a filter over them: what it finds may not be changed while it is walked) */
        if (as_expected)
            for (Row& r : rows | std::views::drop(first))
                if (is_wrong(r))
                    r[column] = value;

        made(what, as_expected);
    }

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

/*
 * The column 攻击频率 is an attack speed bonus (POQ.exe: the time of an
 * attack x 100 / (100 + v*120/(v+120))); 411 fighters have 3 (3% faster).
 * The rows made from BOSS秦将 (their 移动速度 is one of the notes above) have
 * it empty, read as -1: 1% slower than with none, 4% slower than their kind.
 */
void attack_speeds(Table& t, std::ptrdiff_t empty)
{
    t.blank(2, 4, "3", empty);
}

/*
 * 英招战袍, a robe as 月华战袍 after it, is 英招战炮 in the table's 名称. That
 * column is its makers' note: the game shows the name name.dlg has (英招战袍),
 * so nothing was seen of it; mended for those who read the table.
 */
void item_34(Table& t)
{
    t.cell(2, "yingzhaozhanpao", 1, "英招战炮", "英招战袍");
}

/* so is 龙渊剑 (name.dlg, and its own description) 龙泉剑 in that column, the sword's later name */
void item_10(Table& t)
{
    t.cell(2, "longquanjian", 1, "龙泉剑", "龙渊剑");
}

/*
 * and the assassins' 疾电索魂 (name.dlg, the manual) 妙手空空, what the skill was to be before.
 *
 * An assassin who has struck cannot hide for a while (the manual): each of
 * their attacks and traps leaves 破除隐身 on them (我方状态 19, for 10 s, in
 * multiplayer 6), and the engine gives 遁地无形's state (8) to nobody who has
 * that one. Two rows have 97 there, which is no state (RoleEffectMdl has no
 * such row, the engine no group for it): 迅雷穿闪 (for 2 s; its multiplayer
 * row has 19) and multiplayer's 连珠快箭 (for none; the other has 19). After
 * these two alone one could hide again at once. As their table's others.
 */
void skill_3(Table& t)
{
    t.cell(0, "刺客_妙手空空", 1, "妙手空空", "疾电索魂");
    t.cell(0, "网络刺客_妙手空空", 1, "妙手空空", "疾电索魂");

    t.cell(0, "刺客_迅雷穿闪", 21, "97", "19");
    t.cell(0, "刺客_迅雷穿闪", 23, "2", "10");
    t.cell(0, "网络刺客_连珠快箭", 21, "97", "19");
    t.cell(0, "网络刺客_连珠快箭", 23, "0", "6");
}

/*
 * 血之罂粟, made from 蓝色布包, kept the bundle's description (2041); its own
 * (2092, in memory of a friend of the makers) nothing used.
 */
void item_50(Table& t)
{
    t.cell(2, "xuezhiyingsu", 4, "2041", "2092");
}

/*
 * 大众软件, the magazine, was left unfinished, and the story gave 法经 in its
 * place (scripts.cpp gives it now). It names Tbookpopsoft, which is not
 * defined; Ubookpopsoft (+7 to the six attributes) is, and nothing else names
 * it. And it has no name's number: the engine reads every item's name from
 * name.dlg by that number (the table's own 名称 it never reads), without one
 * the text "at -1", and the game ends there. name.dlg has no 大众软件: the
 * number is 法经's, whose pictures the row has too; the script that makes the
 * item names it, as the story's other books. In the bag it is the magazine
 * itself, a picture PoqHD adds (library.hpp).
 */
void item_49(Table& t)
{
    t.cell(2, "popsoft", 23, "Tbookpopsoft", "Ubookpopsoft");
    t.cell(2, "popsoft", 38, "", "467");

    if (library::added())
        t.cell(2, "popsoft", 31, "3479", std::to_string(library::magazine));
}

/*
 * A character's magic defences follow its element (魔法攻击属性): strong
 * against the element it conquers, weak (by half of that) against the one
 * that conquers it. 山贼大王 C and D are 金 (their attack 山贼大王_金攻击 too)
 * with the defences of 木 (金 -, 土 +), alone of all the characters with an
 * element: 金's are 木 + and 火 -.
 */
void npc_szlk(Table& t)
{
    struct King
    {
        std::string_view type, strong, weak;
    };

    for (const King& king : { King { "山贼大王C", "10", "-5" }, { "山贼大王D", "10", "-5" }, { "网络山贼大王C", "20", "-10" }, { "网络山贼大王D", "20", "-10" } })
        for (const size_t part : { 0, 1 }) /* the base value, its growth */
        {
            t.cell(0, king.type, 18 + part, king.weak, "0");   /* 金 */
            t.cell(0, king.type, 20 + part, "0", king.strong); /* 木 */
            t.cell(0, king.type, 24 + part, "0", king.weak);   /* 火 */
            t.cell(0, king.type, 26 + part, king.strong, "0"); /* 土 */
        }
}

/* the will-o'-the-wisp trap (its skill 陷阱_鬼火 is fire, with fire's burn) is of 土: 火, as each of the other traps has its skill's element */
void npc_xj(Table& t)
{
    t.cell(0, "陷阱鬼火", 11, "5", "4");
    t.cell(0, "网络陷阱鬼火", 11, "5", "4");
}

/*
 * 术士_龙卷狂风's least damage of 土 (260: 50) is marked as not for the enemy
 * (是否对敌有效 0), its most (261: 100) and every other damage in the skill
 * tables are (1); 游侠_霸道无双 has the same pair with 1.
 */
void skill_4(Table& t)
{
    t.cell(0, "术士_龙卷狂风", 34, "0", "1");
    t.cell(0, "网络术士_龙卷狂风", 34, "0", "1");
}

/*
 * 兵俑弓箭_踢腿 was made from 秦兵弓箭_踢腿 (the attack's own damage -30%,
 * the other five kinds -100%): the terracotta archer's damage is of 土 (560)
 * where the soldier's is physical (550). The first was changed to 560, the
 * 560 among the other five was left: 土 -30% and -100%, a kick without
 * damage. 550 there, the two exchanged as meant.
 */
void skill_npc(Table& t)
{
    t.cell(0, "兵俑弓箭_踢腿", 56, "560", "550");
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
    attack_speeds(t, 6);
}

/* the summoned 朱厌, as the 超级朱厌: 金, as 朱厌 B */
void npc_zhs(Table& t)
{
    t.cell(2, "zhuyan", 51, "朱厌_攻击", "朱厌_攻击金");
    t.cell(2, "zhuyan", 52, "朱厌_血舞狂风", "朱厌_血舞狂风金");
}

/*
 * Five monsters never finished (no scene has them), made from the BOSS秦将
 * rows: their names' numbers are still 秦兵大将's, name.dlg has their own.
 */
void npc_bxw(Table& t)
{
    move_speeds(t, 5);
    attack_speeds(t, 5);
    t.cell(0, "骷髅兵刀盾", 59, "1003", "1314");
    t.cell(0, "骷髅兵弓箭手", 59, "1003", "1314");
    t.cell(0, "蝙蝠怪A", 59, "1003", "1315");
    t.cell(0, "蝙蝠怪B", 59, "1003", "1315");
    t.cell(0, "蜘蛛怪", 59, "1003", "1313");
}

/*
 * What a fighter leaves is drawn once for each thing: a number below 1000,
 * and the first of its five kinds whose chances (x 10), added up, are above
 * it. The generals' chances are 80 (kind 999: a thing of any kind), 20
 * (money), 5 (armour), 5 (a gem): 110 of 100, the last two never came; the
 * official's 80, 50 and 3 (a gem). 10 for the money, as every other soldier
 * of 秦 has it (the generals of the multiplayer game too): 100 in all.
 */
void npc_qj(Table& t)
{
    for (std::string_view general : { "秦兵大将A", "秦兵大将B", "秦兵大将C", "秦兵大将D", "秦兵大将E", "司马欣" })
        t.cell(0, general, 44, "20", "10");

    t.cell(0, "秦军官员", 44, "50", "10");
}

/* the multiplayer game's own rows */
void npc_smll(Table& t)
{
    /* the terracotta army is named as 秦's soldiers, captains and generals: 兵马俑 and 将军俑, as in the story */
    t.value(2, 59, "1001", "1251", 10);
    t.value(2, 59, "1002", "1251", 5);
    t.value(2, 59, "1003", "1252", 10);

    /* ten of them have no 移动速度 and 攻击频率 (the first of each kind has: 6 and 3, as all fighters) */
    t.blank(2, 3, "6", 10);
    t.blank(2, 4, "3", 10);

    /* 善翼 F (土) is strong against 水 by 110, the others of the six against theirs by 130 */
    t.cell(0, "网络怪兽善翼F", 22, "110", "130");
    t.cell(0, "网络怪兽善翼F", 23, "110", "130");
}

/* 苗族战士 is named 匈奴士兵 (1151, the row before its own in name.dlg) */
void npc_xn(Table& t)
{
    t.cell(0, "苗族战士", 59, "1151", "1154");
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
    { "item_10.txt", item_10 },
    { "item_22.txt", item_22 },
    { "item_26.txt", item_26 },
    { "item_34.txt", item_34 },
    { "item_49.txt", item_49 },
    { "item_50.txt", item_50 },
    { "item_51.txt", item_51 },
    { "music.txt", music },
    { "npc_bxw.txt", npc_bxw },
    { "npc_jr.txt", npc_jr },
    { "npc_qj.txt", npc_qj },
    { "npc_smll.txt", npc_smll },
    { "npc_szlk.txt", npc_szlk },
    { "npc_xj.txt", npc_xj },
    { "npc_xn.txt", npc_xn },
    { "npc_zhs.txt", npc_zhs },
    { "skill_3.txt", skill_3 },
    { "skill_4.txt", skill_4 },
    { "skill_npc.txt", skill_npc },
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
