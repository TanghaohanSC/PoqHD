# PoqHD drawing architecture: the game's drawing library, on the GPU

The game draws its whole picture in software, into 16-bit buffers, through one library (Gfx3D.dll)
and a handful of DirectDraw calls. PoqHD implements that library on the GPU: every call is carried
out on a GPU buffer, K times the size of the game's, with the redrawn pictures and text drawn as
text. What reaches the screen is the GPU buffer the game presents. There is no path on which the
game's own pixels are shown in place of drawing PoqHD did not do: a call not implemented is a bug of
PoqHD, found by the development build's check, not a case the design allows.

The development build also runs the game's own software drawing, as the reference the check compares
with. The release build does not (the last stage): the game's buffers are not drawn, and the few
places where the game reads pixels back (section 9) are given them from the GPU.

## 1. The boundary (static analysis: `analysis/gfx3d_primitives.md`, `analysis/poq_pixel_access.md`)

Pixels get into a game buffer in exactly these ways:

1. **Gfx3D's exported methods** (virtual or imported): Paint (long, short, no clip), StretchPaint,
   InversePaint, RotatePaint, Clear, FastClear16, SetPixel, Line, Rectangle, Decline, DeclineFast,
   DeclineByPixelShade, Flat, Flat3232, Convet565To555/555To565, SBMP::Build and the picture
   constructors (CreateSbmp, CreateXBmp, `SBMP(XBMFILEHEADER*)`), CFontBuffer::Paint (text).
   No function inside Gfx3D writes a buffer except through these (Prepare has no other caller).
2. **POQ.exe's light painters** (scene, opaque, 50%, row, fixed): the only code in the executable
   that writes pixels. Two more are dead code.
