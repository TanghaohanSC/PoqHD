#include "dev/dev.hpp"

#include "base/config.hpp"
#include "base/files.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "dev/console.hpp"
#include "draw/gfx3d.hpp"
#include "draw/pictures.hpp"
#include "draw/xbm.hpp"
#include "game/menus.hpp"

#include <wil/resource.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cwchar>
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

/* ---- PoqHD's reading of a picture against Gfx3D's paint of it ---- */

/* a canvas of PoqHD's own, of one colour: not the game's, not followed */
class Canvas
{
public:
    Canvas(int w, int h, draw::u16 colour) : sbmp(create(w, h)), n(static_cast<size_t>(w) * h)
    {
        if (sbmp && at<draw::u16*>(sbmp, gfx3d::pixels))
            std::ranges::fill(px(), colour);
        else
            n = 0;
    }

    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    ~Canvas()
    {
        if (sbmp)
            gfx3d::destroy(sbmp);
    }

    std::span<draw::u16> px() const { return { at<draw::u16*>(sbmp, gfx3d::pixels), n }; }

    /* the picture painted onto it by Gfx3D, its top left at x, y */
    void paint(BYTE* paper, int x, int y, DWORD flags) const
    {
        constexpr int slot = 0x10 / 4;      /* Paint(dst, x, y, flags, clip) */
        gfx3d::Inside in;

        if (n)
            call_virtual<int>(paper, slot, sbmp, x, y, flags, static_cast<void*>(nullptr));
    }

private:
    static BYTE* create(int w, int h)
    {
        using Create = BYTE* __cdecl(int w, int h);
        static Create* const original = gfx3d::original<Create>("?CreateSbmp@@YAPAVSBMP@@HH@Z");

        return original(w, h);
    }

    BYTE* sbmp;
    size_t n;
};

/* what was compared, and what was not the same */
struct Compared
{
    std::atomic<int> pictures = 0, differing = 0, alphas = 0, alphas_differing = 0;
    std::atomic<int> alpha_off = 0;     /* the largest difference of an alpha that counts as the same */
    std::atomic<int> left_out = 0;      /* pixels at the end of a stretch Gfx3D does not draw (an alpha channel in runs) */
    std::atomic<int> told = 0;

    bool tell() { return told++ < 40; }

    std::string words() const
    {
        return std::format("{} pictures read, {} not as Gfx3D paints them; {} with alpha, {} not as painted (the others within {} of 255,"
                           " {} pixels at the end of a stretch left out by Gfx3D)",
            pictures.load(), differing.load(), alphas.load(), alphas_differing.load(), alpha_off.load(), left_out.load());
    }
};

Compared g_compared;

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

        const std::vector<draw::u16> px = draw::xbm::pixels(paper, w, h);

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

    bool there() const
    {
        std::error_code error;

        return is_directory(path, error);
    }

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
 * animation. xbm(data, frame) for each picture's data, frame: a group's.
 */
template <class Xbm>
void each_xbm(std::span<BYTE> lib, Xbm& xbm)
{
    for (DWORD i = 0, n = at<DWORD>(lib.data(), 0x10); i < n && 0x108 + i * 8 <= lib.size(); i++)
    {
        const DWORD offset = at<DWORD>(lib.data(), 0x100 + i * 8), size = at<DWORD>(lib.data(), 0x104 + i * 8);

        if (offset > lib.size() || size > lib.size() - offset || size < 0x40)
            continue;

        const std::span entry = lib.subspan(offset, size);
        const std::string_view kind(reinterpret_cast<const char*>(entry.data()), 8);

        if (kind.starts_with("Lib ") && size >= 0x100)
            each_xbm(entry, xbm);
        else if (kind.starts_with(std::string_view("xbm\0", 4)))
            xbm(entry.data(), false);
        else if (kind == "xbmgroup")
            for (DWORD j = 0, frames = at<DWORD>(entry.data(), 0x10); j < frames && 0x1C + j * 4 <= entry.size(); j++)
                if (const DWORD frame = at<DWORD>(entry.data(), 0x18 + j * 4); frame + 0x40 <= entry.size())
                    xbm(entry.data() + frame, true);
    }
}

