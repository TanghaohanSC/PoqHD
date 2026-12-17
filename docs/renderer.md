# GPU renderer

The whole picture (menus, UI, world) is drawn by the GPU at the display's resolution in 32-bit colour,
with redrawn high resolution art, while the game logic stays untouched. Direct3D 11 on Windows 10 and
later, feature level 10_0 or above; the shaders are shader model 4.0.

## How a game frame is built (frame trace, build 8087562, 1280x720, night village)

Measured with the development build (`build.ps1 -Dev`; a file `trace` in the game folder holding the
number of frames, see `src/poqhd_dev.c`). Surfaces are named by the trace (`dds#n`), pictures by the
hash the patch uses.

| Step | Operation | Destination | Per frame |
| --- | --- | --- | --- |
| 1 | `Clear` | back buffer | 1 |
| 2 | world buffer: isometric ground tiles 64x32 (`RTBMP::Paint`, flags 1) and map objects (`RTBMP::Paint` rect, flags 0) | world buffer (1280x720) | ~2200 when the map is built, ~100 for a scroll strip, 0 when the view is still |
| 3 | `light.scene`: world buffer into the back buffer through the light grid | back buffer | 1 |
| 4 | characters: shadow and body parts (`RTBMP::Paint` rect, flags 0/0x80/0x100) and lit body parts (`light.fixed/opaque/blend/row`) | back buffer | 10–40 |
| 5 | UI: pre-composed UI buffers (`SBMP::Paint` rect) | back buffer | ~5 |
| 6 | cursor: save-under (`CDD::Paint`) and cursor picture | back buffer | 2 |
| 7 | present (`Blt` to the primary) | | 1 |

