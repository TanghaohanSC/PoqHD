/*
 * PoqHD sound: Mfx.dll, the game's sound library, taken over (mfx.cpp).
 */
#pragma once

#include <windows.h>

namespace sound
{

/* what game (POQ.exe) imports of Mfx.dll made PoqHD's */
void take_mfx(HMODULE game);

}
