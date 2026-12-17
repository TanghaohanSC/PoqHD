/*
 * The size of the game's picture: POQ.exe's mode switch, which knows only
 * 800x600 in the menus and two sizes in a game, sets PoqHD's.
 */
#pragma once

#include "base/size.hpp"

namespace resolution
{

inline constexpr int max_width = 3200;          /* wider (3840) the camera can not pan left any more */
inline constexpr int max_panel_width = 1920;    /* of the settings panel's sizes */

/* the menus' page (src/game/menus.cpp) */
inline constexpr Size menu_size = { 1280, 720 };

/* the in-game picture's shape */
enum class Aspect : int
{
    custom = -1,    /* width and height as written in ddraw.ini */
    display,        /* the monitor's */
    wide,           /* 16:9 */
    wide_10,        /* 16:10 */
    count,
};

/* what is set: ddraw.ini's aspect, height and ui_size */
struct Choice
{
    Aspect aspect = Aspect::display;
    int height = 0;         /* 0: automatic */
    int ui_size = 100;      /* percent of the share of the screen the UI covers by default; 120: like the 800x600 original */

    bool operator==(const Choice&) const = default;
};

/* the picture of a choice */
Size size_of(const Choice& choice);

/* the in-game width for a shape and height, a multiple of 8 */
int width_for(Aspect aspect, int height);

/* the primary monitor's shape, width / height */
float display_aspect();

/* a UI size on a picture this high, its windows relative to the world: 100 percent cover the same part of any screen */
float ui_scale(int percent, int height);

/* the in-game size from the settings, the mode switch patched; false: POQ.exe is not as expected, its sizes left as they are */
bool init();

/* the picture in the game now, or the last one */
struct Picture
{
    Size size;
    int ui_size;
    float ui_scale;         /* relative to the world */
};

const Picture& in_game();

/*
 * The choice for the next game, kept in ddraw.ini: the game takes its size
 * from the patched instructions each time it enters a game, so a new one
 * applies on loading a save.
 */
const Choice& chosen();
void choose(const Choice& choice);

/* the game sets this display mode: the size chosen is in force */
void mode_set(Size size);

}
