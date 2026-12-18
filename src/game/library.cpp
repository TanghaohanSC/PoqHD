#include "game/library.hpp"

#include "base/config.hpp"
#include "base/log.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <filesystem>

namespace library
{

namespace
{

using nlohmann::json;

/* the numbers a library has, as the list gives it for each; the game finds a number's library by number / range */
constexpr int range = 262144;

/* as the list names a library: its file from the game's own libraries' folder, without the ending */
constexpr const char* name_in_list = "..\\PoqHD\\poqhd";

/* the list was given to the game with PoqHD's library in it */
std::atomic<bool> g_added;

bool there()
{
    std::error_code error;
    return std::filesystem::is_regular_file(g_config.game / L"PoqHD" / L"poqhd.lib", error);
}

}

bool added()
{
    return g_added;
}

bool lists(std::string_view name)
{
    return std::ranges::equal(name, std::string_view("combination.json"), {}, ::tolower);
}

std::optional<std::string> list(std::string_view, std::string_view text)
{
    if (!there())
    {
        log_line("library: PoqHD\\poqhd.lib is not there, the pictures PoqHD adds are not shown");
        return std::nullopt;
    }

    json libraries = json::parse(text, nullptr, false);

    /* as expected: libraries with a first number each, none where PoqHD's is put */
    const bool expected = libraries.is_array() && std::ranges::all_of(libraries, [](const json& library) {
        const auto least = library.find("min");
        return library.is_object() && least != library.end() && least->is_number_integer() && least->get<int>() / range != first / range;
    });

    if (!expected)
    {
        log_line("library: the game's list of libraries is not as expected, the pictures PoqHD adds are not shown");
        return std::nullopt;
    }

    libraries.push_back({ { "name", name_in_list }, { "min", first }, { "max", range } });
    g_added = true;
    log_line("library: PoqHD's pictures added to the game's {} libraries, from number {}", libraries.size() - 1, first);
    return libraries.dump();
}

}