/* picture(paper, frame) for each picture of a Lib file, made as the game makes it; false: it is no Lib */
template <class Picture>
bool each_picture(const Path& file, Picture picture)
{
    static CreateXBmp* const create = gfx3d::original<CreateXBmp>(create_name);
    auto lib = read_file(file);

    if (!lib || lib->size() < 0x100 || std::string_view(reinterpret_cast<char*>(lib->data()), 4) != "Lib ")
        return false;

    auto made = [&](BYTE* xbm, bool frame) {
        BYTE* paper = nullptr;

        if (!create(xbm, &paper) || !paper)
            return;

        picture(paper, frame);
        gfx3d::destroy(paper);
    };

    each_xbm(std::span(*lib), made);
    return true;
}

void save_libraries()
{
    const Path folder = g_config.game / L"hdart_lib";
    std::ifstream list(folder / L"libs.txt");

    for (std::string line; std::getline(list, line);)
    {
        if (line.empty())
            continue;

        const Path file = g_config.game / decode(line, code_page_utf8);
        Folder pictures(folder / file.filename()), frames((folder / file.filename()).native() + L"_g");

        if (each_picture(file, [&](BYTE* paper, bool frame) { (frame ? frames : pictures).save(paper); }))
            log_line("dev: {}: {} pictures saved", line, pictures.count() + frames.count());
        else
            log_line("dev: {} is no Lib", line);
    }
}

/* every picture of the game's Libs read by PoqHD and painted by Gfx3D */
void check_libraries()
{
    std::error_code error;

    if (!exists(g_config.game / L"read_check", error))
        return;

    for (const auto& f : std::filesystem::directory_iterator(g_config.game / L"Res", error))
    {
        if (!f.is_regular_file(error) || _wcsicmp(f.path().extension().c_str(), L".lib") != 0)
            continue;

        const int pictures = g_compared.pictures, differing = g_compared.differing, alphas = g_compared.alphas,
                  alphas_differing = g_compared.alphas_differing;

        const bool lib = each_picture(f.path(), [](BYTE* paper, bool) {
            const int w = gfx3d::width(paper), h = gfx3d::height(paper);

            if (w <= 0 || h <= 0 || w > 4096 || h > 4096)
                return;

            const std::vector<draw::u16> px = draw::xbm::pixels(paper, w, h);
            std::vector<draw::u8> alpha(static_cast<size_t>(w) * h);

            read(paper, px, w, h);

            if (!px.empty() && draw::xbm::alpha(paper, 0, 0, w, h, alpha))
                read_alpha(paper, px, alpha, 0, 0, w, h);
        });

        if (lib)
            log_line("dev: {}: {} pictures read, {} not as Gfx3D paints them; {} with alpha, {} not as painted",
                utf8(f.path().filename().native()), g_compared.pictures - pictures, g_compared.differing - differing,
                g_compared.alphas - alphas, g_compared.alphas_differing - alphas_differing);
        else
            log_line("dev: {} is no Lib", utf8(f.path().filename().native()));
    }

    log_line("dev: all Libs: {}", g_compared.words());
    remove(g_config.game / L"read_check", error);
}

