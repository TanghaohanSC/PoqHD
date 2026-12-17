/*
 * Pictures: what the game draws from that is not a buffer (its RTBMPs and
 * SBMPs as loaded, glyphs, a picture it builds), by their pixels, with their
 * redrawn versions.
 *
 * An entry is never changed once made: a picture the game makes anew is
 * another entry. An entry is let go when no game object holds it, it has not
 * been drawn for a while, and the render thread has executed every operation
 * that draws it; its slot then counts another generation, so what the render
 * thread keeps of it (atlas place, texture) is known to be another's.
 */
#pragma once

#include "ops.hpp"

namespace draw::pictures
{

enum State : LONG
{
    orig = 0,       /* no redrawn version */
    stream,         /* one in a pack, not read (or read, uploaded and let go) */
    loading,
    decoded,        /* hd is there */
    failed,
};

struct Picture
{
    u32 hash;
    int w, h;
    u16* orig;                  /* 565, key565 where transparent */
    u8* alpha;                  /* per pixel alpha 0..255 (painted with its alpha channel), nullptr: none */
    bool opaque;                /* no transparent pixel */
    volatile LONG state;        /* State */
    u8* hd;                     /* the redrawn version, RGBA (straight), hd_w x hd_h */
    int hd_w, hd_h;
    int pak;                    /* its entry in the packs + 1, 0: none */
    bool pak_opaque;            /* that entry also where the picture is drawn whole (the UI's pack) */
    bool pak_outline;           /* that entry with its own outline (the sprites' pack) */
    u16 gen;                    /* the slot's generation */
    volatile LONG last;         /* the stream chunk that last drew it */
    LONG used;                  /* the frame it was last drawn (game thread) */
    u32 bytes;
};

void init();

/* any thread; the entry stays while an operation that draws it is not executed */
Picture* get(Pic p);
int count();

/* a game picture object's (RTBMP, SBMP) entry, made from its pixels if it has none; no_pic: none */
Pic of_paper(BYTE* paper);
/* its entry if it has one, without making one */
Pic known(BYTE* paper);
/* the entry of these pixels (565, taken over) */
Pic of_pixels(u16* px, int w, int h);
/* paper painted with its alpha channel, as this paint shows its part cx, cy, vw, vh: an entry with that alpha */
Pic of_alpha(Pic base, BYTE* paper, int cx, int cy, int vw, int vh);
/* the game object is gone */
void forget(BYTE* paper);

/* drawn by the operation being made (game thread) */
void drawn(Pic p);

/* a picture's pixels (565) as Gfx3D paints it onto a canvas of the key colour; malloc, nullptr: none */
u16* pixels_of(BYTE* paper, int w, int h);

DWORD hash(const u16* px, int w, int h);

/* the redrawn version read in the background (render thread asks), let go once uploaded */
void hd_want(Pic p);
void hd_drop(Pic p);

/* once a frame (game thread): entries no longer needed let go */
void collect();

/* the scale redrawn versions are kept at (the GPU buffers' K) */
void set_scale(int k);

}

extern "C" {
/* a picture's redrawn version in a file of its own (a save's thumbnail), by its hash */
void poqhd_hdart_redrawn_file(DWORD hash, const char* png);
/* the hash of the picture an XBM file's data makes, as the game reads it, 0: none */
DWORD poqhd_hdart_xbm_hash(void* data);
/* RGBA reduced, each pixel the area it covers, colour weighted by alpha (malloc) */
BYTE* poqhd_rgba_reduce(const BYTE* src, int sw, int sh, int dw, int dh);
}
