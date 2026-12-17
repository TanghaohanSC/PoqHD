/*
 * Which operations are worth executing. What an operation draws into a
 * buffer that is then drawn over whole, nothing having read it, is never
 * seen. The game draws so in every frame (its screen cleared and the ground
 * copied onto it, then the lit scene over all of it), and so are all the
 * frames but the newest when the display takes fewer than the game makes.
 */
#pragma once

#include "draw/ops.hpp"

#include <memory>
#include <span>

namespace draw::gpu
{

struct Step
{
    const Head* h;
    bool whole;         /* it leaves nothing of what its buffer held */
    bool needed;        /* a present: it is shown */
};

/*
 * The operations of these chunks in order (until the next call). shown: the
 * last present among them is shown, the others are not; routed: the routed
 * operations of its frame executed before these.
 */
std::span<const Step> plan(std::span<const std::unique_ptr<Chunk>> chunks, bool shown, std::span<const std::byte> routed);

}
