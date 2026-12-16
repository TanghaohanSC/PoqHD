# GPU renderer: design notes

Goal: the whole picture (menus, UI, world) drawn by the GPU at display resolution in 32-bit colour,
with redrawn high resolution art, while the game logic stays untouched.

## How a game frame is built (frame trace, build 8087562, 1280x720, night village)

Measured with the development build (`build.ps1 -Dev`, file `trace` in the game folder, see
`src/poqhd_dev.c`). Surfaces are named by the trace (`dds#n`), pictures by the hash the patch uses.

| Step | Operation | Destination | Per frame |
| --- | --- | --- | --- |
| 1 | `Clear` | back buffer | 1 |
| 2 | world buffer: isometric ground tiles 64x32 (`RTBMP::Paint`, flags 1) and map objects (`RTBMP::Paint` rect, flags 0) | world buffer (1280x720) | ~2200 when the map is built, ~100 for a scroll strip, 0 when the view is still |
| 3 | `light.scene`: world buffer into the back buffer through the light grid | back buffer | 1 |
| 4 | characters: shadow and body parts (`RTBMP::Paint` rect, flags 0/0x80/0x100) and lit body parts (`light.fixed/opaque/blend/row`) | back buffer | 10–40 |
| 5 | UI: pre-composed UI buffers (`SBMP::Paint` rect) | back buffer | ~5 |
| 6 | cursor: save-under (`CDD::Paint`) and cursor picture | back buffer | 2 |
| 7 | present (`Blt` to the primary) | | 1 |

Paint modes seen in play so far (count over a 400-frame load): plain RTBMP copy (flags 0/1), 50%
translucency (0x80), per-pixel alpha (0x100), plain SBMP copy, the five lighting painters, Clear.
The full mode list of Gfx3D is in `analysis/gfx3d_primitives.md`; the rest (grey, tint, pixel shade,
stretch, rotate, mirrored) still has to be found in play.

A whole frame is about 30–150 operations once the map is built, so the GPU can redraw all of it
every frame.

## Design

1. **Record.** Every drawing operation (the Gfx3D paint entry points, the lighting painters in
   `poqhd_light.c`, Clear, DirectDraw Blt) appends a command to its destination's list: picture,
   position, clip, mode, light parameters. Offscreen buffers keep their own lists; painting one buffer
   onto another carries the commands, moved (as `poqhd_hdart.c` does now).
2. **Draw.** At present the back buffer's list is drawn by the GPU at display resolution: every
   picture is a texture (the redrawn one when there is one, else the original), lighting from the
   light grid as a texture, 32-bit/float blending.
3. **Check.** While a kind of drawing is new, the CPU frame is still drawn, and the GPU result is
   compared with it (downscaled) per tile. Tiles that do not match show the CPU frame (upscaled), and
   the mismatch is logged. Nothing can look broken, and every gap is found.
4. **Switch off the CPU.** When a kind of drawing has matched everywhere, its CPU drawing is skipped.
   The pixels the game reads back (`GetPixel`, screenshots, save thumbnails, 50% blends onto what is
   below, buffers used as pictures) are served first; their list is in
   `analysis/poq_pixel_access.md`.

Order: menus (replaces the present hdart overlay) → UI → world (ground, objects, characters,
lighting) → effects.

## Art

* All pictures: `Res\*.Lib` ("Lib 1.01": +0x10 count, +0x100 (offset, size) per entry; picture entries
  start with `xbm\0`, +0x14 width, +0x18 height; other entries are animation tables pointing at
  picture entries). The development build exports them with the game's own decoder.
* Redrawn with Real-ESRGAN (4x), wide backgrounds with FLUX.1 Fill; scripts in `hdart/`.
* Ground tiles must stay seamless: they are upscaled as assembled ground, not one by one.
