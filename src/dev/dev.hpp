/*
 * The development build's tools (nothing here is in the release build):
 *
 * - Every picture the menus make is saved once as <game>\hdart_dump\
 *   <hash>_<w>x<h>.png (see-through where it is), the hash its redrawn
 *   version is found by.
 * - With <game>\hdart_lib\libs.txt there (a Lib a line, as Res\ResUI.Lib),
 *   every picture of those files is saved to hdart_lib\<file>\, the sprites'
 *   frames to <file>_g, when the menus make their first picture.
 *
 * Where the game hangs, what it spends its time on, what memory it has:
 * ProcDump, Windows Performance Recorder and VMMap tell, of any build; the
 * ddraw.dll+offsets are in build\dev\ddraw.map.
 */
#pragma once

#include <string>

namespace dev
{

void init();

/* where in which module an address is: "POQ.exe+1A2B" */
std::string place_of(const void* address);

}
