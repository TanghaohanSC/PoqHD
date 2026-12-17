/*
 * Development: what the render thread does and how long the GPU takes for it.
 *
 *   <game>\trace   "buffer x0 y0 x1 y1 [frames]": the operations into that
 *                  part of that buffer logged for that many frames (1)
 *   <game>\time    over the next 10 s every frame's GPU time by stage, and
 *                  one frame's operation by operation, the dearest logged
 */
#pragma once

#include "draw/ops.hpp"

namespace draw::gpu::measure
{

/* a frame's stages, as each begins */
enum class Stage { operations, scene, weather, layers, rest, end };

#ifdef POQHD_DEV

void frame();                       /* before a frame's presentation: the request files */
void stage(Stage s);
void before(const Head* h);         /* an operation is executed */
void after(const Head* h);
void release();                     /* the device is let go */

#else

inline void frame() {}
inline void stage(Stage) {}
inline void before(const Head*) {}
inline void after(const Head*) {}
inline void release() {}

#endif

}
