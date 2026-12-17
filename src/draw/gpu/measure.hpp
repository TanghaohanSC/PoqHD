/*
 * Development: what the render thread does and how long the GPU takes for it.
 *
 *   <game>\trace   "buffer x0 y0 x1 y1 [frames]": the operations into that
 *                  part of that buffer logged for that many frames (1), in
 *                  brackets those passed over
 *   <game>\time    over the next 10 s every frame's GPU time by stage, and
 *                  one frame's operation by operation, the dearest logged
 */
#pragma once

#include "draw/gpu/plan.hpp"

namespace draw::gpu::measure
{

/* a frame's stages, as each begins */
enum class Stage { operations, scene, weather, layers, rest, end };

#ifdef POQHD_DEV

void frame();                       /* before a frame's presentation: the request files */
void stage(Stage s);
void before(const Step& s);         /* an operation is executed, or passed over */
void after(const Step& s);
void release();                     /* the device is let go */

#else

inline void frame() {}
inline void stage(Stage) {}
inline void before(const Step&) {}
inline void after(const Step&) {}
inline void release() {}

#endif

}
