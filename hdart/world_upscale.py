"""
PoqHD world pictures: the exported Lib pictures upscaled, resumable.

  world/<Lib>/<hash>_<w>x<h>.png   (dev build Lib export, alpha 0 = colour key)
  -> world_out/<Lib>/<hash>.png    (RGBA, SCALE times the original)

As upscale.py (the menus): transparent pixels take their neighbours' colour
first, the colour is upscaled 4x with Real-ESRGAN (ncnn, the discrete GPU),
the outline as a picture of its own; the colour's coarse tone is set back to
the original's. Pictures are done in
batches; a batch already written is skipped, so it can be stopped and run
again.

The UI's pictures the same way, into their own folder:
  python world_upscale.py --src lib --dst ui_out --scale 2 --skip out

usage: python world_upscale.py [--src DIR] [--dst DIR] [--scale N] [--skip DIR] [--limit N] [Lib ...]
  DIRs are relative to the working folder (see common.py)
  --skip DIR: pictures that have a file of their own there (the menus') are left out
"""
import os, sys, argparse, shutil, tempfile, time
from concurrent.futures import ProcessPoolExecutor
import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import WORK, esrgan, fill_transparent, esrgan_in, esrgan_out, keep_tone

SCALE = 2
BATCH = 1500


def prepare(job):
    """the picture's colour (and outline) for Real-ESRGAN; returns what finish needs"""
    src, tmp_in, tmp_ref, h = job
    rgba = np.array(Image.open(src).convert("RGBA"))
    rgb = fill_transparent(rgba)
    Image.fromarray(rgb).save(os.path.join(tmp_ref, h + ".png"), compress_level=1)
    ph, pw, keyed = esrgan_in(rgba, rgb, tmp_in, h)
    return h, ph, pw, keyed, rgba.shape[1], rgba.shape[0]


def finish(job):
    tmp_out, tmp_ref, out_dir, h, ph, pw, keyed, w, hh, scale = job
    up, al = esrgan_out(tmp_out, h, ph, pw, keyed, (w * scale, hh * scale))
    ref = Image.open(os.path.join(tmp_ref, h + ".png")).convert("RGB")
    rgba = np.dstack([keep_tone(up, ref, scale), al])
    # written whole or not at all: a picture cut off would count as done when the run is resumed
    path = os.path.join(out_dir, h + ".png")
    Image.fromarray(rgba, "RGBA").save(path + ".tmp", "PNG", compress_level=6)
    os.replace(path + ".tmp", path)


def main():
    ap = argparse.ArgumentParser(description="the exported Lib pictures upscaled")
    ap.add_argument("--src", default="world")
    ap.add_argument("--dst", default="world_out")
    ap.add_argument("--scale", type=int, default=SCALE)
    ap.add_argument("--skip", help="pictures that have a file of their own there are left out")
    ap.add_argument("--limit", type=int)
    ap.add_argument("libs", nargs="*", metavar="Lib")
    args = ap.parse_args()
    src, dst = os.path.join(WORK, args.src), os.path.join(WORK, args.dst)
    skip = set(n[:8].upper() for n in os.listdir(os.path.join(WORK, args.skip))) if args.skip else set()
    libs = args.libs or sorted(d for d in os.listdir(src) if os.path.isdir(os.path.join(src, d)))
    todo = []
    for lib in libs:
        out_dir = os.path.join(dst, lib)
        os.makedirs(out_dir, exist_ok=True)
        done = set(n[:8].upper() for n in os.listdir(out_dir) if n.lower().endswith(".png")) | skip
        for name in sorted(os.listdir(os.path.join(src, lib))):
            if name.lower().endswith(".png") and "_" in name and name[:8].upper() not in done:
                todo.append((lib, os.path.join(src, lib, name), name[:8].upper()))
                done.add(name[:8].upper())
    if args.limit:
        todo = todo[:args.limit]
    print(len(todo), "pictures to do", flush=True)
    t0 = time.time()
    with ProcessPoolExecutor(max_workers=max(2, os.cpu_count() - 4)) as pool:
        for b in range(0, len(todo), BATCH):
            batch = todo[b:b + BATCH]
            tmp = tempfile.mkdtemp(prefix="poqhd_w_")
            tin, tout, tref = os.path.join(tmp, "in"), os.path.join(tmp, "out"), os.path.join(tmp, "ref")
            os.makedirs(tin)
            os.makedirs(tout)
            os.makedirs(tref)
            prepared = list(pool.map(prepare, [(path, tin, tref, h) for _, path, h in batch], chunksize=16))
            esrgan(tin, tout, tile=0, jobs="2:4:4")
            jobs = [(tout, tref, os.path.join(dst, lib), h, ph, pw, keyed, w, hh, args.scale)
                    for (lib, _, _), (h, ph, pw, keyed, w, hh) in zip(batch, prepared)]
            list(pool.map(finish, jobs, chunksize=16))
            shutil.rmtree(tmp)
            n = b + len(batch)
            el = time.time() - t0
            print(f"{n}/{len(todo)} in {el:.0f} s, about {el / n * (len(todo) - n) / 60:.0f} min left", flush=True)
    print("done", flush=True)


if __name__ == "__main__":
    main()
