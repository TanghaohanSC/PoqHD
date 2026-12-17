/*
 * The effects of snd.lib. With the engine's lock held
 * (engine.hpp).
 *
 * A sound is a box of the library: a number of voices played in turn, the
 * k-th the k-th of its waves (over again). A sound whose next voice still
 * plays is not played again, unless forced: that voice starts over.
 */
#pragma once

#include "sound/engine.hpp"

#include <filesystem>

namespace sound::effects
{

/* levels are the game's: 0 to 100, 40 dB; below 0: not heard */
inline constexpr float full_level = 100.0f;

bool load(const std::filesystem::path& library);

bool play(uint32_t box, bool force, bool loop, float level, const std::optional<Direction>& from);
bool adjust(uint32_t box, float level, const std::optional<Direction>& from);      /* its voices that play; false: no such box */
void stop(uint32_t box);
void stop_all();

/* the effects' volume, 0 (nothing heard) to 100 */
void set_volume(int volume);
int volume();

}
