#include "game/scripts.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/engine.hpp"

#include <algorithm>
#include <deque>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

namespace scripts
{

namespace
{

/* EasyRPG.dll (engine::base()); the addresses below are from its base */
BYTE* g_engine;

template <class T> T& in_engine(DWORD address)
{
    return at<T>(g_engine, address);
}

bool made(std::string_view what, bool done)
{
    if (!done)
        log_line("scripts: {} is not as expected, left as it is", what);

    return done;
}

/*
 * A string a script gives (push <it>) where another is the one meant: one of
 * the engine's (its address), or one the engine has not (0), then ours. Both
 * as they are read here; the engine's are GBK.
 */
struct Text
{
    std::string_view what;
    DWORD code, wrong;
    std::string_view from;
    DWORD meant;
    std::string_view to;
};

constexpr Text texts[] = {
    /*
     * 长沙 takes the girls saved from 采花盗 (and 阴哥) out of his cave once
     * the quest's flag is 3 or 4. It asks for the flag caihua: the quest's is
     * caihuadao everywhere else and none is made by that name, so they stood
     * in the cave for ever.
     */
    { "长沙's clearing of 采花盗's cave", 0x1D9130, 0x328D2C, "caihua", 0x325B54, "caihuadao" },
    { "长沙's clearing of 采花盗's cave (4)", 0x1D9146, 0x328D2C, "caihua", 0x325B54, "caihuadao" },

    /*
     * 始皇陵外城 opens to one who has 金蟾珠 and one of seven swords, known
     * by their names in the item table. 泰阿剑's is taiajian (the script
     * that makes it uses it), the list has taiebaojian: with that sword
     * alone the rock stayed. (Leaving 骊山, and the room's event that ends
     * the chapter.)
     */
    { "骊山's seven swords: 泰阿剑", 0x20B8B3, 0x33CDAC, "taiebaojian", 0x32E0BC, "taiajian" },
    { "骊山's seven swords: 泰阿剑 (the chapter's end)", 0x20B603, 0x33CDAC, "taiebaojian", 0x32E0BC, "taiajian" },

    /* 异宝商人 offers to take 毕方之羽 (bifangzhiyu, as he asks before), then looks for bifangzhiyui: it could not be handed in */
    { "邯郸's 异宝商人: 毕方之羽", 0x1CFA78, 0x32176C, "bifangzhiyui", 0x2B999C, "bifangzhiyu" },

    /* the two dogs that chase 阿才 give 2 fame, when both are dead; the second one's death tells of 3 */
    { "沛县's 恶犬 B: the fame it tells of", 0x196903, 0x2F831C, "声望上升3点。", 0x2C1ADC, "声望上升2点。" },

    /*
     * What 黑暗 has on it in 大软老巢, the magazine's den behind 薛城's inn,
     * is the item 秦殇/薛城/ITEM/大众软件. As the story's other books it is
     * made of a row of the book table and named by its title: of the row of
     * 法经 and named 《法经》, the script of another book with the path
     * changed and no more. The table has the magazine's own row, popsoft
     * (which nothing else makes; tables.cpp mends what it gives).
     */
    { "薛城's 大众软件: the row it is made of", 0x1A87D4, 0x30B3B0, "fajing", 0, "popsoft" },
    { "薛城's 大众软件: its name", 0x1A87EA, 0x30B3B8, "《法经》", 0, "《大众软件》" },
};

bool correct(const Text& text)
{
    static std::deque<std::string> ours; /* strings the engine has not, kept for it */

    BYTE* code = g_engine + text.code;
    const std::string from = gbk_of(text.from), to = gbk_of(text.to);

    if (code[0] != 0x68 || at<BYTE*>(code, 1) != g_engine + text.wrong || from != &in_engine<char>(text.wrong))
        return false;

    if (text.meant)
        return to == &in_engine<char>(text.meant) && patch::write_value(code + 1, g_engine + text.meant);

    return patch::write_value(code + 1, ours.emplace_back(to).c_str());
}

/*
 * A number a script gives with a string (push <the number>, push <the
 * string>) where another is the one meant.
 */
struct Number
{
    std::string_view what;
    DWORD code, with;
    BYTE from, to;
};

constexpr Number numbers[] = {
    /*
     * The entrance of the room an exit leads to. 始皇墓室's way out leads to
     * 骊山's entrance 2; 骊山 has 1, by the road to 咸阳, and 11, by the
     * tomb's door, where 始皇陵外城's way out leads. For a number its scene
     * has not the game takes the scene's lowest: one came out of the tomb at
     * the road. 11.
     */
    { "始皇墓室's way out to 骊山", 0x20B1BC, 0x261EE0, 2, 11 },

    /*
     * How many traps of a kind 始皇陵外城 adds: what its scene had under
     * each name when the script was written. Of four kinds the scene has as
     * many still; of pits (地牢) it has 23 now, where the room adds 22, and
     * under the boulders' name (陷阱滚石) 19 and the arrow traps' (无情箭阱)
     * 31, where the room adds 18 and 23: ten traps placed later were not
     * there. Of those names seven are on arrow traps and one on a boulder
     * the wrong way round (scenes.cpp gives each its own): 13 boulders, 37
     * arrow traps. (始皇陵内城's, below, went the other way.)
     */
    { "始皇陵外城's pits", 0x20AF7E, 0x262124, 22, 23 },
    { "始皇陵外城's boulders", 0x20AF8C, 0x262138, 18, 13 },
    { "始皇陵外城's arrow traps", 0x20AF9A, 0x262150, 23, 37 },
};

bool correct(const Number& number)
{
    BYTE* code = g_engine + number.code;
    const bool as_expected = code[0] == 0x6A && code[1] == number.from && code[2] == 0x68 && at<BYTE*>(code, 3) == g_engine + number.with;

    return as_expected && patch::write_value(code + 1, number.to);
}

/*
 * 始皇陵内城's traps (scenes.cpp tells how the script and the scene came
 * apart): the room adds 27 ropes where the scene has 23 and four gas traps.
 * The call that adds the ropes adds four less and the four gas traps, of the
 * kind 始皇陵外城 adds.
 */
using Add = void* __thiscall(void* room, const char* kind, int count);

constexpr DWORD ropes_code = 0x20B0A2, ropes_kind = 0x26207C, gas_kind = 0x262198, add_address = 0x5F320;
constexpr int ropes = 27, gas_traps = 4;

Add* g_add;
const char* g_gas;

void* __thiscall add_ropes_and_gas(void* room, const char* kind, int count)
{
    g_add(room, g_gas, gas_traps);
    return g_add(room, kind, count - gas_traps);
}

bool correct_inner_city()
{
    BYTE* code = g_engine + ropes_code; /* push 27; push <the ropes' kind>; mov ecx, esi; call <add> */
    const char* gas = &in_engine<char>(gas_kind);
    const bool as_expected = code[0] == 0x6A && code[1] == ropes && code[2] == 0x68 && at<BYTE*>(code, 3) == g_engine + ropes_kind
        && code[7] == 0x8B && code[8] == 0xCE && code[9] == 0xE8 && code + 14 + at<int>(code, 10) == g_engine + add_address
        && gbk_of("秦殇/骊山/NPC/困索1") == &in_engine<char>(ropes_kind) && gbk_of("秦殇/骊山/NPC/毒气") == gas;

    if (!as_expected)
        return false;

    g_gas = gas;
    g_add = reinterpret_cast<Add*>(g_engine + add_address);
    return patch::rel32(code + 9, add_ropes_and_gas);
}

/*
 * A character whose death a quest waits for. Its class's "may it die" method
 * (slot 10 of the vtable; 1: yes) gives the quest's reward and sets the
 * quest's flag to "killed" without a look at the flag: met and killed again
 * (players found the well's 虎蛟 there again) it gave the reward again and
 * set a finished quest back, for its giver to pay once more. The reward is
 * given once: not when the flag holds what the death sets already, or more.
 */
struct Reward
{
    std::string_view who;
    DWORD vtable, method;
    const char* flag;
    int given;
};

constexpr Reward rewards[] = {
    { "雁门关's 虎蛟", 0x2439C0, 0x1F9650, "shuijingshaguai", 3 },  /* 1 fame; 崔小 then gives 1000 experience */
    { "沛县's 恶犬 A", 0x269F34, 0x196840, "egouzhuiacai", 3 },      /* 2 fame, when the other is dead too */
    { "沛县's 恶犬 B", 0x26A04C, 0x1968B0, "egouzhuiacai", 3 },
    { "丰县's 韩吉", 0x290EA0, 0x134D00, "shuiyuanzhizheng", 3 },    /* 2 fame, 40000 experience */
    { "宛城's 强盗", 0x29E8BC, 0x179A90, "mapingzhizi", 2 },         /* 1 fame */
};

using MayDie = int __thiscall(void* self);
using Player = void* __cdecl();
using Flag = int __thiscall(void* person, const char* name);

constexpr DWORD player_address = 0x558B0, flag_address = 0x5DF70;
constexpr BYTE flag_prologue[] = { 0x55, 0x8B, 0xEC, 0xFF, 0x75, 0x08, 0xE8 };

Player* g_player; /* the one whose command the engine carries out; null: none now */
Flag* g_flag;     /* a quest's flag of a person's; -1: it has none */

template <size_t I> MayDie* g_dies;

template <size_t I> int __thiscall dies(void* self)
{
    const Reward& reward = rewards[I];
    void* player = g_player();

    if (!player || g_flag(player, reward.flag) < reward.given)
        return g_dies<I>(self);

    dev_log("scripts: {} killed again, nothing given", reward.who);
    return 1;
}

/* the engine's two functions the rewards need, if they are the ones known */
void find_flags()
{
    BYTE* player = g_engine + player_address;
    BYTE* flag = g_engine + flag_address;

    if (player[0] != 0xA1 || player[5] != 0xC3 || !std::ranges::equal(flag_prologue, std::span(flag, sizeof(flag_prologue))))
        return;

    g_player = reinterpret_cast<Player*>(player);
    g_flag = reinterpret_cast<Flag*>(flag);
}

template <size_t I> bool correct_reward()
{
    const Reward& reward = rewards[I];
    void*& slot = in_engine<void*>(reward.vtable + 10 * sizeof(void*));

    if (!g_flag || slot != g_engine + reward.method)
        return false;

    g_dies<I> = patch::pointer(&slot, dies<I>);
    return g_dies<I>;
}

template <size_t... I> int correct_rewards(std::index_sequence<I...>)
{
    int corrections = 0;

    ((corrections += made(rewards[I].who, correct_reward<I>())), ...);
    return corrections;
}

}

void init()
{
    g_engine = engine::base();

    if (!g_engine)
        return;

    int corrections = 0;

    for (const Text& text : texts)
        corrections += made(text.what, correct(text));

    for (const Number& number : numbers)
        corrections += made(number.what, correct(number));

    corrections += made("始皇陵内城's gas traps", correct_inner_city());

    find_flags();
    corrections += correct_rewards(std::make_index_sequence<std::size(rewards)>());

    log_line("scripts: {} corrections", corrections);
}

}
