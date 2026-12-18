/*
 * The development build's tools (nothing here is in the release build):
 *
 * - With the folder <game>\hdart_dump there, every picture the menus make is
 *   saved in it once as <hash>_<w>x<h>.png (see-through where it is), the
 *   hash its redrawn version is found by.
 * - With <game>\hdart_lib\libs.txt there (a Lib a line, as Res\ResUI.Lib),
 *   every picture of those files is saved to hdart_lib\<file>\, the sprites'
 *   frames to <file>_g, when the menus make their first picture.
 * - Every picture PoqHD reads (draw/xbm.hpp) is painted by Gfx3D as well and
 *   the two compared; with <game>\read_check there, every picture of every
 *   Res\*.lib is, when the menus make their first picture.
 *
 * Where the game hangs, what it spends its time on, what memory it has:
 * ProcDump, Windows Performance Recorder and VMMap tell, of any build; the
 * ddraw.dll+offsets are in build\dev\ddraw.map.
 */
#pragma once

#include "draw/ops.hpp"

#include <windows.h>

#include <span>
#include <string>

namespace dev
{

void init();

/* a w x h picture object's pixels as PoqHD read them (none: not read), against Gfx3D's paint of it */
void read(BYTE* paper, std::span<const draw::u16> px, int w, int h);

/* the part x, y, w, h of an RTBMP: its pixels and its alpha channel as PoqHD read them, against Gfx3D's paint with its alpha */
void read_alpha(BYTE* rtbmp, std::span<const draw::u16> px, std::span<const draw::u8> alpha, int x, int y, int w, int h);

/* where in which module an address is: "POQ.exe+1A2B" */
std::string place_of(const void* address);

}
