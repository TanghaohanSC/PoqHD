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

#include "base/image.hpp"
#include "draw/ops.hpp"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <span>
#include <vector>

namespace draw::pictures
{

/* a picture's redrawn version */
enum class State : u8
{
    none,           /* there is none, or it can not be used */
    unread,         /* there is one */
    queued,         /* asked for: a loader reads it */
    loading,        /* being read */
    ready,          /* hd is there */
    uploaded,       /* on the GPU, hd let go */
};

/* a pack of redrawn versions (PoqHD\hdart\*.pak) and an entry of it */
struct Pack;
struct PackEntry;

struct Picture
{
    u32 hash = 0;
    int w = 0, h = 0;
    std::vector<u16> px;            /* 565, key565 where transparent; none: the slot is free */
    std::vector<u8> alpha;          /* per pixel alpha 0..255 (painted with its alpha channel), none: it has none */

    std::atomic<State> state = State::none;
    const Pack* pack = nullptr;     /* the redrawn version is in a pack */
    const PackEntry* entry = nullptr;
    std::filesystem::path file;     /* or in a file */
    int native = 1;                 /* a pack's: its scale there, once read */
    Image hd;                       /* as read */

    u16 gen = 0;                    /* the slot's generation */
    std::atomic<u32> last = 0;      /* the stream chunk that last drew it */
    u32 used = 0;                   /* the frame it was last drawn (game thread) */
};

void init();

/* any thread; the entry stays while an operation that draws it is not executed */
Picture* get(Pic p);

/* a game picture object's (RTBMP, SBMP) entry, made from its pixels if it has none; no_pic: none */
Pic of_paper(BYTE* paper);
/* paper painted with its alpha channel, as this paint shows its part cx, cy, vw, vh: an entry of that part alone */
Pic of_alpha(Pic base, BYTE* paper, int cx, int cy, int vw, int vh);
/* the game object is gone */
void forget(BYTE* paper);

/* drawn by the operation being made (game thread): its redrawn version asked for, ahead of the render thread */
void drawn(Pic p);

/* a picture's pixels (565) as Gfx3D paints it onto a canvas of the key colour; none: it can not be */
std::vector<u16> pixels_of(BYTE* paper, int w, int h);

/* what a redrawn version is found by */
u32 hash_of(std::span<const u16> px, int w, int h);
/* the same of the picture an XBM file's data makes, 0: none */
u32 hash_of_xbm(void* data);

/* the redrawn version of the picture of this hash is this PNG (a save's thumbnail) */
void redrawn_file(u32 hash, std::filesystem::path png);

/* a picture's redrawn version covers by its own outline (a sprite), not by the original's */
bool own_outline(const Picture& p);

/*
 * The redrawn version there (render thread): waited for while being read,
 * read here if not begun; false: there is none. It is let go once uploaded,
 * and read again once its texture is gone (another generation's: not).
 */
bool hd_ready(Pic p);
void hd_uploaded(Pic p);
void hd_unusable(Pic p);        /* it could not be uploaded: drawn from its pixels */
void hd_gone(Pic p, u16 gen);

/* once a frame (game thread): entries no longer needed let go */
void collect();

/*
 * The scale the packs' redrawn versions are kept at (the GPU buffers' texels a pixel), each
 * within the device's largest texture; and that of one, 0: not a pack's
 */
void set_scale(int k);
void set_max_texture(int n);
int pack_scale(const Picture& p);

}
