/*
 * Gfx3D.dll, the game's 2D graphics library: its objects' layout and its
 * functions taken over.
 *
 * Every exported function is reached through an incremental link thunk
 * (jmp rel32): the executable's imports, the classes' vtables and Gfx3D's
 * own calls between its functions all go through it. A function taken over
 * has its thunk sent to PoqHD's; the original stays callable at the thunk's
 * old target.
 */
#pragma once

#include <windows.h>
#include <cstdint>

extern "C" {
#include "poqhd.h"
}

namespace gfx3d
{

using u8 = std::uint8_t;
using u16 = std::uint16_t;

/* VPaper / DBUF fields (analysis/gfx3d_primitives.md) */
inline constexpr int area_x = 0x04;     /* a GRECT: x, y, w, h (a buffer's clip, a picture's size) */
inline constexpr int area_y = 0x08;
inline constexpr int area_w = 0x0C;
inline constexpr int area_h = 0x10;
inline constexpr int shade_obj = 0x18;  /* CPixelShade* */
inline constexpr int alpha_buf = 0x1C;  /* CAlphaBuffer* */
inline constexpr int trans = 0x20;      /* the colour key */
inline constexpr int fill_c0 = 0x28;    /* SBMP 0x11's key colour */
inline constexpr int fill_c1 = 0x2C;    /* SBMP 0x10, 0x11, 0x12's colour */
inline constexpr int shade_idx = 0x30;  /* pixel shade index (SBMP 0x500) */
inline constexpr int level16 = 0x34;    /* 16-step alpha level (0x280) */
inline constexpr int rt_level = 0x38;   /* RTBMP: level (8), shade index (0x408); DBUF: DeclineByPixelShade's index */
inline constexpr int rt_mask = 0x3C;    /* RTBMP 0x40's colour mask */
inline constexpr int bpp = 0x40;        /* BYTE */
inline constexpr int format = 0x41;     /* BYTE: 15 = 555, 16 = 565 */
inline constexpr int rt_palette = 0x4E;
inline constexpr int alpha_data = 0x52; /* the alpha channel, NULL: none */
inline constexpr int rt_rows = 0x5A;    /* RTBMP: its RLE rows' offsets */
inline constexpr int pitch = 0x5C;
inline constexpr int pixels = 0x68;     /* SBMP only */
inline constexpr int cdd_surface = 0x74;    /* CDD: its IDirectDrawSurface7* */

inline int width(const BYTE* o) { return *reinterpret_cast<const int*>(o + area_w); }
inline int height(const BYTE* o) { return *reinterpret_cast<const int*>(o + area_h); }
inline void* vtbl(const BYTE* o) { return *reinterpret_cast<void* const*>(o); }

/* the classes, by their vtables (exported: ??_7<class>@@6B@) */
struct Classes
{
    void* sbmp;
    void* rtbmp;
    void* cdd;
    void* dbuf;
    void* windbuf;
    void* vpaper;
};

extern Classes g_class;
extern HMODULE g_module;

bool init();

/*
 * The exported function name's thunk sent to hook; the original (the thunk's
 * old target) in *orig. false: not there, or not a thunk.
 */
bool take(const char* name, void* hook, void** orig);

/* the exported function itself, past its thunk whether taken or not: a call of PoqHD's own, not followed */
void* original(const char* name);

template <class F>
bool take(const char* name, F hook, F* orig)
{
    return take(name, reinterpret_cast<void*>(hook), reinterpret_cast<void**>(orig));
}

/*
 * Calls into Gfx3D made by a call already followed (CDD::Paint's BltFast, a
 * character's Build and Paint inside CFontBuffer::Paint) or by PoqHD itself:
 * not followed again. Thread-local depth: the outermost call is the one
 * followed.
 */
struct Inside
{
    Inside();
    ~Inside();
    bool outermost() const { return outer; }

private:
    bool outer;
};

bool inside();      /* in a call being followed (or PoqHD's own) */

/* the game's own drawing carried out (POQHD_GAME_DRAWS: the development build) */
inline constexpr bool game_draws = POQHD_GAME_DRAWS != 0;

/*
 * PoqHD's own calls into Gfx3D (a picture's pixels, its alpha channel's, onto
 * canvases of its own): carried out in every build, not followed.
 */
struct Own
{
    Own();
    ~Own();

private:
    Inside in;
};

bool own();         /* in one of PoqHD's own calls */

}