What is drawn into the world buffer stays there and is drawn into its twin on the GPU once (see The
world's twin); the rest of a frame is about 30–150 operations, which the GPU redraws every frame.

## How it works

GPU drawing is on by default (`gpu_draw=1`); `gpu_draw=0` shows the game's own frame, upscaled, for
comparison.

* **Records.** Every drawing operation (the Gfx3D paint entry points, the lighting painters in
  `poqhd_light.c`, Clear, DirectDraw Blt, the game's text) appends a record to its destination's list
  (`poqhd_hdart.c`): picture, position, clip, mode, light. The modes are those the game uses in play:
  colour key, opaque, 50% (0x80), per-pixel alpha (0x100), levels, fills, mirrored (`InversePaint`),
  the five lighting painters, text. A way of drawing not followed (a stretched or rotated paint, a
  buffer of unknown content) is recorded as OTHER: the game's own pixels are shown there.
* **Carrying.** Offscreen buffers keep their own lists; copying a buffer onto another carries its
  records, moved (`hdart_list_carry`). A keyed copy (DirectDraw colour key, CDD paint with a key,
  DBUF) lets through what lies under the copy's key colour. Its key-coloured fills therefore cut
  holes through the records below them, cut by the pixel: a mask of what is left, merged row by row
  into rectangles (`hdart_carry_holed`, at most 256). Beyond that, the area becomes one picture of
  what is there.
* **Keeping lists short.** A record drawn over without anything showing through takes the records it
  hides out of the list, or cuts one it hides on one side back to the rest (`hdart_list_cover`); a
  keyed picture painted again at the same place does so with its older copies, whatever was drawn
  between (the game redraws the cells where something moved: the ground tile, then what is over it).
  A buffer copied onto itself (`poqhd_hdart_blt`, dst = src) has its records copied first; a picture
  painted again in pieces becomes one record with the older pieces when together they are a whole
  rectangle and the order of drawing allows it (`hdart_list_join`). A list half full is pruned as it
  grows (a quarter of its size added since): the records nothing of which is seen any more go
  (`hdart_list_prune`), such as the blended parts of a redrawn cell. A list still full makes its
  oldest records one the GPU does not draw (`hdart_list_lose`): where they were, the game's own
  frame is shown (see Squares), never a hole.
* **The world's twin.** The buffer the scene is lit from (`light.scene`: the world buffer, 1280x720)
  has a twin on the GPU, a texture k times its size (k: the screen's pixels per game pixel, rounded
  up, 2 to 4), drawn as the game draws the buffer (`poqhd_hdart.c`, `render_d3d11.cpp`):
  * It is made at the scene's paint (the scene's `Paint`, its vtable at rva 0x1ED558, slot 2), before
    anything is painted into its buffer (`+0C8h`): a START, and the game paints its whole world again
    (the scene's `Invalidate` with no part, rva 0x5AE10, as the game does itself when its world
    changed as a whole). So again when the renderer asks for one (device lost; the window resized: a
    new k, the one there drawn till the new one comes) and when strokes were lost (4096, or 256 MB,
    waiting: the renderer stopped; out of memory: those waiting go, and those made until the next
    paint).
  * What is drawn into the buffer becomes strokes, in order (`POQHD_TWIN_STROKE`): the records since
    the last stroke; the buffer copied onto itself (the map scrolled: the twin's part moved, through a
    copy); what is drawn in a way not followed (the buffer's pixels there, scaled up).
  * The buffer lit into another is one record of the twin (`POQHD_REC_TWIN`) that names the strokes
    so far. Before a frame (or a save's thumbnail) is drawn, the render thread draws the strokes up to
    that one; a frame naming others shows the game's own squares there.
  * What is drawn into the twin stays: a stroke waits for the redrawn pictures it draws to be read
    (asked for when they are painted; at most 3 s, then the original), where a frame drawn anew
    would show them a frame later.
  * Check (dev build): a CPU twin at 1x redone from the strokes, compared with the buffer at most ten
    times a second (`twin:` in the log; the first four differences saved as
    `poqhd_twin_diff_<n>.bmp`, the buffer | the redo).
  * A frame is about 60–80 records instead of about 2000; the scene in the village takes the
    integrated GPU's 3D engine about 17% instead of 44% (1486x836).
* **Drawing.** At present the back buffer's list is drawn by the GPU at display resolution
  (`render_d3d11.cpp`): every picture is a texture in an atlas (`d3d11_atlas_put`: the redrawn one
  when there is one, else the original, its edge pixels repeated for the filter), the light grid a
  texture, blending in 32 bits. All records of a frame go in a few batched draws (`ps_batch`).
* **Cover depth.** Before the colour, a cover pass (`d3d11_depth_cover`, `ps_cover`) writes each
  record's number as the depth of its pixels where nothing shows through it (keyed and opaque pictures
  at full opacity, fills). Each record is then drawn only where it is not covered by a later one (early
  depth test): covered pixels are never shaded. Leaving a record out of the pass only draws more; one
  with nothing before it where it is (the world's twin, first) is left out.
* **Squares.** The frame is cut into 16x16 squares (`GPU_SQUARE`). A square shows the GPU's drawing
  unless a record there is one the GPU can not draw as the game did (OTHER, a picture not known, a
  light not known); there the game's own frame is shown, upscaled. The log's `gpu:` line counts them
  (`3600 of 3600 squares drawn` at 1280x720).
* **Check (dev build).** The CPU frame is compared with a CPU redo of the records, per square
  (`different` in the log's `gpu:` line, by kind of record). The first four differing frames are
  saved as `poqhd_diff_<n>.bmp` (the frame | the redo, magenta where not redone). Known and kept: the
  place name sign's inner 38x20 (the original darkens it twice through a save and restore).
* **Lighting.** With GPU drawing the scene is lit by the GPU from the light grid (`light_smooth=2`,
  smooth); the CPU lighting (`light_smooth` 0, 1) is for the game's own frame (`gpu_draw=0`).
* **Text.** All of the game's text goes through Gfx3D's `CFontBuffer` (`poqhd_text.c`):
  * `Paint` (a character) is followed as part of the line being drawn. Each line becomes one text
    record in the buffer it is drawn into (`POQHD_REC_TEXT`, its characters in the list's pool).
  * `GetCxFont` (an advance) gives the advances of the font the text is drawn in. The game therefore
    lays out, aligns and boxes the real text.
  * The renderer lays a line out and rasterises it with DirectWrite (`poqhd_dwrite.cpp`) into an R8
    atlas at the screen's resolution.
  * Size: the font's CJK characters are as tall as the game font's (measured from `font\*.fnt`,
    `poqhd_text_em`).
  * Placement: one em and one baseline per line, centred in the game's line box by the font's ascent
    and descent (half-leading).
  * `hdtext=0` (it switches at once) leaves the game's bitmap font, drawn as the pictures it is. There
    is no other text path.
* **Save thumbnails.** The game paints the world into the view buffer, shrinks it to 132x100 and
  saves that beside the save (`.scn`). `poqhd_thumb.c` takes the middle of the view at 132:100
  instead of squashing all of it, and gives the view buffer's records, taken over, to
  `d3d11_records_capture`: the render thread draws them once more into a render target of their own
  (2x, no cover depth), reads it back, and a worker writes `<save>.scn.<hash>.png` (132k x 100k).
  The PNG is registered for the hash of the `.scn` picture, so the save dialogs, which read the
  `.scn` back, show it as any redrawn picture. Saving anew deletes the old PNGs; opening a `.scn`
  registers the PNGs beside it.
* **Shaders.** The shaders are in `src/shaders.hlsl`. `build.ps1` compiles them with `tools/hlslc`
  (the system's D3DCompile; warnings are errors) into `obj/shaders.h`, so the DLL carries the
  bytecode.
* **Ownership.** The renderer is C++ (`render_d3d11.cpp`, `inc/poqhd_com.h`):
  * D3D objects are held in `com_ptr`, malloc'd buffers in `heap_array`, handles in `win_handle`.
  * Releasing the renderer destroys its state whole and makes it anew. Its state is made in static
    storage and never destroyed, so nothing is released while the process exits.
  * Map/Unmap pair themselves (`d3d11_mapped`, `d3d11_write`, `d3d11_write_rows`).
  * There is no `operator new`, which keeps the C++ runtime's unwinder out.

## Art

* All pictures: `Res\*.Lib` ("Lib 1.01": +0x10 count, +0x100 (offset, size) per entry; picture entries
  start with `xbm\0`, +0x14 width, +0x18 height; other entries are animation tables pointing at
  picture entries). The development build exports them with the game's own decoder.
* Redrawn with Real-ESRGAN; scripts in `hdart/` (Real-ESRGAN, FLUX.1 Fill and ffmpeg themselves are
  not in the repository). Menu pages and their pieces are 4x
  (`<hash>.png` files); the rest is 2x, in packs read by `poqhd_hdart.c` (`g_paks`):
  * `world.pak`: ground and objects; ground tiles upscaled as assembled ground.
  * `ui.pak`: in-game UI. Its pictures may stand for a picture drawn whole (OPAQUE), the
    world's may not (a world picture drawn opaque is a buffer of the game's).
  * `world_upscale.py --src DIR --dst DIR --scale N` upscales (resumable),
    `world_pak.py --src DIR --up DIR out.pak` packs.
  * `sprite.pak`: animation frames (`xbmgroup` entries: characters, monsters, effects; about
    400,000), exported by the development build's Lib walk (`hdart_lib\libs.txt` in the game folder)
    to `hdart_lib\<Lib>_g`, moved by hand into the work folder's `sprites\<Lib>`. A character
    is painted as a dozen parts, each through the light functions (`poqhd_light.c`), and each
    found by its pixels as the world's pictures are.
  * The world's and the UI's are drawn within the original's outline, texel by texel (they meet
    other pictures as they did). Which texel a screen pixel shows is decided in whole frame
    pixels from the pixel's own position (`frame_pos`, `pic_pixel` in `shaders.hlsl`), the same
    for every record: a position interpolated across each record's quad differs by a rounding
    from record to record, and where a pixel's centre fell on a frame pixel's edge (1486×836:
    frame rows 90, 270, 450, 630) two ground tiles could each leave the pixel to the other. The
    sprites stand alone: they keep the redrawn outline (`d3d11_own_outline`: its
    alpha, filtered: kind 512 in `ps_batch`), solid where the original is solid with all eight
    around (`d3d11_art_inside`), the only blocks counted solid; they write no cover depth (their
    edge is seen through where the original's pixel is not).
* Not exported: `EditRes.dll`'s pictures (the map editor's; the game does not load it) and
  `Res\cursor.ani` (a Windows cursor the game sets, hidden by PoqHD: the game draws its own).
* Pictures are given back: an entry not drawn for `g_art_age` frames and held by no buffer's
  records goes DYING (its `serial` changes, so a record holding it no longer finds it); the
  renderer frees its textures and the entry goes on the free list. Starts when the table is three
  quarters full.
* Mirrored paints (`InversePaint`, left to right) take column `x + i` from the source's column
  `w - i`: one column further right than a mirror, the first column empty. Records say so, and
  everything redoing records (a buffer's patch, the prune) reads mirrored pictures mirrored.

## Menus at 16:9

* The menus are a 1280x720 page (`poqhd_menus.c`): the mode switch's default case (800x600) is
  patched, and the mode is followed (`g_poqhd.menu`: modes other than 6..8, the in-game ones).
* Layout: the game reads `ini\DialogInfo.ini` (XOR 0x78) with `fopen`; it gets a copy made at start in
  which the pages listed in `g_layouts` are 1280x720 and their controls moved by BLOCK tables (a
  control goes with the first block its top-left is in; outside all blocks: centred).
* Background: `<hash>_page.png` (3840x2160) replaces the page's 800x600 picture when it is created.
  `hdart/relayout.py <hash>` makes it from the same BLOCK tables: picture blocks pasted where they
  moved to, bands lengthened at their best seam, the space between painted with FLUX.1 Fill (things
  that must not repeat, like holes and gems, hidden from it), or left black where the original is black.
* Popups (load, settings, help, difficulty) are UI layers as in a game, scaled by the UI size at the
  page's height (`poqhd_ui_scale_now`), fitted to the page. Hover tooltips of a scaled window are
  shown next to the real mouse at the window's scale.
* PoqHD's settings are in the game's own settings panel (JM31, `poqhd_settings.c`): the panel is made
  taller (a PANEL layout: rows from `POQHD_SETTINGS_Y0` down move by `POQHD_SETTINGS_ADD`), our
  controls are added to its section (type 10 labels, type 2 choosers and check boxes), and its class
  is extended through its vtable: DoDataExchange (our check boxes, apply on 确定), OnInitDialog
  (check box mode, chooser texts) and GetMessageMap (a map of our handlers whose base is the game's).
  The game's 分辨率 chooser (pictures of 800x600 / 1024x768 / 1280x1024) becomes a text value for
  PoqHD's sizes. `hdart/settings_panel.py` makes the taller panel picture from the 4x upscale.
  There is no separate overlay (the F11 menu is gone).
