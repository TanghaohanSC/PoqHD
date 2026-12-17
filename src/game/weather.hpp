/*
 * Rain and snow, drawn on the GPU at the display's resolution (weather_hd).
 */
#pragma once

#include <span>

namespace weather
{

/* a rain streak (kind 0, tail to head) or snowflake (kind 1, at head, width its radius), in the game's pixels; as gpu.hlsl reads it */
struct Particle
{
    float tail[2];
    float head[2];
    float width;
    float kind;
    float pad[2];
    float rgba[4];          /* not premultiplied */
};

inline constexpr int max_particles = 8192;      /* of a frame */

void init();

/* the game shows a frame (its thread, as it paints): its particles, until the next frame */
std::span<const Particle> frame();

}
