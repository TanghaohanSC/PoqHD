/*
 * The GPU buffers, alpha where a game buffer is not the key colour. The
 * game's screen has the pixels of the frame it is shown in: it is drawn anew
 * for each, and shown as it is. The others have a whole number of texels a
 * pixel, as many as they are shown with (a window's: at the UI size), so that
 * what the game moves within one, as it scrolls the world, stays as it was
 * drawn.
 *
 * What they hold is kept in memory once it stops changing: the device lost,
 * they are made again from it, as the original's buffers in memory outlived a
 * lost screen. The buffers that change go on (the world, a window in use) the
 * game draws again (repaint).
 */
#pragma once

#include "draw/gpu/device.hpp"

#include <vector>

namespace draw::gpu
{

struct Buffer
{
    Size size = {};             /* the game's */
    float ui = 1;               /* its scale relative to the world's */
    Density density = Density::whole;
    bool live = false;
    bool remade = false;        /* what it holds the game makes again: not kept */
    Tex tex;
    Rect16 covered = {};        /* outside it everything is see-through */
    u32 drawn = 0;              /* the frame (+ 1) it was last drawn into, 0: not yet */

    /* what it holds, as far as it is kept */
    struct
    {
        std::vector<u8> texels;
        int w = 0, h = 0;
        bool now = false;       /* it is what the texture holds */
        u32 asked = 0;          /* the frame (+ 1) the copy on its way was asked for */
        com_ptr<ID3D11Texture2D> copy;
    } kept;
};

extern u32 g_frame;             /* the frame being made, counted */

Buffer& buffer(Buf b);

/* its texture as a target, made (black) if it has none */
Target target_of(Buf b);

void buffer_create(const OpCreate& op);
void buffer_release(Buf b);
void buffer_hold(const OpHold& op);
void buffer_drawn(const Head* h);       /* an operation that draws has been executed */

/* the part of a draw from a buffer where that buffer has anything */
Rect16 drawn_part(const OpDraw& op);

/* r of it as it is (opaque) */
Image buffer_read(Buf b, Rect16 r);
/* all of it, reduced to its game buffer's size */
Image buffer_read_reduced(Buf b);

/* the game's picture is this large, and shown at this size: the buffers at least as sharp as that */
void buffers_scale(Size game, Size shown);

void buffers_keep();            /* once a frame */
void buffers_restore();         /* on a new device */
void buffers_release();

}
