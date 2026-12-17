/*
 * Development: the GPU buffers compared with the game's buffers
 * (docs/architecture.md, 10). Each GPU buffer, reduced to the game's size, is
 * compared with what the game's own drawing left in its buffer: a pixel the
 * game keyed that the GPU covers, or one it drew that the GPU left
 * see-through, or whose colour differs by more than the redrawn pictures and
 * the smooth light explain, counts. A buffer with such pixels, or every one\n * when the file says so (keep), is saved as <game>\poqhd_check\<buffer>_{gpu,game}.png.
 */
#ifdef POQHD_DEV

#include "draw.hpp"

#include <cstdio>
#include <cstdlib>

extern "C" {
#include "core.h"
#include "poqhd.h"
unsigned lodepng_encode32_file(const char* filename, const unsigned char* image, unsigned w, unsigned h);
}

namespace draw::check
{

namespace
{

constexpr int colour_off = 48;      /* a channel this far off (of 255) */

void save(const char* kind, Buf b, int w, int h, const u8* rgba)
{
    char path[MAX_PATH];

    std::snprintf(path, sizeof(path), "%spoqhd_check", g_config.game_path);
    CreateDirectoryA(path, nullptr);
    std::snprintf(path, sizeof(path), "%spoqhd_check\\%04d_%dx%d_%s.png", g_config.game_path, b, w, h, kind);
    lodepng_encode32_file(path, rgba, w, h);
}

}

void compare(Buf b, const u8* gpu, const u16* game, int w, int h, int s, bool keep)
{
    int keyed = 0, bare = 0, colour = 0;

    for (int i = 0; i < w * h; i++)
    {
        const u8* g = gpu + i * 4;
        u16 v = game[i];

        if (v == key565)
        {
            keyed += g[3] >= 128;
            continue;
        }

        if (g[3] < 128)
        {
            bare++;
            continue;
        }

        int r = (v >> 11) * 255 / 31, gg = (v >> 5 & 63) * 255 / 63, bl = (v & 31) * 255 / 31;

        colour += std::abs(r - g[0]) > colour_off || std::abs(gg - g[1]) > colour_off || std::abs(bl - g[2]) > colour_off;
    }

    int off = keyed + bare + colour;

    poqhd_log("check: buffer %d %dx%d at %dx: %.2f%% off (covered where keyed %d, see-through where drawn %d, colour %d)\n", b, w,
        h, s, 100.0 * off / (w * h), keyed, bare, colour);

    if (off * 1000 < w * h && !keep)
        return;

    auto* rgba = static_cast<u8*>(std::malloc(size_t(w) * h * 4));

    if (!rgba)
        return;

    for (int i = 0; i < w * h; i++)
    {
        u16 v = game[i];
        u8* o = rgba + i * 4;

        o[0] = static_cast<u8>((v >> 11) * 255 / 31);
        o[1] = static_cast<u8>((v >> 5 & 63) * 255 / 63);
        o[2] = static_cast<u8>((v & 31) * 255 / 31);
        o[3] = v == key565 ? 0 : 255;
    }

    save("game", b, w, h, rgba);
    save("gpu", b, w, h, gpu);
    std::free(rgba);
}

}

#endif