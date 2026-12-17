# Rewrite notes (branch gpu-draw; delete before merging)

Working notes for the rewrite described in `architecture.md`. Decisions, facts found, status.

## Decisions (with the user, 2026-12-17)

* Full takeover: PoqHD implements Gfx3D + DirectDraw drawing on the GPU. No OTHER, no fallback that
  shows the game's pixels. No compatibility with the old PoqHD code or ini; old logic deleted.
* Language: C++23 (clang 23.1.7 + libc++ of llvm-mingw-20261202, `-std=c++23 -fno-exceptions
  -fno-rtti`; verified expected/mdspan/print/deducing this compile). Not Rust/Zig (no gain; FFI and
  COM friction), not MSVC (not installed; clang more conformant; PDB possible with -gcodeview).
  C modules unrelated to drawing stay C. render_d3d11.cpp moves to C++23 too.
* "Twin" is renamed "GPU buffer" (one per game buffer).
* Release build eventually does NOT run the game's software drawing (stage 4); dev build runs it as
  the check's reference.
* The original's bugs are corrected on the GPU; only the check's 1x shadows reproduce its arithmetic.
  Every correction listed in the docs.
* The UI framework is part of the core (stage 1), not a later stage: routes during the window
  manager / tooltips / cursor paints, layers at present, per-buffer scale (windows at K x UI size).
  Keeps the old UI's knowledge (window list, anchors, dims, hover tooltip, mouse mapping).
* Sound taken over the same way, as its own track after drawing stage 1: docs/audio.md.
* 64-bit: the game stays 32-bit (SteamStub, no source); operations hold no game pointers (blobs by
  number) so the executor can later move to a 64-bit process (shared memory stream, shared texture
  presented in the game process). Not before drawing stage 4.

## Facts

* Hooking: every Gfx3D export is an incremental-link thunk (`jmp rel32`, at 0x71951000..0x71952900
  when loaded at 0x71950000; on disk ImageBase 0x10000000). Gfx3D's vtables hold the thunk addresses,
  POQ's CDD vtable points at its import thunks (→ the export = the thunk), and Gfx3D's internal calls
  go through the thunks too (e.g. DBUF::Paint thunk has 2 direct callers; Clear's body is only
  referenced by its thunk). So patching the thunk's rel32 catches every call. Outermost call wins
  (thread-local depth): Rectangle → 4× Clear, CFontBuffer::Paint → Build + SBMP::Paint, CDD::Paint
  → DBUF::Paint or BltFast, DBUF::Clear(c) → Clear(c,x,y,w,h).
* Gfx3D disassembly: `scratchpad\gfx3d_dis.txt` (llvm-objdump -M intel of the game's Gfx3D.dll,
  VA = 0x10000000 + (runtime VA - 0x71950000)). POQ disassembly: `scratchpad\poq_dis.txt` (AT&T,
  base 0x1D0000). analysis/gfx3d_primitives.md, poq_pixel_access.md, vtables.txt.
* RTBMP flags 8 helper (0x1004AA60): 29 levels via jump table at 0x1004C124; level L: each channel ×
  L/16 by summed shifts, 0 = black, 16 = identity, 17..28 add with saturation to the channel max.
* Main loop (0x219F50): `primary->IsLost()` → 0x218D20 (set display mode, force): recreates
  surfaces and calls SetWindowPos: too heavy for K changes; right for a lost device.
* Buffers drawn into (village: load, walk, talk, inventory, map): 42. CDD 1280x720 ×3 (back buffer
  every tick; world buffer), SBMP 1280x720 ×6, SBMP 600x150 ×3 (one gets ~70 ops a tick), SBMP
  640x48, 640x480 ×3, 1280x560 ×2, 238x35, 780x100, 778x100, 314x474, 138x167, 41x185, 1024x163,
  1024x20, 576x324, 640x356, 200x100; CDD 2x10 ×9 and 3x3 ×4 (filled by SetPixel). One 100x100
  16-bit buffer with a vtable not SBMP/RTBMP/CDD (vtbl 00AF0AB4 that run): identify.
* Runtime-seen modes not drawn by the old design: SBMP flags 0x500 (1280x720 → screen: the fade);
  CDD paint flags 0x500; DeclineByPixelShade into 1280x720 and into the 600x150 dialogue buffer;
  SetPixel into the tiny surfaces.
* Dialogue panel flow: back buffer region 340,570 600x150 copied (CDD paint flags 1) into a 600x150
  SBMP, DeclineByPixelShade on it, painted back (a blend mode) at 340,570.
* Old design bug to not repeat: pictures replaced in place (hdart_art_replace) while frames still
  reference them → a frame showed the next frame's pixels. New: pictures immutable, freed only after
  the render thread passed their last use.

## Status

* [x] Design (architecture.md, audio.md), branch gpu-draw pushed.
* [ ] Stage 1: done: ops.hpp + stream.cpp (blobs), gfx3d.hpp/.cpp, pictures.hpp/.cpp (syntax-checked,
  not linked: poqhd_hdart.c still defines the same C exports). Next: follow.cpp (buffers registry,
  Gfx3D thunk hooks -> ops), ui.cpp (from poqhd_ui.c: routes, layers), text.cpp, gpu.cpp executor,
  check.cpp; then delete poqhd_hdart.c, poqhd_ui.c, record lists, frame slots, and link.
