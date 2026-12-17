/*
 * Saving, the game paints its view into a buffer and shrinks it to a 132x100
 * picture (0x1324B0, called at 0xF9D6B), which it writes beside the save as
 * System\<folder>\<name>_NN.scn (SBMP::SaveToXBmpFile); the load and save
 * dialogs read it back (CreateXBmp) and show it.
 *
 * - The picture is the middle of the view at its own shape (132:100). The game
 *   squeezed the whole view into it: right at 800x600, a wide screen came out
 *   squashed.
 * - The same part of the view as the GPU drew it (the world's scale, the
 *   redrawn pictures, its own light) is read back. Reduced to the size the
 *   dialogs show the picture at, it is written beside it as
 *   <name>_NN.scn.<hash>.png, hash being that of the picture the dialogs will
 *   read: the PNG is that picture's and no other's (a save written over without
 *   it is not shown with an old one).
 * - A dialog reading a .scn (game/files.hpp) makes the PNG beside it with its
 *   picture's hash that picture's redrawn version (pictures::redrawn_file).
 * - Saving over a save deletes the old PNGs; deleting one (the dialogs' 删除,
 *   DeleteFileA on each of its files) deletes them with its .scn.
 */
#include "game/thumbs.hpp"

#include "base/files.hpp"
#include "base/log.hpp"
#include "base/patch.hpp"
#include "base/text.hpp"
#include "draw/draw.hpp"
#include "draw/gfx3d.hpp"
#include "draw/pictures.hpp"
#include "game/resolution.hpp"
#include "window/window.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace thumbs
{

namespace
{

constexpr DWORD make_call = 0xF9D6B;    /* the call (through a thunk) that makes it while saving */
constexpr DWORD make_target = 0x1324B0;
constexpr DWORD buffer_at = 0x226178;   /* the buffer the view is painted into */
constexpr DWORD views_at = 0x262C48;    /* the views: +4 the world's (+34h, +5Ch set while there is one) */
constexpr DWORD paint_view = 0x6AF30;   /* a method of the views': the world painted into a buffer */
constexpr int stretch_slot = 0x1C / 4;  /* DBUF::StretchPaint */
constexpr int save_slot = 0x40 / 4;     /* SBMP::SaveToXBmpFile */

constexpr Size size = { 132, 100 };
constexpr int max_scale = 6;

using Path = std::filesystem::path;
using Save = LONG __thiscall(BYTE* self, const char* name);
using Delete = BOOL WINAPI(const char* name);

Save* g_save;
Delete* g_delete;

/* the thumbnail made, until it is written: what its redrawn version is read from */
struct Pending
{
    BYTE* made;
    BYTE* view;             /* the buffer the view is painted into */
    RECT part;
};

Pending g_pending;

/* the size the dialogs show it at: screen pixels a pixel, rounded up */
int scale_shown()
{
    float shown = static_cast<float>(window::shown().h);
    float in_game = window::mode().h ? shown / window::mode().h * resolution::in_game().ui_scale : 1.0f;
    float menus = shown / resolution::menu_size.h;

    return std::clamp(static_cast<int>(std::ceil(std::max(in_game, menus) - 0.05f)), 2, max_scale);
}

/* ---- the files ---- */

struct Redrawn
{
    std::uint32_t hash;
    Path file;
};

/* the PNGs beside a .scn */
std::vector<Redrawn> redrawn_of(const Path& scn)
{
    constexpr size_t hash_digits = 8;
    std::vector<Redrawn> found;
    std::wstring start = scn.filename().native() + L'.';
    std::error_code error;

    for (std::filesystem::directory_iterator file(scn.parent_path(), error), end; !error && file != end; file.increment(error))
    {
        std::wstring name = file->path().filename().native();
        wchar_t* rest;

        if (_wcsnicmp(name.c_str(), start.c_str(), start.size()) != 0)
            continue;

        auto hash = static_cast<std::uint32_t>(std::wcstoul(name.c_str() + start.size(), &rest, 16));

        if (hash && rest == name.c_str() + start.size() + hash_digits && _wcsicmp(rest, L".png") == 0)
            found.push_back({ hash, file->path() });
    }

    return found;
}

/* the full path of a .scn; empty: the file is not one */
Path scn_of(const Path& file)
{
    std::error_code error;

    return _wcsicmp(file.extension().c_str(), L".scn") == 0 ? std::filesystem::absolute(file, error) : Path();
}

void delete_redrawn(const Path& scn)
{
    for (const Redrawn& r : redrawn_of(scn))
        DeleteFileW(r.file.c_str());
}

/* a save deleted */
BOOL WINAPI delete_file(const char* name)
{
    BOOL deleted = g_delete(name);
    DWORD error = GetLastError();

    if (Path scn = scn_of(game_path(name)); !scn.empty())
        delete_redrawn(scn);

    SetLastError(error);
    return deleted;
}

/* ---- a thumbnail made ---- */

/* written: its redrawn version drawn beside it */
LONG __thiscall save(BYTE* self, const char* name)
{
    LONG result = g_save(self, name);

    if (self != g_pending.made)
        return result;

    Pending made = std::exchange(g_pending, {});
    Path scn = scn_of(game_path(name));

    if (scn.empty())
        return result;

    /* the ones of the save written over */
    delete_redrawn(scn);

    /* the picture as the dialogs will read it */
    auto data = read_file(scn);

    if (std::uint32_t hash = data ? draw::pictures::hash_of_xbm(data->data()) : 0)
        draw::shot(made.view, made.part, hash, scale_shown(), scn.native() + std::format(L".{:08X}.png", hash));

    return result;
}

BYTE* __cdecl make()
{
    BYTE* views = exe + views_at;
    BYTE* world = at<BYTE*>(views, 4);

    g_pending = {};

    if (!world || !at<int>(world, 0x5C) || !at<int>(world, 0x34))
        return nullptr;

    BYTE* view = at<BYTE*>(exe, buffer_at);

    exe_function<void __thiscall(BYTE*, BYTE*)>(paint_view)(views, view);

    auto create = reinterpret_cast<BYTE*(__cdecl*)(int, int)>(GetProcAddress(gfx3d::g_module, "?CreateSbmp@@YAPAVSBMP@@HH@Z"));
    BYTE* picture = create(size.w, size.h);

    if (!picture)
        return nullptr;

    /* the middle of the view at the picture's shape */
    Size all = { gfx3d::width(view), gfx3d::height(view) }, part = all;

    if (all.w * size.h > all.h * size.w)
        part.w = (all.h * size.w + size.h / 2) / size.h;
    else
        part.h = (all.w * size.h + size.w / 2) / size.w;

    int x = (all.w - part.w) / 2, y = (all.h - part.h) / 2;

    call_virtual<int>(view, stretch_slot, picture, 0, 0, size.w, size.h, x, y, DWORD(0), part.w, part.h, static_cast<void*>(nullptr));

    /* its writing watched */
    if (!g_save)
        g_save = patch::pointer(&at<void**>(picture)[save_slot], save);

    g_pending = { picture, view, { x, y, x + part.w, y + part.h } };
    return picture;
}

}

void taken(Image view, std::uint32_t hash, int scale, const Path& png)
{
    std::thread([view = std::move(view), hash, scale, png] {
        int k = std::min(scale, view.h / size.h);

        if (k < 1)
            return;

        /* written beside it, then put in its place: a dialog reading it meanwhile never finds part of it */
        Path part = png.native() + L".tmp";
        bool written = png_write(part, reduced(view, { size.w * k, size.h * k })) &&
            MoveFileExW(part.c_str(), png.c_str(), MOVEFILE_REPLACE_EXISTING);

        if (written)
            draw::pictures::redrawn_file(hash, png);
        else
            DeleteFileW(part.c_str());

        log_line("thumb: {} {}", utf8(png.filename().native()), written ? "written" : "could not be written");
    }).detach();
}

void read(const Path& file)
{
    Path scn = scn_of(file);

    if (scn.empty())
        return;

    for (const Redrawn& r : redrawn_of(scn))
        draw::pictures::redrawn_file(r.hash, r.file);
}

void init()
{
    BYTE* call = exe + make_call;

    if (call[0] != 0xE8 || patch::jump_target(call + 5 + at<int>(call, 1)) != exe + make_target || !gfx3d::g_module)
    {
        log_line("thumb: not where expected, left as the game's");
        return;
    }

    g_delete = patch::import(reinterpret_cast<HMODULE>(exe), "KERNEL32.dll", "DeleteFileA", delete_file);

    if (!g_delete)
        log_line("thumb: DeleteFileA import not found, a deleted save's redrawn thumbnails stay");

    patch::rel32(call, make);
}

}
