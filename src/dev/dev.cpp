#include "dev/dev.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "draw/gfx3d.hpp"
#include "draw/pictures.hpp"
#include "game/menus.hpp"

#include <wil/resource.h>

#include <format>
#include <fstream>
#include <mutex>
#include <span>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dev
{

namespace
{

using Path = std::filesystem::path;
using CreateXBmp = int __cdecl(void* data, BYTE** paper);

constexpr const char* create_name = "?CreateXBmp@@YAHPAXAAPAVVPaper@@@Z";

CreateXBmp* g_create;       /* what the game's import went to */

/* pictures saved in a folder, each once */
class Folder
{
public:
    explicit Folder(Path path) : path(std::move(path)) {}

    void save(BYTE* paper)
    {
        const int w = gfx3d::width(paper), h = gfx3d::height(paper);

        if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
            return;

        const std::vector<draw::u16> px = draw::pictures::pixels_of(paper, w, h);

        if (px.empty())
            return;

        const draw::u32 hash = draw::pictures::hash_of(px, w, h);

        {
            std::lock_guard lock(mutex);

            if (!saved.insert(hash).second)
                return;
        }

        Image image(w, h);
        std::uint8_t* to = image.px.data();

        for (draw::u16 c : px)
        {
            *to++ = static_cast<std::uint8_t>((c >> 11 & 31) * 255 / 31);
            *to++ = static_cast<std::uint8_t>((c >> 5 & 63) * 255 / 63);
            *to++ = static_cast<std::uint8_t>((c & 31) * 255 / 31);
            *to++ = c == draw::key565 ? 0 : 255;
        }

        std::error_code error;

        create_directories(path, error);
        png_write(path / std::format(L"{:08X}_{}x{}.png", hash, w, h), image);
    }

    size_t count() const { return saved.size(); }

private:
    Path path;
    std::mutex mutex;
    std::unordered_set<draw::u32> saved;
};

/* ---- a Lib's pictures ---- */

/*
 * "Lib 1.01": +10h the entries' count, +100h each one's offset and size. An
 * entry is a picture ("xbm"), a group of them ("xbmgroup", the sprites: +10h
 * the frames' count, +18h their offsets), another Lib, or a table of an
 * animation.
 */
class Library
{
public:
    Library(const Path& folder) : pictures(folder), frames(folder.native() + L"_g") {}

    void save(std::span<BYTE> lib)
    {
        for (DWORD i = 0, n = at<DWORD>(lib.data(), 0x10); i < n && 0x108 + i * 8 <= lib.size(); i++)
        {
            const DWORD offset = at<DWORD>(lib.data(), 0x100 + i * 8), size = at<DWORD>(lib.data(), 0x104 + i * 8);

            if (offset > lib.size() || size > lib.size() - offset || size < 0x40)
                continue;

            const std::span entry = lib.subspan(offset, size);
            const std::string_view kind(reinterpret_cast<const char*>(entry.data()), 8);

            if (kind.starts_with("Lib ") && size >= 0x100)
                save(entry);
            else if (kind == "xbmgroup")
                save_frames(entry);
            else if (kind.starts_with(std::string_view("xbm\0", 4)))
                save_picture(entry.data(), pictures);
        }
    }

    size_t count() const { return pictures.count() + frames.count(); }

private:
    void save_frames(std::span<BYTE> group)
    {
        for (DWORD i = 0, n = at<DWORD>(group.data(), 0x10); i < n && 0x1C + i * 4 <= group.size(); i++)
            if (const DWORD offset = at<DWORD>(group.data(), 0x18 + i * 4); offset + 0x40 <= group.size())
                save_picture(group.data() + offset, frames);
    }

    /* read as the game does: the hash is the one its picture will have */
    void save_picture(BYTE* xbm, Folder& to)
    {
        static CreateXBmp* const create = gfx3d::original<CreateXBmp>(create_name);
        BYTE* paper = nullptr;

        if (!create(xbm, &paper) || !paper)
            return;

        to.save(paper);
        gfx3d::destroy(paper);
    }

    Folder pictures, frames;
};

void save_libraries()
{
    const Path folder = g_config.game / L"hdart_lib";
    std::ifstream list(folder / L"libs.txt");

    for (std::string line; std::getline(list, line);)
    {
        if (line.empty())
            continue;

        const Path file = g_config.game / decode(line, code_page_utf8);
        auto lib = read_file(file);

        if (!lib || lib->size() < 0x100 || std::string_view(reinterpret_cast<char*>(lib->data()), 4) != "Lib ")
        {
            log_line("dev: {} is no Lib", line);
            continue;
        }

        Library library(folder / file.filename());

        library.save(*lib);
        log_line("dev: {}: {} pictures saved", line, library.count());
    }
}

int __cdecl create_xbmp(void* data, BYTE** paper)
{
    static Folder dump(g_config.game / L"hdart_dump");
    static std::once_flag libraries;
    const int result = g_create(data, paper);

    if (result && *paper && menus::shown())
    {
        dump.save(*paper);
        std::call_once(libraries, save_libraries);
    }

    return result;
}

}

std::string place_of(const void* address)
{
    HMODULE module;
    wchar_t name[MAX_PATH];

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<const wchar_t*>(address), &module))
        return std::format("{}", address);

    const Path file = std::wstring_view(name, GetModuleFileNameW(module, name, std::size(name)));

    return std::format("{}+{:X}", utf8(file.filename().native()), static_cast<const BYTE*>(address) - reinterpret_cast<const BYTE*>(module));
}

void init()
{
    g_create = patch::import(reinterpret_cast<HMODULE>(exe), "Gfx3D.dll", create_name, create_xbmp);
}

}
