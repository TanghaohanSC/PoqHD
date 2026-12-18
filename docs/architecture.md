# PoqHD drawing architecture: the game's drawing library, on the GPU

The game draws its whole picture in software, into 16-bit buffers, through one library (Gfx3D.dll)
and a handful of DirectDraw calls. PoqHD implements that library on the GPU: every call is carried
out on a GPU buffer, as sharp as it is shown, with the redrawn pictures and text drawn as
text. What reaches the screen is the GPU buffer the game presents. There is no path on which the
game's own pixels are shown in place of drawing PoqHD did not do: a call not implemented is a bug of
PoqHD, found by the development build's check, not a case the design allows.

The development build also runs the game's own software drawing, as the reference the check compares
with. The release build does not: the game's buffers are not drawn, and the few places where the
game reads pixels back (section 9) are given them from the GPU.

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
of so many texels a pixel (section 8), RGBA8, premultiplied. Its alpha is 1 where the buffer holds a
colour and 0 where it holds the colour key (0xF81F), with the sprites' redrawn edges in between
(section 5): a keyed copy lets through what the buffer's key lets through, and keeps those edges
smooth. Of each the rectangle outside which all is see-through is known (`covered`): a keyed copy is
drawn no larger. The view's overlay, copied over the world in every frame and nearly always empty,
costs nothing.

