/*
 * Gfx3D.dll, the game's 2D graphics library: its objects' layout and its
 * functions taken over.
 *
 * Every exported function is reached through an incremental link thunk
 * (jmp rel32): the executable's imports, the classes' vtables and Gfx3D's
 * own calls between its functions all go through it. A function taken over
 * has its thunk sent to PoqHD's; the original stays callable at the thunk's
 * old target.
 *
 * What the compiler put inline is not reached so: a class's deleting
 * destructor (its vtable's first function, what delete calls) has the
 * destructor's code in it, so the exported destructor sees only the objects
 * that are not deleted one by one (a subclass's, an array's). Both are taken.
 */
#pragma once

#include "base/build.hpp"
#include "base/patch.hpp"

#include <cstdint>

namespace gfx3d
{

using u8 = std::uint8_t;
using u16 = std::uint16_t;

/* VPaper / DBUF fields (analysis/gfx3d_primitives.md) */
inline constexpr int area_x = 0x04;     /* a GRECT: x, y, w, h (a buffer's clip, a picture's size) */
inline constexpr int area_w = 0x0C;
inline constexpr int area_h = 0x10;
inline constexpr int shade_obj = 0x18;  /* CPixelShade* */
inline constexpr int trans = 0x20;      /* the colour key */
inline constexpr int fill_c0 = 0x28;    /* SBMP 0x11's key colour */
inline constexpr int fill_c1 = 0x2C;    /* SBMP 0x10, 0x11, 0x12's colour */
inline constexpr int shade_idx = 0x30;  /* pixel shade index (SBMP 0x500) */
inline constexpr int level16 = 0x34;    /* 16-step alpha level (0x280) */
inline constexpr int rt_level = 0x38;   /* RTBMP: level (8), shade index (0x408); DBUF: DeclineByPixelShade's index */
inline constexpr int rt_mask = 0x3C;    /* RTBMP 0x40's colour mask */
inline constexpr int bpp = 0x40;        /* BYTE */
inline constexpr int format = 0x41;     /* BYTE: 15 = 555, 16 = 565 */
inline constexpr int alpha_data = 0x52; /* the alpha channel, NULL: none */
inline constexpr int pitch = 0x5C;
inline constexpr int pixels = 0x68;     /* SBMP only */
inline constexpr int cdd_surface = 0x74;    /* CDD: its IDirectDrawSurface7* */

inline int width(const BYTE* o) { return at<int>(o, area_w); }
inline int height(const BYTE* o) { return at<int>(o, area_h); }
inline void* vtbl(const BYTE* o) { return at<void*>(o); }

/* an object let go (its vtable's deleting destructor) */
inline void destroy(BYTE* o) { call_virtual<void*>(o, 0, 1); }

/* the classes, by their vtables (exported: ??_7<class>@@6B@) */
struct Classes
{
    void* sbmp;
    void* rtbmp;
    void* cdd;
};

extern Classes g_class;
extern HMODULE g_module;

bool init();

void* take_thunk(const char* name, void* hook);
void* original_of(const char* name);

/* the exported function name's thunk sent to hook: the original (the thunk's old target), null: not there, or not a thunk */
template <class F> F* take(const char* name, F* hook)
{
    return reinterpret_cast<F*>(take_thunk(name, reinterpret_cast<void*>(hook)));
}

void* take_delete_thunk(void* vtable, void* hook);

/* what delete calls for objects of the class of this vtable: self, what is asked for (1: the memory freed too) */
using Delete = void* __thiscall(BYTE* self, unsigned flags);

inline Delete* take_delete(void* vtable, Delete* hook)
{
    return reinterpret_cast<Delete*>(take_delete_thunk(vtable, reinterpret_cast<void*>(hook)));
}

/* the exported function itself, past its thunk whether taken or not: a call of PoqHD's own, not followed */
template <class F> F* original(const char* name)
{
    return reinterpret_cast<F*>(original_of(name));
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
