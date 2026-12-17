/*
 * The font the game's text is drawn in (DirectWrite): lines laid out with its
 * advances, kerning and the system's fallback fonts, its glyphs rasterised at
 * any size and any position within a pixel.
 *
 * open and measuring on the game thread, layout and raster on the render
 * thread.
 */
#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

namespace draw::font
{

/* the settings' font (text_font, text_weight) found, or one of Windows's; false: none */
bool open();
bool ready();

/* per em: its line above and below the baseline */
struct Metrics
{
    float ascent, descent;
};

Metrics metrics();

/* the height of these characters' ink together, per em; 0: the font has none of them */
float ink_height(std::wstring_view characters);

/* a character's advance at em pixels, below 0: the font has not got it */
float advance(wchar_t ch, float em);

struct Placed
{
    int face;               /* the font it is in: the fallback fonts are faces too */
    std::uint16_t gid;      /* its glyph there */
    int ch;                 /* the character of the text it draws */
    float x, y;             /* its pen from the text's start, y up from the baseline (pixels) */
};

struct Line
{
    std::vector<Placed> glyphs;
    std::vector<float> starts;      /* where each character starts, then the end; none: it could not be laid out */
};

/* text on one line at em pixels */
Line layout(std::wstring_view text, float em);

/* a glyph's coverage: w x h, its top left pixel at left, top from the pen's pixel on the baseline; w 0: no ink */
struct Ink
{
    int w = 0, h = 0, left = 0, top = 0;
    std::vector<std::uint8_t> coverage;
};

/* at em pixels, the pen phase (0..1) of a pixel right of a pixel's left edge */
Ink raster(int face, std::uint16_t gid, float em, float phase);

}
