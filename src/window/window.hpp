/*
 * The game's window.
 *
 * The game believes it runs in an exclusive full screen mode of its own
 * size (a game's, or the menus' page). The window really is a borderless
 * one covering the monitor, or a normal resizable one (Alt+Enter, or 显示方式
 * in the game's settings); the display keeps its mode, but for its refresh
 * rate where the game's clock is to be locked to it (fit_display). The game's
 * picture is shown in the window as large as it fits (picture), and all the
 * game learns of the mouse and of windows' places is translated into its own
 * pixels (hooks.cpp).
 *
 * Game thread. The render thread (src/draw/gpu/render.cpp) is stopped while the
 * window's size or the mode changes, and is given them when it starts.
 */
#pragma once

#include "base/size.hpp"

#include <windows.h>

namespace window
{

HWND handle();          /* null: none yet */
Size mode();            /* the game's display mode, 0 x 0 before the first */
int depth();            /* its bits a pixel */
Size shown();           /* its picture in the window */

/* the game has its screen (DirectDraw's exclusive mode): its coordinates are translated */
bool active();

/* DirectDraw's SetCooperativeLevel and SetDisplayMode */
void attach(HWND hwnd, bool exclusive);
void set_mode(Size size, int depth);

/* between borderless full screen and a window */
void set_windowed(bool windowed);

/* the display's refresh rate as the pacing setting has it now */
void fit_display();

/* the window procedure the game set (ours is in front of it) */
WNDPROC procedure();
WNDPROC set_procedure(WNDPROC procedure);

/* the mouse at p in the window, where the game is to see it: on its screen, over a scaled window in that window's own pixels */
POINT mouse_in_game(POINT p);

/* points of the real screen on the game's and back, also outside of it */
POINT screen_to_game(POINT p);
POINT game_to_screen(POINT p);

}
