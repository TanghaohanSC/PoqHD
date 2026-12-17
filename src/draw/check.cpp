/*
 * Development: the GPU buffers compared with the game's buffers
 * (docs/architecture.md, 10). Each GPU buffer, reduced to the game's size, is
 * compared with what the game's own drawing left in its buffer: a pixel the
 * game keyed that the GPU covers, or one it drew that the GPU left
 * see-through, or whose colour differs by more than the redrawn pictures and
 * the smooth light explain, counts. A buffer with such pixels, or every one
 * when the file says so (keep), is saved as <game>\poqhd_check\<buffer>_{gpu,game}.png.
 */
#include "draw/draw.hpp"

#include "base/config.hpp"
#include "base/log.hpp"

#include <cstdlib>
#include <format>

namespace draw::check
{

void compare(Buf b, const Image& gpu, const u16* game, bool keep)
{
    constexpr int colour_off = 48;      /* a channel this far off (of 255) */
    Image drawn(gpu.w, gpu.h);          /* the game's */
    int keyed = 0, bare = 0, colour = 0;

    for (int y = 0; y < gpu.h; y++)
    {
        for (int x = 0; x < gpu.w; x++)
        {
            u16 v = *game++;
            Rgb8 c = rgb8(v);
            const u8* g = gpu.at(x, y);
            u8* o = drawn.at(x, y);

            o[0] = c.r;
            o[1] = c.g;
            o[2] = c.b;
            o[3] = v == key565 ? 0 : 255;

            if (v == key565)
                keyed += g[3] >= 128;
            else if (g[3] < 128)
                bare++;
            else
                colour += std::abs(c.r - g[0]) > colour_off || std::abs(c.g - g[1]) > colour_off || std::abs(c.b - g[2]) > colour_off;
        }
    }

    int off = keyed + bare + colour, all = gpu.w * gpu.h;

    log_line("check: buffer {} {}x{}: {:.2f}% off (covered where keyed {}, see-through where drawn {}, colour {})", b, gpu.w, gpu.h,
        100.0 * off / all, keyed, bare, colour);

    if (off * 1000 < all && !keep)
        return;

    std::filesystem::path folder = g_config.game / L"poqhd_check";

    CreateDirectoryW(folder.c_str(), nullptr);
    png_write(folder / std::format(L"{:04}_{}x{}_game.png", b, gpu.w, gpu.h), drawn);
    png_write(folder / std::format(L"{:04}_{}x{}_gpu.png", b, gpu.w, gpu.h), gpu);
}

}
