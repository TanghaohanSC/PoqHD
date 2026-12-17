/*
 * The two builds (CMakeLists.txt, CMakePresets.json): release, and
 * development (POQHD_DEV), which is never released.
 */
#pragma once

#ifdef POQHD_DEV
inline constexpr bool dev_build = true;
#else
inline constexpr bool dev_build = false;
#endif

/*
 * The game's own drawing (Gfx3D's pixel loops, the light painters,
 * DirectDraw's copies and fills) is carried out in the development build, the
 * reference its check compares the GPU's with; not in the release build, where
 * the GPU's is the only drawing (docs/architecture.md).
 */
inline constexpr bool game_draws = dev_build;
