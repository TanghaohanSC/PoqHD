/*
 * The menus at 16:9.
 *
 * The original shows its menus (every screen outside a game: the main menu,
 * its pages, loading) in an 800x600 display mode. Here they are a 1280x720
 * page: the original's pictures, drawn 1:1, cover the same part of the screen
 * as the UI does in a game at UI size 100, and the GPU draws them (their
 * redrawn versions where there are) and the text at the screen's resolution.
 * A screen of another shape shows the page in the middle.
 *
 * - The mode switch sets the page's size (src/game/resolution.cpp); which mode
 *   the game is in is followed here.
 * - The pages (the full screen dialogs of ini\DialogInfo.ini, which the game
 *   reads once at the start) are laid out for 16:9 (lay_out): a page is
 *   1280x720 and its controls are where the page's layout (pages.hpp) puts
 *   them. The other dialogs the game centres itself.
 * - A page's background is replaced, when the game creates it, by the one made
 *   for the layout (PoqHD\hdart\<hash>_page.png, src/draw/pictures.cpp).
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace menus
{

void init();

/* the menus are shown: the game is in its menu display mode */
bool shown();

/*
 * The game's picture made again at the size set now, as the game does it when
 * its own settings change the mode: the display mode, its buffers, the view of
 * the world, the windows' places. Nothing in the menus: entering a game makes it.
 */
void remake_picture();

/* DialogInfo.ini for the page */
std::optional<std::string> lay_out(std::string_view name, std::string_view text);

/* the game has read that: the dialogs' places are ours */
bool laid_out();

/* a dialog is being made on this thread (its background is loaded within) */
bool creating_dialog();

}
