/*
 * The size of the game's picture: POQ.exe's mode switch, which knows only
 * 800x600 in the menus and two sizes in a game, sets PoqHD's.
 */
#pragma once

#include "base/size.hpp"

namespace resolution
{

/* 8K: a texture is at most 8192 wide (Direct3D 10), and the view on a small map goes no further beside it (camera.cpp) */
inline constexpr Size max_size = { 8192, 4320 };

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

/* the primary monitor's size, and its shape: width / height */
Size display_size();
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
 * The choice, kept in ddraw.ini: the game takes its size from the patched
 * instructions each time it sets its mode, entering a game or made to
 * (menus::remake_picture). choose: true if it is another than before.
 */
const Choice& chosen();
bool choose(const Choice& choice);

/* the game sets this display mode: the size chosen is in force */
void mode_set(Size size);

}
