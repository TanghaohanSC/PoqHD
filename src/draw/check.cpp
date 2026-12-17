/*
 * Development: the GPU buffers compared with the game's buffers
 * (docs/architecture.md, 10). Each GPU buffer, reduced to the game's size, is
 * compared with what the game's own drawing left in its buffer: a pixel the
 * game keyed that the GPU covers, or one it drew that the GPU left
 * see-through, counts; and a block of pixels of another mean colour: the
 * redrawn pictures and the smooth light change the detail, not the mean. (The
 * world's blocks are all the same, and a tile taken for another is not, even
 * in the dark; the UI's redrawn pictures are a little lighter or darker in
 * places.) A buffer with such pixels, or every one when the file says so
 * (keep), is saved in <game>\poqhd_check as <buffer>_<w>x<h>_{game,gpu}.png.
 */
#include "draw/draw.hpp"

#include "base/config.hpp"
#include "base/log.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <vector>

namespace draw::check
{

void compare(Buf b, const Image& gpu, const u16* game, bool keep)
{
    constexpr int side = 8;             /* a block's */
    constexpr int colour_off = 12;      /* a channel's mean this far off (of 255) */

    struct Block
    {
        int n, off[3];                  /* the pixels both drew, the sum of their differences */
    };

    const int across = (gpu.w + side - 1) / side;
    std::vector<Block> blocks(static_cast<size_t>(across) * ((gpu.h + side - 1) / side));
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
            {
                keyed += g[3] >= 128;
                continue;
            }

            if (g[3] < 128)
            {
                bare++;
                continue;
            }

            Block& block = blocks[static_cast<size_t>(y / side) * across + x / side];

            block.n++;
            block.off[0] += g[0] - c.r;
            block.off[1] += g[1] - c.g;
            block.off[2] += g[2] - c.b;
        }
    }

    for (const Block& block : blocks)
        if (std::ranges::any_of(block.off, [&](int off) { return std::abs(off) > colour_off * block.n; }))
            colour += block.n;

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
