/*
 * The GPU buffers: a game buffer's at S texels a pixel (S = K, the world's
 * scale, times its own: a window's is shown at the UI size), alpha where it is
 * not the key colour.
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
    int s = 1;                  /* texels a pixel */
    bool live = false;
    bool remade = false;        /* what it holds the game makes again: not kept */
    Tex tex;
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
void buffer_drawn(Buf b);       /* it has been drawn into */

/* r of it as it is (opaque) */
Image buffer_read(Buf b, Rect16 r);
/* all of it, reduced to its game buffer's size */
Image buffer_read_reduced(Buf b);

/* K for a picture of the game this large shown at this size: the buffers at least as sharp as the screen shows them */
void buffers_scale(Size game, Size shown);

void buffers_keep();            /* once a frame */
void buffers_restore();         /* on a new device */
void buffers_release();

}