int __cdecl create_xbmp(void* data, BYTE** paper)
{
    static Folder dump(g_config.game / L"hdart_dump");
    static const bool dumped = dump.there();        /* asked for by the folder */
    static std::once_flag libraries;
    const int result = g_create(data, paper);

    if (result && *paper && menus::shown())
    {
        if (dumped)
            dump.save(*paper);
        std::call_once(libraries, [] {
            save_libraries();
            check_libraries();
        });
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

void read(BYTE* paper, std::span<const draw::u16> px, int w, int h)
{
    if (w <= 0 || h <= 0)
        return;

    Canvas canvas(w, h, draw::key565);

    canvas.paint(paper, 0, 0, 0);

    const std::span painted = canvas.px();

    if (painted.empty())
        return;

    g_compared.pictures++;

    if (std::ranges::equal(px, painted))
        return;

    g_compared.differing++;

    if (!g_compared.tell())
        return;

    if (px.empty())
    {
        log_line("dev: a {}x{} picture (vtable {}) is not read", w, h, gfx3d::vtbl(paper));
        return;
    }

    const size_t first = std::ranges::mismatch(px, painted).in1 - px.begin();
    size_t n = 0;

    for (size_t i = 0; i < px.size(); i++)
        n += px[i] != painted[i];

    log_line("dev: a {}x{} picture (vtable {}) is not read as Gfx3D paints it: {} pixels, the first at {},{} read {:04X} painted {:04X}", w, h,
        gfx3d::vtbl(paper), n, first % w, first / w, px[first], painted[first]);
}

/*
 * Gfx3D's paint with the alpha channel (0x100) on black and on white tells
 * the alpha it blended with to about a 565 step, from green: 63 * (256 -
 * alpha) / 256 comes through. It blends 4 pixels at a time with all 8 bits
 * (MMX); the rest of a stretch of pixels (up to 3 at its end) with the upper
 * 4 bits when the alpha is a byte a pixel, and not at all when it is in runs.
 */
void read_alpha(BYTE* rtbmp, std::span<const draw::u16> px, std::span<const draw::u8> alpha, int x, int y, int w, int h)
{
    constexpr int same = 24;
    constexpr int in_runs = 0x56;       /* RTBMP: its alpha channel is in runs */
    const bool runs = at<int>(rtbmp, in_runs) != 0;

    /* which pixels Gfx3D leaves out is known of whole lines only */
    if (runs && (x != 0 || w != gfx3d::width(rtbmp)))
        return;

    Canvas black(w, h, 0), white(w, h, 0xFFFF);

    black.paint(rtbmp, -x, -y, 0x100);
    white.paint(rtbmp, -x, -y, 0x100);

    const std::span on_black = black.px(), on_white = white.px();

    if (on_black.empty() || on_white.empty())
        return;

    int off = 0, most = 0, left_out = 0;
    size_t first = 0;

    auto nothing = [&](size_t i) { return on_black[i] == 0 && on_white[i] == 0xFFFF; };
    auto shows = [&](size_t i) { return px[i] != draw::key565 && alpha[i] != 0; };

    auto differs = [&](size_t i) {
        if (!off++)
            first = i;
    };

    for (int j = 0; j < h; j++)
        for (int i = 0; i < w;)
        {
            const size_t here = static_cast<size_t>(j) * w + i;

            /* nothing where it has no pixel, whatever its alpha there; next to nothing where its alpha is 0 */
            if (!shows(here))
            {
                if (px[here] == draw::key565 ? !nothing(here) : (on_white[here] >> 5 & 63) - (on_black[here] >> 5 & 63) < 60)
                    differs(here);

                i++;
                continue;
            }

            int n = 1;

            while (i + n < w && shows(here + n))
                n++;

            const int rest = runs ? n % 4 : 0;

            for (int k = 0; k < n; k++)
            {
                if (k >= n - rest)
                {
                    left_out++;

                    if (!nothing(here + k))
                        differs(here + k);

                    continue;
                }

                const int through = (on_white[here + k] >> 5 & 63) - (on_black[here + k] >> 5 & 63);
                const int d = std::abs(alpha[here + k] - std::clamp(256 - (through * 256 + 31) / 63, 0, 255));

                if (d > same)
                    differs(here + k);
                else
                    most = std::max(most, d);
            }

            i += n;
        }

    g_compared.alphas++;
    g_compared.left_out += left_out;

    for (int was = g_compared.alpha_off; most > was && !g_compared.alpha_off.compare_exchange_weak(was, most);)
        ;

    if (!off)
        return;

    g_compared.alphas_differing++;

    if (g_compared.tell())
        log_line("dev: the part {},{} {}x{} of a picture's alpha ({}) is not read as Gfx3D paints with it: {} pixels, the first at {},{}"
                 " read {} (pixel {:04X}), on black {:04X} on white {:04X}",
            x, y, w, h, runs ? "in runs" : "a byte a pixel", off, first % w, first / w, alpha[first], px[first], on_black[first],
            on_white[first]);
}

void init()
{
    g_create = patch::import(reinterpret_cast<HMODULE>(exe), "Gfx3D.dll", create_name, create_xbmp);
    console::init();
}

}