A GPU buffer starts as its buffer starts: a DirectDraw surface black (its memory is zeroed), an SBMP
made from a picture as that picture. Released with its buffer (Release, the SBMP's destructor). The
development build logs every destination that has no GPU buffer.

Measured in the village (load, walk, talk, inventory, map): 42 buffers drawn into — three 1280x720
surfaces (the back buffer every frame, the world buffer when it changes), six 1280x720 SBMPs (pages,
UI composition), three 600x150 dialogue buffers, about fifteen UI buffers between 41x185 and
1024x163, and thirteen 2x10 / 3x3 surfaces the game fills pixel by pixel. About 170 MB of GPU buffers
at two texels a pixel.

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
| `fill` colour | Clear, FastClear16, Rectangle (filled), colour-fill Blt | a clear of the rectangle |
| `pixels` runs of one colour | SetPixel, Line, Rectangle (outline) | solid quads, one per run |
| `dim` kind | Decline (level 1–4: >> level, 5: black), DeclineFast, DeclineByPixelShade (table), Flat/Flat3232 (light map n/8) | what is there multiplied (by the blending); through a table: read and replaced |
| `text` line | DrawLine, CTextDevice::Out/OutInt (characters painted through CFontBuffer; control characters, a tooltip line's leading tabs, are not text) | DirectWrite glyph runs |
| `particles` rain streaks, snowflakes | CRAIN::Paint, CSnow::Paint, in place of the drops they paint (`weather_hd`) | a quad each: a streak along its fall, a soft round flake |
| `picture` | SBMP::Build, the picture constructors drawn into a GPU buffer | the picture drawn opaque |
| `present` buffer, rect, overlays | the Blt to the primary | the GPU buffer to the swap chain, then the overlays |
| `create` / `free` GPU buffer | first use, CreateSurface; Release, destructor | allocate / release |
| `shot` buffer, rect | a save's thumbnail | read back as it is (section 7) |
| `pull` buffer | before the game reads a buffer (release) | read back, 1x 565, into its memory (section 9) |
| `check` (development) | every so often | compare with a copy of the game's buffer |

Operations are small fixed records in chunks (no allocation per call); a text line's characters, a
weather paint's particles and a check's pixels follow their operation in the chunk. An operation is
put with its fields 0, so a field its maker leaves is empty, never an earlier operation's bytes. Operations hold no pointers into the game
process, only buffer and picture numbers and data of their own: the executor can be moved into a
64-bit process of its own (the stream over shared memory, pictures in a shared heap), taking the
redrawn pictures and the GPU buffers out of the game's 32-bit address space.

Each operation is one draw call (a quad, or its runs and glyphs as rectangles of one call): about
50 a frame in the village, too few for batching to pay. A fill beside the one before it, of the same
colour, is made part of that: what has not been seen of the map is blacked out square by square,
900 of them in a repaint, about 60 fills then.

**The cheapest form that is right.** A draw that needs neither what is there nor the original's
outline is drawn by a shader without them: with one sample where the source is not made smaller
(`ps_draw_one`), with four where it is, to half at most (`ps_draw_four`; more: the mean over the
pixel's footprint, `ps_draw`). One that is a copy texel for texel (opaque, unlit, the source at the
target's density on whole pixels) is the GPU's copy (CopySubresourceRegion); a fill is a clear of
its rectangle (ClearView, where the driver has it; a solid quad otherwise). A quad's pixels and its
scissor are the same set: those whose centres the rectangle holds.

Most draws, the lit scene among them, put the source's own colour over what is there or in its
place. For those the shader does that and no more: its samples, the light times them (`lit_over`:
on the premultiplied colour, no division). The other colours and mixes (`mixed`) are arithmetic a
shader works out for every pixel whether the draw asks for it or not, unless it branches past it.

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

**The original's pixels.** An entry is made from what the game's picture object holds, read by
PoqHD (`xbm.hpp`), not painted by Gfx3D. The game's library reader (POQ.exe's own) hands Gfx3D a
picture's data as it is in the file (an "xbm": a 64 byte header, then the alpha channel if it has
one, then the pixels), and the object Gfx3D makes of it keeps that data and decodes nothing: an
RTBMP points at its lines of runs (per line a count of bytes that show nothing, a count of bytes of
pixels and the pixels, until the line is full; each line's offset in a table before them), at its
alpha channel (a byte a pixel, or in runs of the same form, nothing where there is no run) and
copies the header; an SBMP has the pixels themselves, those of its key colour showing nothing. All
500,589 pictures of the game's 22 Libs are RTBMPs, 16 bits, 565, keyed F81F; 6,815 have an alpha
channel, 4,690 of them in runs. The pixels read are what a redrawn version is found by (FNV-1a over
them and the size), so they are to be what Gfx3D paints, pixel for pixel: the development build
paints every picture it reads with Gfx3D as well and compares, and does so for every picture of
every Lib when asked (section 10): none differs.

**Outline.** A redrawn picture covers exactly the pixels its original covers: the GPU takes the
coverage from the original's pixel under each point (nearest; an alpha channel filtered only among
the pixels the original covers), the colour from the redrawn version. The original pictures meet
pixel for pixel at 1x (the ground's diamonds, the black diamonds over what has not been seen, the
896x32 fade strip that softens that black's edge), and so they meet at any size; a redrawn version's own
soft edge, or a filtered key edge, would leave the seams between them see-through (a grid over the
black). A redrawn version is fitted to this when it is read (`fit_outline`): its alpha the
original's coverage, its colour carried into the texels of the outline the redrawing left
see-through. The sprites (`sprite.pak`) stand alone and keep their own redrawn outline.

**Pictures PoqHD adds** (`library.cpp`). A picture's number is its library's first number and
its place in the library: `Res\Combination.json` lists the game's 14 libraries (name, first number,
262,144 numbers each; a number's bits 18 to 23 tell its library), POQ.exe reads the list through a
C++ stream and opens `Res\<name>.lib` for each. PoqHD's own library, `PoqHD\poqhd.lib`, is added to
the list as the game reads it (`files.cpp` gives a stream its file changed as it gives the others:
`std::_Fiopen` among POQ.exe's imports), by the name `..\PoqHD\poqhd` and from number 13,631,488,
the megabyte after the game's last; a list that is not as expected, or no such file, and the list
is the game's and nothing names the pictures. The file is in the game's format, written by
`hdart/library.py` (which, as its check, writes all the run pictures of the game's `ResUI.Lib`
again byte for byte): for each picture the xbm in runs, then the 44-byte record a table names (11
ints, the xbm's number the seventh). A picture in it has the size the game's have (in the bag
28x28) and is drawn like them: its redrawn version is found by its hash among the others'. The
first is 《大众软件》 in the bag (`library::magazine`, named by `tables.cpp`'s item_49), made of the
cover of the magazine's 13th issue of 2002, the one with the game on it (`hdart/magazine.py`).

**Parts.** Of a picture painted with its alpha channel, the part painted is a picture of its own
(`pictures::of_alpha`): the fade strip is many cells side by side whose alpha the game rewrites, and
a part drawn larger than the game's pixels would be mixed at its edge with the cell beside it. Its
alpha is read at every such paint, as the object has it then, all 8 bits of it (section 13).

**Which object shows which.** An entry is found by the game object's address until the object is
built again (Build) or gone: a later object at the same address is another picture. Gone means its
destructor *or* its deleting destructor (`gfx3d::take_delete`): the compiler put the destructor's
code into the latter, which is what `delete` calls, so the exported destructor alone never sees the
pictures of a map left behind.

**Reading.** A redrawn version (packs and own files) is asked for when the game thread puts an
operation that draws it, a frame or so before the render thread executes it; the render thread
waits for it while a loader reads it, and reads it itself if no loader has begun. A picture that
has a redrawn version is never drawn as its original: a GPU buffer that persists (the world, a UI
panel drawn once) holds the redrawn form from the first operation, with nothing to draw again
later. A pack's redrawn version is let go once uploaded, and read again if its texture is let go.

## 6. Light

Each light painter is an operation: the scene (the world's GPU buffer through the frame's light
grid), sprites lit per pixel, by row, at one level. On the GPU the light is per pixel, bilinear
between cell centres: the grid is a texture of each cell's factors for red, green and blue (half
floats), made from the cells' levels and the level table when either changes, and one filtered
sample of it is a pixel's light. The effects' glow
(`effect_glow`) is a GPU blend of the 50% effect draws. Neither changes the game's own pixels any
more: where the game's drawing runs (the development build), it is the original's.

## 7. The UI, and presenting

The game composes its UI into the screen buffer with the world: every top-level window (a
CDialogBox in CUIWinManager's z-order list) paints itself into its own buffer, which
CDialogBox::Paint copies onto the screen (CGfxRenderDevice::Paint; StretchPaint while it opens or
closes); tooltips (CToolTipManager, the NPC speech box among them) and the cursor with a dragged
item (XMOUSE) draw straight into the screen after the windows. What is translucent, a window or a
tooltip, first copies the screen under it into a scratch buffer, darkens it there
(DeclineByPixelShade) and pastes it back.

**Routes.** The game's drawing of all this is left as it is. While a piece of UI is painted, the
operations into the screen carry its route, and the GPU executes them into that piece instead of
the screen's GPU buffer:

* a window's copy onto the screen → the window's layer: its own GPU buffer, shown at present;
* a tooltip's operations → a tooltip layer; the cursor's → the cursor layer;
* a translucent background's darkening → a layer of its own right under its window's or tooltip's:
  it darkens the frame, whatever is there (a tooltip over a window darkens the window). The copy
  into the scratch buffer and the paste back are not drawn: nothing reads the screen's GPU buffer
  within a frame, and one that is not shown need not be drawn;
* the copy the cursor keeps of what is under it → nowhere: nothing of the game reads it (its two
  readers, POQ.exe `0xA09D0` and `0xA0A20`, have no callers), and a frame's world
  would have to be drawn for it alone.

So the screen's GPU buffer has the world and no windows, and a scratch buffer nothing: there the
check finds the two buffers different, and each window's own buffer the same.

**Scale.** A layer is shown at the UI size, around an anchor chosen by the third of the screen its
window rests in (left, centre, right; top, middle, bottom), so windows in one region keep their
arrangement; a window larger than the screen at that size is shown as large as fits; a resting
window is kept on the screen. A window that slides in begins, in the game, just off the game's
screen: around an anchor that is not the edge it comes from, that is far off the screen shown (320
of the game's pixels at 1.5 for the character's window, eleven frames in which nothing is seen), so
it is put just off the screen as shown when the game begins its slide (`CDialogBox`'s
`0x1805B0`), a whole count of the game's steps from where it rests. A hover tooltip of a scaled
window is shown by the real mouse, at that window's scale. Full-screen windows are not layers. A
window's GPU buffer is made for the size the window is shown at (section 8), so a scaled window is
as sharp as the world; tooltips and the cursor, whose operations are kept for the frame, are
executed at present straight onto the frame at their scale (their translucency over what is really
under them).

**Mouse.** A point over a scaled window is mapped back into the window's own rectangle before the
game reads it. The cursor layer (the cursor, an item being dragged) is drawn at the UI size around
the real mouse, so a dragged item is as large as the scaled window's cells it goes into.

**Present.** The primary has no GPU buffer and no pixels of its own: a Blt onto it is the present
of its source. The render thread composes the frame straight in the swap chain's back buffer: that
source's GPU buffer, then the layers in the game's order (windows with their
dims, tooltips, the cursor), then the FPS counter (text as the game's is, DirectWrite glyphs drawn
by the GPU); a video replaces the scene, its frames uploaded from the decoder's own buffers.

**The screen drawn once.** The source has the frame's pixels (section 8), and where the picture
fills the window the frame is that buffer pixel for pixel. What is drawn into the buffer then goes
into the frame by the same draw, as a second render target (`Target::also`; a copy or a clear is
done for both), from the operation on that covers the buffer whole, in play the lit scene: when the
present comes the frame has the picture, and nothing is copied into it. The buffer keeps its own
pixels all the same: the game's next frame may draw onto them, or read them (a scene fade's first
frame). Where the frame is not the buffer (bars beside the picture, a frame whose operations came
in two parts) the buffer is copied into it.

**One frame a refresh.** The render thread gathers a frame's operations, waits until the swap chain
takes a frame, and takes what has come meanwhile: the newest frame is shown, at most a
frame late, the ones before it are not (at 62.5 game frames a second on a 60 Hz display, 2.5 a
second). Frames are shown at once: in the swap chain a newer one replaces one not shown yet, so it
takes a second while the first waits for its refresh, and the GPU draws on. Taking one at a time had
the GPU wait for the display after every frame, a frame's time counted in whole refreshes: one of
14 ms took three refreshes of a 144 Hz display, 48 frames a second from a GPU idle a third of the
time. Frames shown each at a refresh (the clock locked to the display: one frame a refresh, none
replaced) would queue there, every one a refresh late: those it takes one at a time. There is no
setting to wait for the refresh otherwise: nothing tears either way (the window is composed), it
would only show every frame later. Of all that was gathered it then executes what can be seen (`plan.cpp`): what is drawn into
a buffer that is later drawn over whole, with nothing having read it, is passed over. In every frame
that is the screen's clear and the ground copied onto it before the lit scene covers both; of a
frame not shown it is nearly all. Executing first and waiting after had each late frame cost a whole
one more, which made the next one late: a GPU that needed 11 ms a frame showed 19 a second.

Measured on the iGPU (AMD Radeon, two compute units), village, with the `time` file (section 10):

| The picture's height | Shown in | A frame |
| --- | --- | --- |
| 1080 | a 1284x722 window, the map open | 3.1 ms |
| 720 | 3840x2160, full screen | 9.0 ms |
| 900 | 3840x2160, full screen | 9.2 ms |
| 1080 | 3840x2160, full screen | 7.5–7.7 ms |
| 1200 | 3840x2160, full screen | 11.9 ms |
| 1440, 1600 | 3840x2160, full screen | 12.6 ms |
| 2160 | 3840x2160, full screen | 9.0 ms |

The game's 62 frames a second in each, with the map open over the game too (1440: 14.1 ms a frame,
17 in those that draw the map anew), and at 6400x3600 (13 ms). This GPU lowers its clock when it
has time to spare, keeping itself about two thirds busy: the times are to be compared with each
other, and a change that saves work shows in them only when the GPU is kept busy.

So measured (1440 high in 3840x2160, the lit scene drawn six times a frame): the lit scene took
4.1 ms and the frame's copy of the screen 1.4. With the shader that does no more than the draw asks
(section 3) the scene takes 2.85; drawn into the screen's buffer and the frame at once (above) 3.4,
and there is no copy: 5.5 ms of every frame became 3.5. At 7680x4320 the release build showed 54
frames a second from a GPU busy all the time; it shows the game's 62 from one busy nine tenths.

**Thumbnails.** The redrawn thumbnail beside a save is read back from the GPU buffer the game paints
the view into for it, as sharp as that is.

## 8. The buffers' densities, and GPU buffers made again

How many texels a GPU buffer has for a pixel of the game's (`Density`, set by the game thread with
an `OpHold`):

* the game's screen (the buffer it presents): as many as the frame, whatever fraction that is. It is
  drawn anew for each frame and shown as it is;
* the others a whole number, ⌈the frame's pixels a game pixel × the scale it is shown at⌉, so that
  what the game moves within a buffer (it scrolls the world by copying it onto itself) stays as it
  was drawn;
* of these the world's no more than 2, the redrawn pictures' own: it is made of nothing else. The
  windows' have text too, and go on.

With the screen at a whole number as well, a picture 1440 high was drawn at 5120x2880 and then made
smaller to 3840x2160: 22 ms a frame, 30 frames a second.

When the window changes size so that a buffer's texels change, it is resampled at once, and the game
is asked to draw again what it can (`draw::repaint`; done on the game thread before its next frame):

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
  six buffers, 2 MB at two texels a pixel;
* the light's grid and factors are kept as last sent and uploaded again; pictures and glyphs are
  uploaded again as they are next drawn.

The game is not told: its own buffers are intact, so nothing of its restoring runs. Until a device
is made again (the driver may refuse for a while), each frame tries once more; meanwhile the
operations' bookkeeping (pictures made and let go, buffers held, tables, the light) goes on without
a device, so that what is made again is what the game has now.

A GPU buffer's or a picture's texture is at most the device's largest (8192 at feature level 10,
16384 from 11): one that would be larger has fewer texels a pixel.

## 9. Pixels the game reads

The release build carries out none of the game's drawing (`game_draws` is false): Gfx3D's drawing
functions and the light painters are not called (`follow::reference`), and DirectDraw's copies and
fills are not done in the surfaces' memory. Its buffers hold nothing it drew. What the game learns
from a drawing call is kept: each returns what Gfx3D's would, 1 if it drew something and 0 if its
clip left nothing (`follow::result`, from the clip and the sizes); the development build, which runs
both, logs a call where the two differ (none in the village).

The places the game reads its buffers are as closed a set as the places it writes them:

* Gfx3D's `GetPixel`, reached only through CGfxRenderDevice (its vtable at +0xC); not reached in the
  village;
* `SaveToXBmpFile` / `SaveBMP` of a buffer: a save's thumbnail (the `.scn` picture);
* PoqHD's weather, which takes a sprite's colour from its pixels;
* `BMP_CopyScreen`: only the Print Screen key's poll, which PoqHD turns off (it saves the screenshot
  itself, as PNG); its other wrapper has no callers;
