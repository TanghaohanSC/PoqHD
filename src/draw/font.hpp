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

/* the family of the font PoqHD brings (PoqHD\fonts), the text's unless the settings name another */
inline constexpr wchar_t default_family[] = L"LXGW WenKai GB";

/* the settings' font (text_font, text_weight) found among PoqHD's and Windows' fonts, or the next best; false: none */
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

/*
 * The room a punctuation mark takes. A font for Chinese sets its marks
 * (，。：“（) on a whole em, of which the ink takes a quarter. tight: a mark
 * keeps a sixteenth of an em on either side of its ink and no more, as a font
 * does that sets them by their ink (the game's 16 high one: of an ideograph's
 * 14 pixels ， has 3, ： 4, 。 5, （ 6).
 */
enum class Marks : std::uint8_t
{
    whole,
    tight,
};

/* a character's advance at em pixels, below 0: the font has not got it */
float advance(wchar_t ch, float em, Marks marks);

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

/* text on one line at em pixels, its characters as wide as advance() says */
Line layout(std::wstring_view text, float em, Marks marks);

/* a glyph's coverage: w x h, its top left pixel at left, top from the pen's pixel on the baseline; w 0: no ink */
struct Ink
{
    int w = 0, h = 0, left = 0, top = 0;
    std::vector<std::uint8_t> coverage;
};

/* at em pixels, the pen phase (0..1) of a pixel right of a pixel's left edge */
Ink raster(int face, std::uint16_t gid, float em, float phase);

}
