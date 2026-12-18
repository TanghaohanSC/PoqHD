#include "dev/console.hpp"

#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/engine.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace dev::console
{

namespace
{

/* EasyRPG.dll's (addresses from its base, engine::base()) */
using Explain = int __cdecl(int id, const char* text, int length);
using Refresh = void __cdecl(DWORD, int*, int);
using Player = void* __cdecl();
using Person = void* __thiscall(void* people, int id);
using Rights = int __thiscall(void* person);
using SetRights = void __thiscall(void* person, int rights);
using Find = int __thiscall(void* table, int column, const char* begins, int* rows, int most);
using NewItem = void* __cdecl(int kind, int level, int grade, const char* alias);
using Move = int __cdecl(void* object, void* to, int);
using Destroy = void __cdecl(void* object);
using SetNumber = void __thiscall(void* object, const char* name, int value);
using Dies = int __cdecl(void* object, void* by, int how, void* by_whom);
using Leader = void* __cdecl(void* object);
using GetNumber = int __thiscall(void* object, const char* name);

constexpr DWORD player_address = 0x558B0;     /* whose command is carried out now */
constexpr DWORD people_address = 0x4797F0;    /* the people who play */
constexpr DWORD person_address = 0x5B410;     /* the one of an id */
constexpr DWORD rights_address = 0x5E320, set_rights_address = 0x5F380;
constexpr DWORD messages_address = 0x4BA200;  /* what the engine tells the game, till the game has read it */

constexpr DWORD item_tables_address = 0x5BDDD0;  /* the items' tables as read, */
constexpr DWORD item_kinds_address = 0x3A0AE0;   /* the kind each is of (item_<kind>.txt), */
constexpr DWORD find_address = 0x777C0;          /* a table's rows with a cell that begins so */
constexpr DWORD new_item_address = 0x59300;      /* an item of a kind: the row with the alias */
constexpr DWORD move_address = 0x4DF20, destroy_address = 0x57230;
constexpr DWORD set_number_address = 0x23C90;    /* an object's number of a name, */
constexpr DWORD get_number_address = 0x226E0;    /* read (-1: it has none) */
constexpr DWORD dies_address = 0x574E0;          /* an object dies: what it leaves, the experience shared */
constexpr DWORD leader_address = 0x54F90;        /* who leads the team it is of, or itself */

constexpr int makers_rights = 9;
constexpr int item_tables = 41, item_table_size = 0x3E88, alias_column = 2;

/* an object: the number of what it is in, its id */
constexpr int object_place = 4, object_id = 0x2C;

constexpr std::string_view item_line = "item ";
constexpr std::string_view slay_line = "slay ";
constexpr std::string_view set_line = "set ";
constexpr std::string_view hear_line = "hear ";

/* a message of the engine's (CERMsgItem) and its place in the list */
constexpr int message_text = 0x88;

/* one that is not text, the engine's to the game or the game's to it: '$', what it is, how many numbers, the numbers */
constexpr int binary_id = 1, binary_count = 3, binary_numbers = 8;
constexpr int most_numbers = 24;

struct Node
{
    Node* next;
    Node* before;
    BYTE* message;
};

struct List
{
    Node* first;
    Node* last;
};

constexpr wchar_t window_class[] = L"PoqHD console";

Explain* g_explain; /* the engine's, where the game's calls went */
Refresh* g_refresh;
int g_id;           /* whom the game speaks for: the player */

std::mutex g_lock;
std::vector<std::string> g_lines; /* sent, not carried out yet */

std::atomic<bool> g_hears; /* all that the game and the engine tell each other is logged */

template <class F> F* engine_function(BYTE* engine, DWORD address)
{
    return reinterpret_cast<F*>(engine + address);
}

void* object_of(BYTE* engine, int number)
{
    return engine_function<Person>(engine, person_address)(engine + people_address, number);
}

/* a message as a line: its text, or what one that is not text holds */
std::string line_of(const char* message)
{
    if (*message != '$')
        return utf8(decode(message, code_page_gbk));

    std::string line = std::format("${:x}", at<WORD>(message, binary_id));

    for (int i = 0; i < std::min<int>(at<WORD>(message, binary_count), most_numbers); i++)
        line += std::format(" {}", at<int>(message, binary_numbers + 4 * i));

    return line;
}

/* what the engine has told since (what begins with $ is for the game, not text: logged only while all is) */
void log_told(const List& messages, const Node* told)
{
    for (const Node* node = told ? told->next : messages.first; node; node = node->next)
        if (const char* answer = &at<char>(node->message, message_text); *answer && (*answer != '$' || g_hears))
            log_line("console:   {}", line_of(answer));
}

/* a line carried out by the engine as the player's, with the makers' rights */
void say(BYTE* engine, int id, std::string_view line)
{
    void* person = object_of(engine, id);
    const std::string text = gbk_of(line);
    const int rights = engine_function<Rights>(engine, rights_address)(person);
    const List& messages = at<List>(engine, messages_address);
    const Node* told = messages.last;

    engine_function<SetRights>(engine, set_rights_address)(person, makers_rights);
    const int result = g_explain(id, text.c_str(), static_cast<int>(text.size()));

    /* (the command may have ended the game) */
    if ((person = object_of(engine, id)))
        engine_function<SetRights>(engine, set_rights_address)(person, rights);

    log_line("console: {} ({})", line, result);
    log_told(messages, told);
}

/*
 * "item <alias> [<level>]", a line of our own (the engine's "create" makes
 * the story's things, those of the tables it makes by chance only): the item
 * of a row of the tables, by its 道具别名 or how that begins, made where the
 * player is and taken, as "create" and "get" do it. The level (0 to 9) is
 * that of what the item has by chance; the story makes its own with 1 mostly.
 */
void take_item(BYTE* engine, int id, std::string_view arguments)
{
    const size_t space = arguments.find(' ');
    const std::string alias(arguments.substr(0, space));
    int level = 1;

    if (space != std::string_view::npos)
        std::from_chars(arguments.data() + space + 1, arguments.data() + arguments.size(), level);

    const std::span kinds(&at<int>(engine, item_kinds_address), item_tables);
    Find* find = engine_function<Find>(engine, find_address);
    int kind = -1;

    for (int table = 0; table < item_tables && kind < 0 && !alias.empty(); ++table)
        if (int row; find(engine + item_tables_address + table * item_table_size, alias_column, alias.c_str(), &row, 1) > 0)
            kind = kinds[table];

    void* place = object_of(engine, at<int>(object_of(engine, id), object_place));
    void* item = kind < 0 || !place ? nullptr : engine_function<NewItem>(engine, new_item_address)(kind, std::clamp(level, 0, 9), -1, alias.c_str());

    if (item && engine_function<Move>(engine, move_address)(item, place, 0) <= 0)
        engine_function<Destroy>(engine, destroy_address)(std::exchange(item, nullptr));

    if (!item)
    {
        log_line("console: item {} not made, {}", arguments, kind < 0 ? "no table has it" : "no place for it");
        return;
    }

    log_line("console: item {}: {} of item_{}.txt", arguments, at<const char*>(item, object_id), kind);
    say(engine, id, std::format("get {}", at<const char*>(item, object_id)));
}

/*
 * "slay <number> <number> [<how>]", a line of our own: the first object dies
 * by the second's hand, as at a fight's end (the engine's "kill" names nobody
 * and no experience is shared, its "killex" names the player). So what a
 * companion's kill gives the others is tried without the fight. How is the
 * engine's way of dying, 0 a fight's; the experience is shared among those
 * in the room the dying one is in itself.
 */
void slay(BYTE* engine, std::string_view arguments)
{
    int numbers[3] = { 0, 0, 0 };
    const char* at_ = arguments.data();
    const char* const end = at_ + arguments.size();

    for (int& number : numbers)
    {
        while (at_ < end && (*at_ == ' ' || *at_ == '#'))
            ++at_;

        at_ = std::from_chars(at_, end, number).ptr;
    }

    void* dying = object_of(engine, numbers[0]);
    void* by = object_of(engine, numbers[1]);

    if (!dying || !by)
    {
        log_line("console: slay {}: no such object", arguments);
        return;
    }

    const List& messages = at<List>(engine, messages_address);
    const Node* told = messages.last;

    /* (the engine counts who is where the dying one is: none, and nothing is shared) */
    if (at<int>(dying, object_place) != at<int>(engine_function<Leader>(engine, leader_address)(by), object_place))
        log_line("console: slay {}: it is not where the killer's leader is (in a thing of the room, as a 兵马俑 in its statue?)", arguments);

    engine_function<SetNumber>(engine, set_number_address)(dying, "HP", 0);
    const int result = engine_function<Dies>(engine, dies_address)(dying, by, numbers[2], by);

    log_line("console: slay {} ({})", arguments, result);
    log_told(messages, told);
}

/*
 * "set <number> <name> <value>", a line of our own: a number of any object
 * (the engine's "c_changeint" adds to the player's own), as HP_MAX and HP of
 * what is to be fought. The game shows it when the engine next tells it.
 */
void set_number(BYTE* engine, std::string_view arguments)
{
    const size_t first = arguments.find(' '), second = arguments.find(' ', first + 1);
    int number = 0, value = 0;

    if (first == std::string_view::npos || second == std::string_view::npos)
    {
        log_line("console: set <number> <name> <value>");
        return;
    }

    const size_t digits = arguments.find_first_not_of('#');

    std::from_chars(arguments.data() + digits, arguments.data() + first, number);
    std::from_chars(arguments.data() + second + 1, arguments.data() + arguments.size(), value);

    const std::string name(arguments.substr(first + 1, second - first - 1));
    void* object = object_of(engine, number);

    if (!object)
    {
        log_line("console: set {}: no such object", arguments);
        return;
    }

    const int before = engine_function<GetNumber>(engine, get_number_address)(object, name.c_str());

    engine_function<SetNumber>(engine, set_number_address)(object, name.c_str(), value);
    log_line("console: set {}: it was {}, is {}", arguments, before, engine_function<GetNumber>(engine, get_number_address)(object, name.c_str()));
}

void carry_out(int id, std::string_view line)
{
    BYTE* engine = engine::base();

    if (!engine)
    {
        log_line("console: EasyRPG.dll is not the one known");
        return;
    }

    const bool plays = object_of(engine, id);

    if (!plays || engine_function<Player>(engine, player_address)())
    {
        log_line("console: {} not carried out, {}", line, plays ? "the engine is in a command" : "nobody plays");
        return;
    }

    if (line.starts_with(item_line))
        take_item(engine, id, line.substr(item_line.size()));
    else if (line.starts_with(slay_line))
        slay(engine, line.substr(slay_line.size()));
    else if (line.starts_with(set_line))
        set_number(engine, line.substr(set_line.size()));
    else if (line.starts_with(hear_line))
        g_hears = line.substr(hear_line.size()) == "on";
    else
        say(engine, id, line);
}

std::vector<std::string> sent()
{
    const std::scoped_lock lock(g_lock);

    return std::exchange(g_lines, {});
}

/* the engine's messages, and the last of them now */
std::pair<const List*, const Node*> told_so_far()
{
    BYTE* engine = g_hears ? engine::base() : nullptr;
    const List* messages = engine ? &at<List>(engine, messages_address) : nullptr;

    return { messages, messages ? messages->last : nullptr };
}

/*
 * The game's commands to the engine: who they are for. "hear on", a line of
 * our own, has each logged with what the engine tells in answer, and what
 * it tells as it looks after its world ("hear off" ends it).
 */
int __cdecl explain(int id, const char* text, int length)
{
    const auto [messages, told] = told_so_far();

    g_id = id;

    const int result = g_explain(id, text, length);

    if (messages)
    {
        log_line("console: game: {}", line_of(text));
        log_told(*messages, told);
    }

    return result;
}

/*
 * The game speaks to the engine from a thread of its own, which reads no
 * window messages and has the engine look after its world every 0.77 s
 * (USER_Refresh): the lines sent wait for that, and are carried out after it
 * as that thread's.
 */
void __cdecl refresh(DWORD time, int* a, int b)
{
    const auto [messages, told] = told_so_far();

    g_refresh(time, a, b);

    if (messages)
        log_told(*messages, told);

    for (const std::string& line : sent())
        carry_out(g_id, line);
}

LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wp, LPARAM lp)
{
    if (message != WM_COPYDATA)
        return DefWindowProcW(hwnd, message, wp, lp);

    const COPYDATASTRUCT& data = at<COPYDATASTRUCT>(reinterpret_cast<void*>(lp));
    const std::scoped_lock lock(g_lock);

    g_lines.emplace_back(static_cast<const char*>(data.lpData), data.cbData);
    return TRUE;
}

/* the window lines are sent to, and its messages */
void receive()
{
    const WNDCLASSW type = { .lpfnWndProc = procedure, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = window_class };

    RegisterClassW(&type);

    if (!CreateWindowExW(0, window_class, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, type.hInstance, nullptr))
    {
        log_line("console: no window, not there");
        return;
    }

    for (MSG message; GetMessageW(&message, nullptr, 0, 0) > 0;)
        DispatchMessageW(&message);
}

}

void init()
{
    const HMODULE game = reinterpret_cast<HMODULE>(exe);

    g_explain = patch::import(game, "EasyRPG.dll", "?ER_Explain@@YAHHPBDH@Z", explain);
    g_refresh = patch::import(game, "EasyRPG.dll", "?USER_Refresh@@YAXKPAHH@Z", refresh);

    if (g_explain && g_refresh)
        std::thread(receive).detach();
    else
        log_line("console: the game's calls to the engine not found, not there");
}

}