* GetDC on a surface: only the game's debug overlay, not reached; logged if it is
  ("Surface::GetDC is not supported").

Before each of the first three reads, the buffer is **pulled**: an `OpPull` has the render thread
read its GPU buffer back, reduce it to 1x and turn it into 565 (alpha under a half: the key colour; a
colour equal to the key moved off it by one green step), and the game thread waits for it (2 s at
most, logged) and copies it into the buffer's memory. A buffer is pulled again only if operations
have gone into it since (a count per GPU buffer).

PoqHD itself calls none of Gfx3D's drawing either: a picture's pixels and its alpha channel are read
from the picture object's data (section 5). Only the development build's comparisons paint with
Gfx3D, onto canvases of their own.

Measured in the village, the release build against the previous one (which still drew in software
as well): the game's CPU time 10.5% of a core standing, 14.4% walking, against 17.8% and 23.6%.

## 10. The check (development build)

The file `<game>\check` makes the next frame compare every GPU buffer with its game buffer: the GPU
buffer read back and reduced to 1x, against the copy of the game's pixels the `check` operation
carries. Logged per buffer: pixels the GPU covers where the game's are keyed, leaves see-through
where the game drew, or shows in another colour (blocks of 8x8 whose mean is more than 12/255 off in
a channel: the redrawn pictures change the detail, not the mean, so the world is 0.00% off even in
the dark; the UI's redrawn pictures are a little lighter or darker in places). A buffer with more
than 0.1% of such pixels, or every buffer when the file has anything in it, is saved as
`<game>\poqhd_check\<buffer>_<w>x<h>_{game,gpu}.png`. A difference outside the UI's redrawn pictures
means a call not followed, or followed wrongly; or a buffer the GPU leaves alone on purpose (the
scratch buffers, what is under the cursor: section 7). PoqHD's rain and snow are not the game's
drops: while it snows the screen's buffer is a few percent off, flake by flake (with `weather_hd=0`
the game's own drops are drawn, and compared like everything else).

The file `<game>\trace`, `buffer x0 y0 x1 y1 [frames]`, logs every operation executed into that
rectangle of that buffer for that many frames (1): what drew a pixel, in order, with its picture's
hash and whether its redrawn version was used; a line of text with its characters, their places and
advances; in brackets what was passed over (section 7).

The file `<game>\lost` loses the device as a driver's reset does (section 8): the buffers made
again from their kept copies are logged.

Every picture PoqHD reads from a game object (section 5) is painted by Gfx3D as well, onto a canvas
of the key colour, and the two compared; its alpha channel against Gfx3D's paint with it on black
and on white, which tells the alpha it blended with to about a 565 step. A picture not read as
painted is logged. With the file `<game>\read_check` there, every picture of every `Res\*.lib` is
made as the game makes it (CreateXBmp) and compared so when the menus make their first picture, a
line per Lib logged: 500,589 pictures, none read otherwise than painted; of the 6,815 alpha
channels none otherwise than painted with, once what Gfx3D's paint leaves out is counted (section
13: 638,630 pixels).

