#include "draw/xbm.hpp"

#include <algorithm>
#include <cstring>

namespace draw::xbm
{

namespace
{

/* RTBMP fields (RTBMP::Build) */
constexpr int alpha_in_runs = 0x56;     /* its alpha channel is in runs */
constexpr int lines = 0x5A;             /* its pixels: each line's offset from here (an int), then the lines */

/*
 * A line of runs, width bytes when full: run(x, from, n) for each run of n
 * bytes that begins at byte x; false: the line is not as expected (a run of
 * nothing, or past the line's end: Gfx3D would not come to an end, or write
 * past it).
 */
template <class Run>
bool walk(const BYTE* line, int width, Run run)
{
    for (int x = 0; x < width;)
    {
        x += at<u16>(line);

        if (x >= width)
            return x == width;

        const int n = at<u16>(line, 2);

        if (n == 0 || n > width - x)
            return false;

        run(x, line + 4, n);
        x += n;
        line += 4 + n;
    }

    return true;
}

/* the line y of runs kept at table (the lines' offsets from it first) */
const BYTE* line_of(const BYTE* table, int y)
{
    return table + at<int>(table, y * 4);
}

std::vector<u16> pixels_in_runs(const BYTE* rtbmp, int w, int h)
{
    const BYTE* table = at<const BYTE*>(rtbmp, lines);

    if (!table)
        return {};

    std::vector<u16> px(static_cast<size_t>(w) * h, key565);

    for (int y = 0; y < h; y++)
    {
        BYTE* row = reinterpret_cast<BYTE*>(&px[static_cast<size_t>(y) * w]);

        if (!walk(line_of(table, y), w * 2, [&](int x, const BYTE* from, int n) { std::memcpy(row + x, from, n); }))
            return {};
    }

    return px;
}

std::vector<u16> pixels_keyed(const BYTE* sbmp, int w, int h)
{
    const BYTE* from = at<const BYTE*>(sbmp, gfx3d::pixels);
    const int pitch = at<int>(sbmp, gfx3d::pitch);
    const u16 key = static_cast<u16>(at<int>(sbmp, gfx3d::trans));

    if (!from || pitch < w * 2)
        return {};

    std::vector<u16> px(static_cast<size_t>(w) * h);

    for (int y = 0; y < h; y++)
    {
        const u16* row = reinterpret_cast<const u16*>(from + static_cast<std::ptrdiff_t>(y) * pitch);

        std::transform(row, row + w, &px[static_cast<size_t>(y) * w], [&](u16 c) { return c == key ? key565 : c; });
    }

    return px;
}

}

std::vector<u16> pixels(BYTE* paper, int w, int h)
{
    if (w <= 0 || h <= 0 || paper[gfx3d::bpp] != 16)
        return {};

    switch (gfx3d::class_of(paper))
    {
    case gfx3d::Class::rtbmp:
        return pixels_in_runs(paper, w, h);

    case gfx3d::Class::sbmp:
        return pixels_keyed(paper, w, h);

    default:
        return {};
    }
}

bool alpha(const BYTE* rtbmp, int x, int y, int w, int h, std::span<u8> to)
{
    const BYTE* data = at<const BYTE*>(rtbmp, gfx3d::alpha_data);
    const int across = gfx3d::width(rtbmp);

    if (!data || x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > across || y + h > gfx3d::height(rtbmp)
        || to.size() < static_cast<size_t>(w) * h)
        return false;

    const bool runs = at<int>(rtbmp, alpha_in_runs) != 0;

    if (runs)
        std::ranges::fill(to, u8(0));

    for (int j = 0; j < h; j++)
    {
        u8* row = &to[static_cast<size_t>(j) * w];

        if (!runs)
        {
            std::copy_n(data + static_cast<size_t>(y + j) * across + x, w, row);
            continue;
        }

        /* the part of each run within x .. x + w */
        const bool whole = walk(line_of(data, y + j), across, [&](int run, const BYTE* from, int n) {
            const int x0 = std::max(run, x), x1 = std::min(run + n, x + w);

            if (x0 < x1)
                std::copy_n(from + (x0 - run), x1 - x0, row + (x0 - x));
        });

        if (!whole)
            return false;
    }

    return true;
}

}
