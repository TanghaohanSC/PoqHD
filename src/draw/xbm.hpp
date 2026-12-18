/*
 * The game's pictures read: what a Gfx3D picture object holds, without its
 * paint (docs/architecture.md, 5).
 *
 * An RTBMP keeps its file's data (an "xbm") as it is. Its pixels are in runs,
 * line by line: a count of bytes that show nothing, a count of bytes of
 * pixels and those pixels, and so on until the line is full. Its alpha
 * channel, if it has one, is a byte a pixel, or in runs of the same form (a
 * byte a pixel, nothing: 0). An SBMP holds the pixels themselves, those of its
 * key colour showing nothing.
 */
#pragma once

#include "draw/gfx3d.hpp"
#include "draw/ops.hpp"

#include <span>
#include <vector>

namespace draw::xbm
{

/* a w x h picture object's pixels (565), key565 where it shows nothing; none: it is not one read here, or not as expected */
std::vector<u16> pixels(BYTE* paper, int w, int h);

/* the part x, y, w, h of an RTBMP's alpha channel as it is now (the game rewrites some); false: it has none, or not as expected */
bool alpha(const BYTE* rtbmp, int x, int y, int w, int h, std::span<u8> to);

}
