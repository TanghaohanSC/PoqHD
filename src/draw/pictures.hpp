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
    stream,         /* one in a pack, not read */
    queued,         /* asked for: a loader reads it */
    loading,        /* being read */
    decoded,        /* hd is there */
    uploaded,       /* a pack's: on the GPU, hd let go */
    failed,
};

struct Picture
{
    u32 hash;
    int w, h;
    u16* orig;                  /* 565, key565 where transparent */
    u8* alpha;                  /* per pixel alpha 0..255 (painted with its alpha channel), nullptr: none */
    volatile LONG state;        /* State */
    u8* hd;                     /* the redrawn version, RGBA (straight), hd_w x hd_h */
    int hd_w, hd_h;
    int pak;                    /* its entry in the packs + 1, 0: none */
    bool pak_outline;           /* that entry with its own outline (the sprites' pack) */
    u8 pak_native;              /* that entry's scale, 0: not read yet */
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
/* paper painted with its alpha channel, as this paint shows its part cx, cy, vw, vh: an entry with that alpha */
Pic of_alpha(Pic base, BYTE* paper, int cx, int cy, int vw, int vh);
/* the game object is gone */
void forget(BYTE* paper);

/* drawn by the operation being made (game thread): its redrawn version asked for, ahead of the render thread */
void drawn(Pic p);

/* a picture's pixels (565) as Gfx3D paints it onto a canvas of the key colour; malloc, nullptr: none */
u16* pixels_of(BYTE* paper, int w, int h);

DWORD hash(const u16* px, int w, int h);

/*
 * The redrawn version there (render thread): waited for while being read,
 * read here if not begun; false: there is none. A pack's is let go once
 * uploaded, and read again once its texture is gone (another generation's: not).
 */
bool hd_ready(Pic p);
void hd_uploaded(Pic p);
void hd_unusable(Pic p);        /* it could not be uploaded: drawn from its pixels */
void hd_gone(Pic p, u16 gen);

/* once a frame (game thread): entries no longer needed let go */
void collect();

/* the scale the packs' redrawn versions are kept at (the GPU buffers' K), each within the device's largest texture */
void set_scale(int k);
void set_max_texture(int n);
int pak_scale(const Picture& a);

}