3. **DirectDraw**: Blt and BltFast (copies, colour key, stretch, colour fill), the Blt to the
   primary that presents a frame, GetDC/ReleaseDC (GDI; only the game's debug overlay).

POQ.exe never locks a surface itself, and no other module of the game imports Gfx3D. Following all of
these is following everything; the set does not depend on what a test happened to reach.

## 2. Buffers and their GPU buffers

A **buffer** is anything the game draws into: a 16-bit DirectDraw surface (Gfx3D's CDD), an SBMP
used as a destination, the primary. A **picture** is anything drawn from that is not a buffer:
RTBMPs and SBMPs as loaded from the game's files, glyph bitmaps, an SBMP the game builds from data.

Every buffer has a **GPU buffer**, made with it (CreateSurface; the SBMP constructors): a texture
of w·K × h·K, RGBA8, premultiplied. Its alpha is 1 where the buffer holds a colour and 0 where it
holds the colour key (0xF81F), with the sprites' redrawn edges in between (section 5): a keyed copy
lets through what the buffer's key lets through, and keeps those edges smooth.

A GPU buffer starts as its buffer starts: a DirectDraw surface black (its memory is zeroed), an SBMP
made from a picture as that picture. Released with its buffer (Release, the SBMP's destructor). The
development build logs every destination that has no GPU buffer.

Measured in the village (load, walk, talk, inventory, map): 42 buffers drawn into — three 1280x720
surfaces (the back buffer every frame, the world buffer when it changes), six 1280x720 SBMPs (pages,
UI composition), three 600x150 dialogue buffers, about fifteen UI buffers between 41x185 and
1024x163, and thirteen 2x10 / 3x3 surfaces the game fills pixel by pixel. About 170 MB of GPU buffers at
K = 2, 380 MB at K = 3.

## 3. The operation stream

The game thread turns each call into an **operation** and appends it to one stream, in the order
of the calls; the render thread executes the stream in that order. One stream for all buffers keeps
copies between buffers right: an operation reads its source GPU buffer as the source buffer was when the
call was made.

An operation names its destination GPU buffer, a clip rectangle (game pixels), and one of:

| Operation | Made from | GPU |
| --- | --- | --- |
| `draw` picture or GPU buffer, mode, flip, light | Paint, PaintNoClip, InversePaint, CDD Paint, Blt/BltFast, the light painters | a quad per piece, in batches |
| `stretch` picture or GPU buffer | StretchPaint, a stretched Blt | a quad, scaled |
| `rotate` picture | RotatePaint | a rotated quad |
| `fill` colour | Clear, FastClear16, Rectangle (filled), colour-fill Blt | a solid quad |
| `pixels` runs of one colour | SetPixel, Line, Rectangle (outline) | solid quads, one per run |
| `dim` kind | Decline (level 1–4: >> level, 5: black), DeclineFast, DeclineByPixelShade (table), Flat/Flat3232 (light map n/8) | a multiply over what is there |
| `text` line | DrawLine, CTextDevice::Out/OutInt (characters painted through CFontBuffer; control characters, a tooltip line's leading tabs, are not text) | DirectWrite glyph runs |
| `picture` | SBMP::Build, the picture constructors drawn into a GPU buffer | the picture drawn opaque |
| `present` buffer, rect, overlays | the Blt to the primary | the GPU buffer to the swap chain, then the overlays |
| `create` / `free` GPU buffer | first use, CreateSurface; Release, destructor | allocate / release |
| `check` (development) | every so often | compare with a copy of the game's buffer |

Operations are small fixed records in chunks (no allocation per call); a text line's characters and
a check's pixels follow their operation in the chunk. An operation is put with its fields 0, so a
field its maker leaves (the frame's weather when there is none) is empty, never an earlier
operation's bytes. Operations hold no pointers into the game
process, only buffer and picture numbers and data of their own: the executor can be moved into a
64-bit process of its own (the stream over shared memory, pictures in a shared heap), taking the
redrawn pictures and the GPU buffers out of the game's 32-bit address space.

Consecutive draws into the same GPU buffer with the same state are one batch on the render thread
(instanced quads, atlas pages).

## 4. Drawing modes (Gfx3D's flags, each with its GPU form)

Gfx3D chooses a pixel loop by the paint's flags and the source's class. Every one of them has a GPU
form (shader `kind`), and for the check a 1x 565 form that is the loop's own arithmetic:

| Source | Flags | Pixel loop | GPU |
| --- | --- | --- | --- |
| buffer / SBMP | 0, 1 | keyed copy (CDD→CDD flag 1: opaque, the DirectDraw path) | keyed / opaque |
| buffer / SBMP | 2..0xF, others not listed | opaque copy | opaque |
| SBMP | 0x10 | silhouette: solid colour where not key | colour × coverage |
| SBMP | 0x11 | two colours: key → c0, else c1 | per coverage |
| SBMP | 0x12 | silhouette with its edge pixels averaged | colour, filtered edge |
| buffer / SBMP | 0x80 | 50% keyed (src + dst) / 2 | blend 0.5 |
| buffer / SBMP | 0x280 | 17 levels, level = +0x34 | blend n/16 |
| buffer / SBMP | 0x500 | pixel shade: T[n−i][dst] + T[i][src] | per-channel curves, i/n |
| buffer / SBMP | 0x908 | lighting through dst's CAlphaBuffer | grid light |
| RTBMP | 0, 1 | RLE copy | keyed |
| RTBMP | 4 | 8-bit runs through its palette | palette texture |
| RTBMP | 8 | 29 levels: channel × L/16 by shifts, saturated | multiply L/16, saturate |
| RTBMP | 0x20, 0xA0 | grey; grey 50% | grey (blend) |
| RTBMP | 0x40, 0xC0 | AND with a colour mask; masked 50% | channel mask (blend) |
| RTBMP | 0x80 | 50% | blend 0.5 |
| RTBMP | 0x100, 0x300 | alpha channel; × level | alpha (× n/16) |
| RTBMP | 0x104, 0x140, 0x184 | alpha with palette / mask / 50% | combinations above |
| RTBMP | 0x280 | 17 levels | blend n/16 |
| RTBMP | 0x408, 0x488 | pixel-shade table; with 50% | per-channel curves (blend) |
| RTBMP | 0x908 | lighting | grid light |
| RTBMP | 0x2000 | pixel shade with the alpha channel | curves × alpha |

Lookup tables the game builds (CPixelShade, the declined tables, the light painters' 18 remap
tables) are read when they are built and turned into per-channel curves for the GPU; the check uses
the tables themselves.

What the game reaches (`analysis/paint_modes_used.md`, every paint call of POQ.exe traced): of the
modes above, not RTBMP 4, 0x104, 0x184, 0x2000, nor 0x908 of either (its light is POQ's own loops,
the light painters), nor RotatePaint, nor an 8-bit source (every picture in the game's files is 16-bit
565). They are not implemented: a paint in one of them is logged (development) and draws nothing.

## 5. Pictures

A picture entry is immutable: its pixels, hash, redrawn version. A picture the game changes (an SBMP
it builds again) is a new entry. An entry is freed only when the render thread has executed every
operation made before it was let go (each entry keeps the stream position of its last use), so an
operation never draws a picture that has been replaced or reused.

**Outline.** A redrawn picture covers exactly the pixels its original covers: the GPU takes the
coverage from the original's pixel under each point (nearest; an alpha channel filtered only among
the pixels the original covers), the colour from the redrawn version. The original pictures meet
pixel for pixel at 1x (the ground's diamonds, the black diamonds over what has not been seen, the
896x32 fade strip that softens that black's edge), and so they meet at any K; a redrawn version's own
soft edge, or a filtered key edge, would leave the seams between them see-through (a grid over the
black). A redrawn version is fitted to this when it is read (`fit_outline`): its alpha the
original's coverage, its colour carried into the texels of the outline the redrawing left
see-through. The sprites (`sprite.pak`) stand alone and keep their own redrawn outline.

**Reading.** A redrawn version (packs and own files) is asked for when the game thread puts an
operation that draws it, a frame or so before the render thread executes it; the render thread
waits for it while a loader reads it, and reads it itself if no loader has begun. A picture that
has a redrawn version is never drawn as its original: a GPU buffer that persists (the world, a UI
panel drawn once) holds the redrawn form from the first operation, with nothing to draw again
later. A pack's redrawn version is let go once uploaded, and read again if its texture is let go.

## 6. Light

Each light painter is an operation: the scene (the world's GPU buffer through the frame's light
grid), sprites lit per pixel, by row, at one level. On the GPU the light is per pixel, bilinear
between cell centres (`light_smooth=2`), or the original's per cell (`0`). The effects' glow
(`effect_glow`) is a GPU blend of the 50% effect draws. Neither changes the game's own pixels any
more: where the game's drawing runs (the development build), it is the original's.

## 7. The UI, and presenting

The game composes its UI into the screen buffer with the world: every top-level window (a
CDialogBox in CUIWinManager's z-order list) paints itself into its own buffer, which
CDialogBox::Paint copies onto the screen (CGfxRenderDevice::Paint; StretchPaint while it opens or
closes); a translucent window first copies the screen under it into a scratch buffer, darkens it
there (DeclineByPixelShade) and pastes it back; tooltips (CToolTipManager, the NPC speech box
among them) and the cursor with a dragged item (XMOUSE) draw straight into the screen after the
windows.

**Routes.** The game's drawing of all this is left as it is. While a piece of UI is painted, the
operations into the screen carry its route, and the GPU executes them into that piece instead of
the screen's GPU buffer:

* a window's copy onto the screen → the window's layer: its own GPU buffer, shown at present;
* a translucent background's darkening → a `dim` under the window's layer, as the window shows;
  the scratch copy and its paste back are not executed;
* a tooltip's operations → a tooltip layer; the cursor's → the cursor layer.

The development check executes every operation as the game did, routes ignored: its shadows stay
the game's screen buffer.

**Scale.** A layer is shown at the UI size, around an anchor chosen by the third of the screen its
window rests in (left, centre, right; top, middle, bottom), so windows in one region keep their
arrangement; a window larger than the screen at that size is shown as large as fits; a resting
window is kept on the screen. A hover tooltip of a scaled window is shown by the real mouse, at that
window's scale. Full-screen windows are not layers. Every GPU buffer has a scale of its own: a
window's GPU buffer is made at K × the UI size (rounded up), so a scaled window is as sharp as the
world; tooltips and the cursor, whose operations are kept for the frame, are executed at present
straight onto the frame at their scale (their translucency over what is really under them).

**Mouse.** A point over a scaled window is mapped back into the window's own rectangle before the
game reads it. The cursor layer (the cursor, an item being dragged) is drawn at the UI size around
the real mouse, so a dragged item is as large as the scaled window's cells it goes into.

**Present.** The primary has no GPU buffer and no pixels of its own: a Blt onto it is the present
of its source. The render thread draws that source's GPU buffer into the swap chain (scaled to the
window, its shape kept, debanded), then the weather, then the layers in the game's order (windows
with their dims, tooltips, the cursor), then the FPS counter; a video replaces the scene.

A frame waits for the swap chain (one frame queued) unless the next frame is already in the stream:
then it is not shown, but its operations are executed (the GPU buffers are persistent). So the
newest frame is shown at each refresh, at most a frame late: at 62.5 game frames a second on a 60 Hz
display, 2.5 a second are not shown. (Skipping every frame the swap chain could not take at once
dropped a third of them: the frame shown is released a little after the next refresh, often after
the next game frame.) Measured on the iGPU in the village: about 7 ms of GPU time a frame.

**Thumbnails.** The redrawn thumbnail beside a save is read back from the GPU buffer the game paints
the view into for it, at K.

## 8. The scale K, and GPU buffers made again

K = ⌈the screen's pixels per game pixel⌉, 1 to 4. When the window changes size so that K changes,
every GPU buffer is resampled to the new K at once, and the game is asked to draw again what it can
(`draw::repaint`; done on the game thread before its next frame):

* the world: the view's `Invalidate(NULL)` (CViewPort, POQ.exe `0x5AE10`): its next paint draws
  every cell, object and fog strip of the view;
* the UI: every top-level window's `Invalidate(NULL, FALSE)` (CUIObject, `0x181590`; the game has
  no repaint of all windows), hidden ones drawn when they are shown. A window whose scale changes
  (the UI size, a window of another size) is invalidated as its scale changes.

A **lost device** (a driver reset) is made again with everything on it. Of the GPU buffers:

* what the game makes again — the world's buffers, the windows', and the scratch buffers it fills
  anew each time it uses them (the scene fade's two, the tooltips') — the game thread marks
  (`follow::remade`, an `OpHold`), and the game draws it again as above;
* the others (a panel's buffer drawn once, the weather's drops, a speech bubble) are kept in memory
  once they have not changed for 30 frames (read back, two a frame at most), and made again from
  that copy, as the original's buffers in system memory outlived a lost screen. In the village:
  six buffers, 2 MB at K = 2;
* the light's grid and factors are kept as last sent and uploaded again; pictures and glyphs are
  uploaded again as they are next drawn.

The game is not told: its own buffers are intact, so nothing of its restoring runs.
## 9. Pixels the game reads

Without the game's own drawing (release), its buffers hold nothing; the places it reads them are as
closed a set as the places it writes them: Gfx3D's `GetPixel` (through CGfxRenderDevice),
`SaveToXBmpFile` / `SaveBMP` (a save's thumbnail file), `BMP_CopyScreen` (the screenshot key), and
GetDC on a surface. Each is given the pixels from the GPU buffer, read back and reduced to 1x 565.
Who calls GetPixel, and what for, is found before the game's drawing is turned off, so that what it
reads means what it meant (a redrawn picture's edge is not the original's).

## 10. The check (development build)

The file `<game>\check` makes the next frame compare every GPU buffer with its game buffer: the GPU
buffer read back and reduced to 1x, against the copy of the game's pixels the `check` operation
carries. Logged per buffer: pixels the GPU covers where the game's are keyed, leaves see-through
where the game drew, or shows in another colour (a channel more than 48/255 off; the redrawn
pictures and text account for less). A buffer with more than 0.1% of such pixels, or every buffer
when the file has anything in it, is saved as `<game>\poqhd_check\<buffer>_<w>x<h>_{game,gpu}.png`.
A difference outside the redrawn pictures and the text means a call not followed, or followed
wrongly.

The file `<game>\trace`, `buffer x0 y0 x1 y1 [frames]`, logs every operation executed into that
rectangle of that buffer for that many frames (1): what drew a pixel, in order, with its picture's
hash and whether its redrawn version was used; a line of text with its characters, their places and
advances.

The file `<game>\lost` loses the device as a driver's reset does (section 8): the buffers made
again from their kept copies are logged.

To come: a 1x 565 shadow of each GPU buffer executing the same operations with the game's own
arithmetic (the formulas of section 4, the original pictures, the game's text bitmaps), so that a
difference names the operation that made it.

## 11. Code

C++23 (clang, libc++, no exceptions, no RTTI), in `src/draw/`:

* `ops.hpp`, `stream.cpp`: the operation records and the stream (game thread → render thread).
* `gfx3d.hpp`, `gfx3d.cpp`: Gfx3D's object layout, taking its functions over at their thunks.
* `follow.cpp`: the hooks on Gfx3D, the light painters and DirectDraw → operations; buffers → GPU buffers.
* `pictures.cpp`: picture entries, hashes, redrawn versions (packs, own files), lifetime.
* `text.cpp`: lines of text from the characters painted.
* `ui.cpp`: the window manager, routes, layers, the UI scale, the mouse over scaled windows.
* `gpu.cpp`: the render thread's executor: GPU buffers, batches, atlas, shaders, present, layers.
* `check.cpp` (development): shadows, the 1x forms, the comparison.

The DirectDraw emulation, audio, video, settings and the menus' layout stay C.

Removed with this design: record lists and everything around them (carrying, covering, pruning,
losing, patch pictures, joined pieces), the squares the game's frame showed through, the frame
slots' record copies, the menus' overlay of redrawn pictures over the frame, the UI windows' pixel
copies and the window paints left out of the game's screen, pixel diffs and undoing for tooltips
and the cursor, PoqHD's CPU lighting and glow in the game's pixels, `gpu_draw=0`.

## 12. Stages

1. Operations, GPU buffers, present with the UI (windows and their translucent backgrounds at the
   UI size, tooltips, the cursor, the mouse); the modes the game uses in play (keyed, opaque, 50%,
   levels, alpha, fills, text, the light painters, copies, Blt); the check. The world view, the
   UI and the menus drawn entirely on the GPU.
2. Every remaining mode and primitive of section 4, decoded and checked; glow; thumbnails.
3. K and UI size changes, lost devices.
4. The release build without the game's own drawing (section 9); the iGPU's and the CPU's load
   measured and tuned.

Sound is taken over the same way, on its own (`docs/audio.md`): the game's sound library (Mfx), its
music and the videos' sound on one engine.

## 13. The original's errors corrected

The GPU draws what the game meant, not its arithmetic's shortcuts (the check's reference stays the
original). Each correction:

* **Scene fade.** The fade between scenes (POQ.exe `0xA6770`) steps through a pixel shade's levels at
  counter / 3, a level every three ticks; its last two ticks to black are a Clear. On the GPU the
  level is counter / 3 itself, the shade's two tables around it mixed (`fade_tables`): a step every
  tick, on to black.
* **Light.** Per cell in the original; per pixel, bilinear between cell centres (`light_smooth=2`).
* **Banding.** 16-bit colour steps are smoothed at present (deband).
* **Silhouettes (flags 0x12).** The game softens a silhouette's edge pixels by hand; the GPU draws
  the silhouette smooth at K.
* **Text.** Drawn in a font at the screen's resolution; control characters the game paints as
  blanks (a tooltip line's leading tabs) are not text.
* **The UI at its own size.** Windows, tooltips, the cursor and a dragged item at the UI size.
* **Frames.** The newest frame at each refresh, at most a frame late (section 7).
* **Scaled paints.** Gfx3D's StretchPaint draws an RTBMP only with flags 0, 1 and 0x100: the others
  the scaled effects (their data's flags) and the text's inline icons (`&2`, `&3`) ask for drew
  nothing. The GPU draws them in their modes. A paint drawn smaller (the map) is averaged over each
  pixel's footprint, not sampled at one point.
* **Lost devices.** Buffers the game drew once are kept and come back (section 8).
* **Effects' glow** (`effect_glow`, on by default). The effects (POQ.exe `0x3D500`: spells,
  projectiles) the engine could only make 50% translucent are blended by brightness: a bright pixel
  lightens what is there (screen), a dark one stays a 50% mix (`Blend::glow`). Not yet seen in play
  (no effect in the village tested).
