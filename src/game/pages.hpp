/*
 * The pages laid out for 16:9: the 800x600 picture cut into blocks (around
 * the controls, each with what is painted under it), each moved to its place
 * on the 1280x720 page. A control goes with the first block its top left is
 * in. The page's background is made the same way (hdart/relayout.py reads
 * these tables): the picture's blocks as they are, its bands repeated across
 * the page, the rest painted.
 */
#pragma once

#include <span>
#include <string_view>

namespace menus
{

enum class Part
{
    picture,        /* of the picture, as it is */
    band,           /* across the page: its picture repeated */
    controls,       /* only controls: what is under them is painted */
};

struct Block
{
    short x0, y0, x1, y1;       /* in the 800x600 page */
    short dx, dy;               /* moved by */
    Part part;
};

/* the main menu: three rows of three, spread over the page as the original spreads them over 800 */
inline constexpr Block main_menu[] = {
    {   0,   0, 800,  55,   0,   0, Part::band },       /* top */
    {   0,  55, 340, 245,   0,   0, Part::picture },    /* 单人游戏, 火, upper left gem */
    { 340,  55, 480, 245, 240,   0, Part::picture },    /* 龙 */
    { 480,  55, 800, 245, 480,   0, Part::picture },    /* 多人游戏, 木, upper right gem */
    {   0, 245, 236, 375,   0,  60, Part::picture },    /* 武 */
    { 236, 245, 577, 375, 240,  60, Part::picture },    /* 功能设定, 土 */
    { 577, 245, 800, 375, 480,  60, Part::picture },    /* 雀 */
    {   0, 375, 325, 545,   0, 120, Part::picture },    /* 制作群, 金, lower left gem */
    { 325, 375, 488, 545, 240, 120, Part::picture },    /* 虎 */
    { 488, 375, 800, 545, 480, 120, Part::picture },    /* 退出, 水, lower right gem */
    {   0, 545, 400, 600,   0, 120, Part::band },       /* bottom */
    { 400, 545, 800, 600, 480, 120, Part::band },       /* its right half: the version */
};

/*
 * The pages framed by two dragons or two phoenixes: the frame's halves apart,
 * the buttons (framed pictures that cover what is under them) and their
 * animations in the middle, on stone.
 */
inline constexpr Block framed[] = {
    { 205,  63, 600, 537, 240,  60, Part::controls },   /* the middle, before the halves */
    {   0,   0, 800,  63,   0,   0, Part::band },       /* top: key pattern, marble, carved moulding */
    {   0,  63, 400, 537,   0,  60, Part::picture },    /* left half */
    { 400,  63, 800, 537, 480,  60, Part::picture },    /* right half */
    {   0, 537, 400, 600,   0, 120, Part::band },       /* bottom */
    { 400, 537, 800, 600, 480, 120, Part::band },
};

/* the title page: the logo on black between the bands */
inline constexpr Block logo[] = {
    {   0,   0, 800,  61,   0,   0, Part::band },       /* its edge reaches into row 60 at 499..563 */
    {   0,  61, 800, 541, 240,  60, Part::picture },
    {   0, 541, 800, 600,   0, 120, Part::band },
};

/* the credits: a painted room on black between the bands (each with the black strip next to it), the credits on it */
inline constexpr Block credits[] = {
    {   0,   0, 800,  64,   0,   0, Part::band },
    {   0,  64, 800, 538, 240,  60, Part::picture },
    {   0, 538, 800, 600,   0, 120, Part::band },
};

struct Page
{
    std::string_view dialog;            /* its section's name starts with */
    std::span<const Block> blocks;
};

inline constexpr Page pages[] = {
    { "JM011_", logo },                 /* 扉页 */
    { "JM01_", main_menu },
    { "JM02_", framed },                /* single player: dragons */
    { "JM30_", framed },                /* options: phoenixes */
    { "JM33_", credits },
};

}