The file `<game>\time` measures the GPU's time for 10 s (timestamp queries): a frame's on average
and at worst, by stage (the operations into the GPU buffers, the scene shown, the layers, the
rest), and the first frame operation by operation, its dearest twelve logged.

Where the process hangs, what its threads spend their time on and what its memory holds are asked of
ProcDump, Windows Performance Recorder and VMMap, which need nothing in the DLL; the
`ddraw.dll+offset` of an address is found in `build\dev\ddraw.map`.

The development build is also the one to play with when something wrong is to be found. Its log's
lines begin with the time of day (a screenshot's name has the time too), and the logs of its earlier
runs are kept, `<game>\poqhd_logs\<when last written>.log`, the newest 30: the release build has the
one log, begun again at each start. What it writes besides, it writes only where asked: by the files
above, by the folder `<game>\hdart_dump` (every picture the menus make saved there as
`<hash>_<w>x<h>.png`, the hash its redrawn version is found by), by `<game>\hdart_lib\libs.txt` (the
pictures of the Libs it names).

The story's scripts are tried through the engine's own command line (`dev/console.cpp`). EasyRPG.dll
carries out lines of text, its makers' commands among them (`goto <room>`, `flag <name> <value>`,
`create <class>` for a character or a thing of the story, `team <id>` for a companion,
`experience <points>`, `c_changeint <attribute> <by>`, `kill <id> 4`, `objlist`; `help`), for a
person with rights enough. (A level gained so brings its points as any does: they are spent in the
character's window, its 升级 button, which opens the skills' window with its + buttons, or by
`c_extrause2 player <skill's alias> <points>`; a skill is put into a quick slot by a click on its
picture and a click on the slot, and taken into the hand by the slot's key. `movepos player <x> <y>
0 0` walks the hero as a script does, the view staying where it is; `create` makes a character
the scene does not show; `experience <points>` sets the player's whole experience.) Four lines are
ours, for what the engine has no command: `item <alias> [<level>]` makes the item of a row of the
tables (the engine's own maker of them, by the row's alias) where the player is and takes it;
`set <number> <name> <value>` sets a number of any object (`HP_MAX`, `HP`, `DP`: the game shows it
when the engine next tells it); `slay <dying> <killer> [<how>]` has an object die by another's hand
through the engine's own function, which shares the experience (a companion as the killer: what the
hero gets of a kill not his own; a monster inside a thing of the room, as a 兵马俑 in its statue,
shares none); `hear on|off` logs every message between the game and the engine, those that are not
text with their numbers (`$528 <object> <HP% and BD% as two words> <HP and HP_MAX as two words> …`
is how the game learns of an enemy's health: the bar is drawn from the percentage, which the engine
works out of the whole numbers, so it is right above 65,535 too).
`tools/console.ps1 '<line>'` sends one to the game (WM_COPYDATA to a window of the DLL's); it is
carried out as the player's with those rights, by the game's thread that speaks to the engine, after
that thread's next refresh of it (USER_Refresh, every 0.77 s; not while the game is paused or in a
dialogue), and what the engine says to it is in the log. So a quest's state is set and its place
reached without a saved game there.

## 11. Code

C++23 (clang, libc++, no exceptions, no RTTI), built with CMake. What maintained libraries do is
left to them, each at a fixed version (`CMakeLists.txt`): OpenAL Soft (sound), dr_wav (WAV),
LodePNG (PNG), stb_image_resize (pictures made smaller), WIL (COM pointers and handles), MinHook
(hooks); Windows' own DirectWrite draws the text and Media Foundation plays the videos.

`src/draw/`, the drawing:

* `ops.hpp`, `stream.cpp`: the operation records and the stream (game thread → render thread).
* `gfx3d.hpp`, `gfx3d.cpp`: Gfx3D's object layout, taking its functions over at their thunks.
* `follow.cpp`: the hooks on Gfx3D → operations; buffers → GPU buffers; the results the game is given.
* `light.cpp`: the light painters followed, the light grid and its factors.
* `text.cpp`, `font.cpp`: lines of text from the characters painted; the font in place of the game's.
* `ui.cpp`: the window manager, routes, layers, the UI scale, the mouse over scaled windows.
* `pictures.cpp`: picture entries, hashes, redrawn versions (packs, own files), lifetime.
* `xbm.cpp`: a picture's pixels and alpha channel read from the game's picture object.
* `check.cpp` (development): the comparison.
* `gpu/`, the render thread: `render.cpp` executes the stream and composes the frame, `plan.cpp`
  finds what of it can be seen, `buffers.cpp` the GPU buffers, `paint.cpp` the drawing operations, `textures.cpp` the pictures' textures,
  `type.cpp` the glyphs, `device.cpp` the Direct3D 11 device and its swap chain, `gpu.hlsl` the
  shaders, `measure.cpp` (development) `trace` and `time`.

The rest of `src/`:

* `main.cpp`, `game/game.cpp`: the DLL's start, and the moment POQ.exe's code is there to be changed.
* `ddraw/`: DirectDraw as far as the game uses it.
* `window/`: the game's window, its modes, and the system functions replaced for the game's modules.
* `game/`: the game's other parts changed: its picture's size, the menus' layout, the settings
  panel, the files it reads and their mistakes, the scripts' and the engine's, the pictures added
  to the game's (`library`), thumbnails, weather,
  pacing, camera, the input method, GBK text, the closed multiplayer, 4 GB of address space.
* `sound/` (`docs/audio.md`), `video/`.
* `base/`: settings, log, files, text, images, patching.
* `dev/` (development): the pictures saved for the art scripts; the pictures PoqHD reads compared
  with Gfx3D's paint of them.
* `third_party.cpp`: the libraries that are a header.

`tools/hlslc.cpp` compiles the shaders while building: the DLL carries their bytecode.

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
3. Changes of the window's and the UI's size, lost devices.
4. The release build without the game's own drawing (section 9); the iGPU's and the CPU's load
   measured and tuned (sections 3, 7 and 9).

Sound is taken over the same way, on its own (`docs/audio.md`): the game's sound library (Mfx), its
music and the videos' sound on one engine.

## 13. The original's errors corrected

The GPU draws what the game meant, not its arithmetic's shortcuts (the check's reference stays the
original). Each correction:

* **Scene fade.** The fade between scenes (POQ.exe `0xA6770`) steps through a pixel shade's levels at
  counter / 3, a level every three ticks; its last two ticks to black are a Clear. On the GPU the
  level is counter / 3 itself, the shade's two tables around it mixed (`fade_tables`): a step every
  tick, on to black.
* **Light.** Per cell in the original; per pixel, bilinear between cell centres.
* **Banding.** The game mixes, lights and fades in 16-bit colours; every GPU buffer and the light's
  factors have the full precision, so there are no steps to smooth.
* **Silhouettes (flags 0x12).** The game softens a silhouette's edge pixels by hand; the GPU draws
  the silhouette smooth at the buffer's density.
* **Text.** Drawn in a font at the screen's resolution; control characters the game paints as
  blanks (a tooltip line's leading tabs) are not text. The game lays its text out by the font's
  advances (`GetCxFont`), so the font is set as the game's own two are (`font\*.fnt`, measured:
  a head, a bitmap per code, then each code's advance): its ideographs as tall as the game font's,
  or as wide where that is less (a script wider than tall would not fit the cells the dialogs are
  boxed for), and its punctuation marks as the game font of that size sets its own. The 16 high
  font gives a mark its ink and little more (of an ideograph's 14 pixels ， has 3, ： 4, 。 5), the
  13 high one a whole cell; a font for Chinese sets every mark on a whole em, with which
  "属性升级点数：" no longer fits its 95 pixels and the colon went to a line of its own. So for
  the 16 high font a mark keeps a sixteenth of an em on either side of its ink and no more
  (`font::Marks`), in the advance the game is given and in the line laid out alike. With `hdtext`
  off the lines are drawn with the game's own glyphs, read from the SBMP the font builds each in
  (a member of CFontBuffer at +0x874).
  The font is the one PoqHD brings, LXGW WenKai GB (its Medium, `PoqHD\fonts`; SIL OFL 1.1), which
  has every character the game's texts use: the files of that folder are a DirectWrite font
  collection of their own, not installed, and GDI has them for the game's process, where the input
  method's window is given the font by its name. The settings' family is looked for among them,
  then among Windows' fonts; then PoqHD's own, then 微软雅黑.
* **The UI at its own size.** Windows, tooltips, the cursor and a dragged item at the UI size.
* **Rain and snow** (`weather.cpp`, `weather_hd`). The game paints a raindrop as an opaque 2x10
  block, lighter downwards, and a snowflake as a 3x3 block, at whole pixels: blocks of bars and
  squares on a large screen. Its two paint functions give the GPU the drops instead: a streak along
  the drop's fall, as long as its way in a tick, as light at its head as the drop's last row and
  fading to its tail; a soft round flake, half as strong where the block ends. They are drawn into
  the same buffer at the same point of the frame as the game's, so what the game draws after them
  (a cutscene's black bars, the windows) is over them. As many as the original has for the
  picture's area (the game counts for 640, 800 and 1024 wide screens).
* **Frames.** The newest frame at each refresh, at most a frame late (section 7).
* **The loop's clock** (`pacing.cpp`, the pacing setting). The game makes a tick every 16 ms, 62.5 a
  second, and draws a frame in each: no display shows those evenly (at 60 Hz, 2.5 a second are never
  shown). Locked, the main loop's clock counts the display's refreshes in place of the time: a tick
  every refresh at 60 Hz, every second one at 120, each frame shown as long as every other, the
  game at 96% of its speed. The loop's wait between ticks is then by that clock too, on a timer as
  fine as it: its Sleep, which counts the time, woke it before a tick was due, and it drew the frame
  it had again. A display at a rate that cannot be locked to (144, 165 Hz: the speed would be more
  than 6% off) is set to the highest rate its mode has that can (120), while a borderless window
  covers it and the clock is to be locked (`window::fit_display`): only the rate, and its own again
  when the window is one no more, the setting another, or the game ends (Windows sets it back
  itself if the game ends in any other way).
* **The input method** (`typing.cpp`). The game reads its keys as they are pressed and never turned
  the input method off: with a Chinese one every key of play also began a word in the input method's
  window, which the game placed in a corner of the screen. The window has an input method only while
  an edit box that takes text has the keyboard: the control with the focus (`CUIObject::SetFocus`
  keeps the focused window at `0x555B54` and the control in it at `0x555B50`; the UI's keys go to
  that control, `0x19DB60`) is a CEditBox or CCombo, shown, and its style neither read only
  (`0x1000`), nor off (`0x10000`), nor digits (`0x80000`), nor a password (`0x100000`). Its windows are
  placed under the box as it is shown (at the UI size), what is typed as tall as the box. What it
  makes is given to the game as GBK (WM_IME_COMPOSITION's result, as WM_CHAR bytes), the game's own
  encoding: the system would turn it into its code page first, question marks where that is not
  Chinese.
* **Alpha channels** (`xbm.cpp`, `pictures::of_alpha`). Gfx3D's paint with a picture's alpha
  channel (the effects: flames, smoke, sparks; the fade strip) blends 4 pixels at a time with the 8
  bits of it (MMX) and treats what is left of a stretch of pixels, up to 3 at its right end, another
  way: with the upper 4 bits where the alpha is a byte a pixel, and not at all where it is in runs
  (4,690 of the effects' pictures: 638,630 of their pixels are never drawn, a row's right end, or
  all of a detail less than 4 pixels wide, a spark). The GPU draws every pixel with the alpha the
  picture has.
* **Scaled paints.** Gfx3D's StretchPaint draws an RTBMP only with flags 0, 1 and 0x100: the others
  the scaled effects (their data's flags) and the text's inline icons (`&2`, `&3`) ask for drew
  nothing. The GPU draws them in their modes. A paint drawn smaller (the map) is averaged over each
  pixel's footprint, not sampled at one point.
* **Lost devices.** Buffers the game drew once are kept and come back (section 8).
* **The story's scripts** (`scripts.cpp`). The quests are C++ compiled into EasyRPG.dll, a class for
  each room, character and thing of the story; a script's mistake is corrected in that code in
  memory, where it is the code known (the DLL's time stamp and size, then each place's bytes). A
  string a script gives that is not the one meant is another: of the engine's (the flag `caihua` for
  `caihuadao`: 长沙 never cleared 采花盗's cave; `taiebaojian` for 泰阿剑's `taiajian` at 骊山's rock;
  `bifangzhiyui`; the fame a dog's death tells of), or of ours where the engine has none (what 黑暗
  has on it in 大软老巢 is made of the table's row of 大众软件 and named so, not of 法经's; in the
  bag it is the magazine, section 5). An exit to an entrance its target's scene has not (始皇墓室 to 骊山's 2, for which
  the game takes the lowest) leads to the one meant (11, the tomb's door). Five characters' "may it
  die" methods (slot 10 of their classes' vtables) gave a quest's reward and set its flag at every
  death, the flag not looked at: they are taken over, and the reward is given once. A table's
  mistake is mended as the game reads it (`tables.cpp`), and so is a scene's (`scenes.cpp`: its
  characters' file, `scene\...\*.ONT`, is plain text, each character's place found by the id the
  script makes it with; three traps at the mouth of 衡山村's cave had a note or nothing for the id
  and were never made; 始皇陵内城's four gas traps, put in for four of its ropes after the script
  was written, had the editor's name and no line in the script: they are named, and the room's
  call that adds 27 ropes adds 23 and the four, `scripts.cpp`; 始皇陵外城's scene has more traps of
  three kinds than its script adds, and nine with the model of one kind (what is seen) under the
  name of another (what strikes): seven arrow traps named as boulders, a boulder named as an arrow
  trap, a rain of burning arrows with a poisoned stake's model. Each is made the kind its place
  tells, the three that stand in a line and the four of the same run of the file arrow traps, the
  one alone in a hall's corner a boulder, the one that ends a row of burning arrows from wall to
  wall one of them; the script's numbers are the scene's so, 23 pits for 22, 13 boulders for 18, 37
  arrow traps for 23). The engine's own code has three
  corrections (`engine.cpp`): its text files'
  lookup by number checks the number (without one's name's number an item ended the game);
  what takes a quest's things from the team takes those it counted before (by how the id begins,
  the one held on the cursor too: the hunter of 北地郡 paid for a wolf's bone he then left with
  the player); and a kill's experience is shared by weights none of which is below 0.05. The
  person's own weight, with the killed above the person, was written 1 - max(0.05, 0.05 a level)
  where the companions' is max(0.05, 1 - 0.05 a level): less than nothing from 21 levels on, so a
  person kept at a low level lost experience whenever a companion killed something far above, and
  with less than none was of level 99 at once, the level being found by comparing the experience
  as an unsigned number (now the companions' weight, and signed comparisons). The README lists
  each of all.
* **The texts' wrong characters** (`texts.cpp`): one typed for another that sounds or looks like
  it, one left out or typed twice, a name spelled another way than everywhere else (颖川 for 颍川,
  赢政 for 嬴政), an old spelling or a variant the dictionary knows where the rule is another
  (好象 for 好像), 401 places, each listed in `docs/text-corrections.md`. A `.dlg` file (the
  story's pages, what is said in the story, the descriptions, the names) is corrected as the
  game reads it, with the
  tables: a head, an index of each number's place, the texts one after the other, each its size,
  its fields under a key by their sizes and the size again, then how many bytes the texts are; a
  corrected text is made anew and all that follow are at their new places in the index. What the
  scripts say is strings of EasyRPG.dll, corrected in memory: in its place where the string is
  no longer, else it is one of ours and whatever held its address (the DLL's own relocations tell
  where) holds ours. A room's or a character's path and alias, and a name the engine looks up in a
  table (严屠夫, the row 严屠户 is made of), are not texts and stay.
* **The picture's size** (`resolution.cpp`). Any, where the game knew two, up to 8192x4320: a texture
  at feature level 10 is 8192 wide, and the view beside a small map goes no further (below). The view
  of the world is as high as the screen at any width (the game took 720 at 1280 wide, whatever the
  screen's height was). A size or UI size set in a game is there at once, by the game's own change of
  mode (`menus::remake_picture`), and what was in the middle of the view stays there (`camera.cpp`).
* **Small maps** (`camera.cpp`). A map smaller than the view (most rooms) is shown in the middle, not
  in the top left corner.
* **Effects' glow** (`effect_glow`, on by default). The effects (POQ.exe `0x3D500`: spells,
  projectiles) the engine could only make 50% translucent are blended by brightness: a bright pixel
  lightens what is there (screen), a dark one stays a 50% mix (`Blend::glow`). Not yet seen in play
  (no effect in the village tested).
