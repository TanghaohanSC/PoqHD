/*
 * Mfx.dll, the game's sound library, taken over: what POQ.exe imports of it
 * is PoqHD's (docs/audio.md). Left to Mfx is only the constructor of its
 * configuration, which POQ.exe fills itself.
 */
#pragma once

namespace sound
{

void take_mfx();

}
