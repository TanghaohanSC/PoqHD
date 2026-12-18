/*
 * The input method, on only where text is typed.
 *
 * The game takes its keys as they are pressed and never turns the input
 * method off: with a Chinese one every key of play also began a word in the
 * input method's window. The window has it only while an edit box that takes
 * text has the keyboard (the UI's focus), and its window is shown under that
 * box; the game placed it in the screen's corner.
 *
 * What is typed with it comes to the game as GBK, as all its text is; the
 * system would give it in its own code page, where that is not Chinese as
 * question marks.
 */
#pragma once

#include <windows.h>

#include <string>

namespace typing
{

void init();

/* the input method as the focus asks for it now (game thread, before it takes its messages) */
void follow();

/* the text an input method has made for the window (WM_IME_COMPOSITION with a result), as the game's */
std::string composed(HWND hwnd);

}
