/*
 * The operations that draw (ops.hpp: draw .. text) executed into a target: a
 * GPU buffer, or the frame for a route's.
 */
#pragma once

#include "draw/gpu/device.hpp"

#include <optional>

namespace draw::gpu
{

/* what is drawn from */
struct Source
{
    const Tex* tex;
    float w, h;                 /* the texture in the source's game pixels */
    Size size;                  /* the source's own */
    const Tex* outline;         /* what it covers by; null: its own alpha */
    bool self;                  /* it is the target: what the draw reads of it is copied first */
};

/* a buffer, or the picture; nothing: there is none */
std::optional<Source> source_of(Buf buf, Pic pic, const Target& t);

/* s drawn within clip, as m has it; map: the source's pixel under the target's game pixel p = p * (x, y) + (z, w) */
void draw_source(const Target& t, Rect16 clip, Source s, const Mode& m, const Float4& map);

void execute(const Head* h, const Target& t);

/* what the operations after use, kept when the device is lost */
void set_table(const OpTable& op);
void set_light(const OpGrid& op);

void paint_restore();           /* on a new device */
void paint_release();

/* ---- pictures' textures (textures.cpp) ---- */

struct PictureTex
{
    const Tex* tex;             /* its redrawn version's, if it has one (waited for while it is read), else its pixels' */
    const Tex* outline;         /* its pixels', when it covers by them (it meets other pictures as it did); null: by its own alpha (a sprite) */
    Size size;                  /* the picture's */
};

std::optional<PictureTex> picture_texture(Pic pic);
bool picture_redrawn(Pic pic);      /* it is drawn from its redrawn version now */
void pictures_rescale();            /* the packs' redrawn versions kept at another scale now: read again */
void pictures_trim();               /* once a frame: textures not drawn for a while let go when they take too much */
void pictures_release();

/* ---- text (type.cpp) ---- */

void draw_text(const OpText& op, const Target& t);
/* a line of text in light green, em pixels high, in a dark box at x, y of the target */
void draw_label(const Target& t, std::wstring_view text, float x, float y, float em);
void type_release();

}
