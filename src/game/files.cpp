#include "game/files.hpp"

#include "base/files.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "game/library.hpp"
#include "game/menus.hpp"
#include "game/scenes.hpp"
#include "game/tables.hpp"
#include "game/texts.hpp"
#include "game/thumbs.hpp"

#include <wil/resource.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <optional>
#include <string>

namespace files
{

namespace
{

using Open = FILE* __cdecl(const char* name, const char* mode);
/* a stream's file (std::ifstream) is opened by this of the C++ library, with the stream's mode (std::ios_base::openmode) */
using OpenStream = FILE* __cdecl(const char* name, int mode, int protection);

constexpr const char* open_stream_name = "?_Fiopen@std@@YAPAU_iobuf@@PBDHH@Z";
constexpr int stream_in = 1, stream_out = 2, stream_binary = 0x20;

/* what changes a file, read as text: under the key the game's settings and tables are kept by, or plain */
struct Change
{
    std::optional<std::string> (*make)(std::string_view name, std::string_view text);
    bool keyed;
};

constexpr char key = 0x78;

/* what changes the file with this name; none: nothing */
Change change_of(const std::string& name)
{
    if (_stricmp(name.c_str(), "DialogInfo.ini") == 0)
        return { menus::lay_out, true };

    if (tables::mends(name))
        return { tables::mend, true };

    if (scenes::mends(name))
        return { scenes::mend, false };

    if (library::lists(name))
        return { library::list, false };

    if (texts::mends(name))
        return { texts::mend, false };

    return {};
}

void apply_key(std::string& text)
{
    for (char& c : text)
        c ^= key;
}

/*
 * The file as it is changed, null: as it is. Read as the game asked to read
 * it: as text (its plain files: a line's end is \n to it) or as it is.
 */
FILE* changed(const std::filesystem::path& file, bool as_text)
{
    const std::string name = utf8(file.filename().native());
    const Change change = change_of(name);
    auto data = change.make ? read_file(file) : std::nullopt;

    if (!data)
        return nullptr;

    std::string text(data->begin(), data->end());

    if (change.keyed)
        apply_key(text);

    auto result = change.make(name, text);

    if (!result)
        return nullptr;

    if (change.keyed)
        apply_key(*result);

    wil::unique_file temporary(std::tmpfile());

    if (!temporary || std::fwrite(result->data(), 1, result->size(), temporary.get()) != result->size() || std::fflush(temporary.get()) != 0)
    {
        log_line("files: {} could not be written changed, read as it is", name);
        return nullptr;
    }

    std::rewind(temporary.get());

    if (as_text)
        _setmode(_fileno(temporary.get()), _O_TEXT);

    return temporary.release();
}

/* each module's own fopen goes on to what was there */
template <int Module> Open* g_open;

template <int Module> FILE* __cdecl open(const char* name, const char* mode)
{
    if (name && mode && mode[0] == 'r')
    {
        const std::filesystem::path file = game_path(name);

        if (FILE* f = changed(file, !std::strchr(mode, 'b')))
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

OpenStream* g_open_stream;

FILE* __cdecl open_stream(const char* name, int mode, int protection)
{
    if (name && (mode & stream_in) && !(mode & stream_out))
        if (FILE* f = changed(game_path(name), !(mode & stream_binary)))
            return f;

    return g_open_stream(name, mode, protection);
}

}

void init()
{
    follow<0>("POQ.exe");
    follow<1>("EasyRPG.dll");

    g_open_stream = patch::import(GetModuleHandleA("POQ.exe"), "MSVCP140.dll", open_stream_name, open_stream);

    if (!g_open_stream)
        log_line("files: POQ.exe's streams not found, their files read as they are");
}

}
