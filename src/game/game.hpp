/*
 * PoqHD taking its place in the game: POQ.exe's code is decrypted by the time
 * it asks for DirectDraw (SteamStub), so it is changed then.
 */
#pragma once

namespace game
{

/* at the first DirectDrawCreate */
void start();

}
