/*
 * The game's text is GBK (code page 936), and its modules take it for the
 * system's ANSI code page: the engine makes UTF-16 of it for its font
 * (MultiByteToWideChar with CP_ACP), splits it with IsDBCSLeadByte and the C
 * runtime's multibyte functions, and gives it to the ANSI window and GDI
 * functions. On a Windows whose language for programs without Unicode is not
 * Chinese (simplified) all of that is garbage.
 *
 * There these functions are replaced for the game's modules (hooks.hpp) by
 * ones that do the same with GBK.
 *
 * Not covered: Chinese typed with an input method comes as WM_CHAR in the
 * system's code page (the game hardly takes any text).
 */
#pragma once

#include "window/hooks.hpp"

#include <span>

namespace gbk
{

/* none: the system's code page is GBK (ddraw.ini's gbk_text: 1 as needed, 0 never, 2 always) */
std::span<const hooks::Replacement> replacements();

}
