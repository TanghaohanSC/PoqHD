#include "game/files.hpp"

#include "base/files.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/menus.hpp"
#include "game/tables.hpp"
#include "game/thumbs.hpp"

#include <wil/resource.h>

#include <cstdio>
#include <optional>
#include <string>

namespace files
{

namespace
{

using Open = FILE* __cdecl(const char* name, const char* mode);
using Change = std::optional<std::string>(std::string_view name, std::string_view text);

constexpr char key = 0x78;

/* what changes the file with this name; null: nothing */
Change* change_of(const std::string& name)
{
    if (_stricmp(name.c_str(), "DialogInfo.ini") == 0)
        return menus::lay_out;

    return tables::mends(name) ? tables::mend : nullptr;
}

void apply_key(std::string& text)
{
    for (char& c : text)
        c ^= key;
}

/* the file as it is changed, null: as it is */
FILE* changed(const std::filesystem::path& file)
{
    const std::string name = utf8(file.filename().native());
    Change* change = change_of(name);
    auto data = change ? read_file(file) : std::nullopt;

    if (!data)
        return nullptr;

    std::string text(data->begin(), data->end());

    apply_key(text);

    auto result = change(name, text);

    if (!result)
        return nullptr;

    apply_key(*result);

    wil::unique_file temporary(std::tmpfile());

    if (!temporary || std::fwrite(result->data(), 1, result->size(), temporary.get()) != result->size() || std::fflush(temporary.get()) != 0)
    {
        log_line("files: {} could not be written changed, read as it is", name);
        return nullptr;
    }

    std::rewind(temporary.get());
    return temporary.release();
}

/* each module's own fopen goes on to what was there */
template <int Module> Open* g_open;

template <int Module> FILE* __cdecl open(const char* name, const char* mode)
{
    if (name && mode && mode[0] == 'r')
    {
        const std::filesystem::path file = game_path(name);

        if (FILE* f = changed(file))
            return f;

        thumbs::read(file);
    }

    return g_open<Module>(name, mode);
}

template <int Module> void follow(const char* module)
{
    g_open<Module> = patch::import(GetModuleHandleA(module), "api-ms-win-crt-stdio-l1-1-0.dll", "fopen", open<Module>);

    if (!g_open<Module>)
        log_line("files: {}'s fopen not found, its files read as they are", module);
}

}

void init()
{
    follow<0>("POQ.exe");
    follow<1>("EasyRPG.dll");
}

}
