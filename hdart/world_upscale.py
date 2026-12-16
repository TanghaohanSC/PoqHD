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
  --skip DIR: pictures that have a file of their own there (the menus') are left out
"""
import os, sys, subprocess, shutil, tempfile, time
from concurrent.futures import ProcessPoolExecutor
import numpy as np
from PIL import Image, ImageFilter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from upscale import fill_transparent, esrgan_gpu, ESRGAN, MIN

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "world")
DST = os.path.join(HERE, "world_out")
SCALE = 2
BATCH = 1500
MODEL = "realesrgan-x4plus"


def prepare(job):
    """the picture's colour (and outline) for Real-ESRGAN; returns what finish needs"""
    src, tmp_in, tmp_ref, h = job
    rgba = np.array(Image.open(src).convert("RGBA"))
    rgb = fill_transparent(rgba)
    Image.fromarray(rgb).save(os.path.join(tmp_ref, h + ".png"), compress_level=1)
    ph, pw = max(0, (MIN - rgb.shape[0] + 1) // 2), max(0, (MIN - rgb.shape[1] + 1) // 2)
    if ph or pw:
        rgb = np.pad(rgb, ((ph, ph), (pw, pw), (0, 0)), mode="symmetric")
    Image.fromarray(rgb).save(os.path.join(tmp_in, h + ".png"), compress_level=1)
    keyed = bool((rgba[..., 3] < 255).any())
    if keyed:
        al = np.pad(rgba[..., 3], ((ph, ph), (pw, pw)), mode="symmetric") if ph or pw else rgba[..., 3]
        Image.fromarray(np.dstack([al] * 3)).save(os.path.join(tmp_in, h + "_a.png"), compress_level=1)
    return h, ph, pw, keyed, rgba.shape[1], rgba.shape[0]


def finish(job):
    tmp_out, tmp_ref, out_dir, h, ph, pw, keyed, w, hh, SCALE = job
    up = Image.open(os.path.join(tmp_out, h + ".png")).convert("RGB")
    up = up.crop((pw * 4, ph * 4, up.width - pw * 4, up.height - ph * 4))
    size = (w * SCALE, hh * SCALE)
    if up.size != size:
        up = up.resize(size, Image.LANCZOS)
    # the original's tone: the upscale's coarse colour replaced by the original's, its detail kept
    ref = Image.open(os.path.join(tmp_ref, h + ".png")).convert("RGB").resize(size, Image.BICUBIC)
    blur = ImageFilter.GaussianBlur(SCALE * 1.5)
    u = np.array(up).astype(np.float32)
    u += np.array(ref.filter(blur)).astype(np.float32) - np.array(up.filter(blur)).astype(np.float32)
    up = Image.fromarray(np.clip(u + 0.5, 0, 255).astype(np.uint8))
    if keyed:
        al = Image.open(os.path.join(tmp_out, h + "_a.png")).convert("L")
        al = al.crop((pw * 4, ph * 4, al.width - pw * 4, al.height - ph * 4))
        if al.size != size:
            al = al.resize(size, Image.LANCZOS)
        al = np.array(al).astype(np.float32) / 255
        # a firm edge about a pixel wide, as the original's hard outline
        al = np.clip((al - 0.5) * 2.5 + 0.5, 0, 1)
        al = (al * al * (3 - 2 * al) * 255 + 0.5).astype(np.uint8)
    else:
        al = np.full((size[1], size[0]), 255, np.uint8)
    rgba = np.dstack([np.array(up), al])
    Image.fromarray(rgba, "RGBA").save(os.path.join(out_dir, h + ".png"), compress_level=6)


def main():
    args = sys.argv[1:]
    limit, src, dst, scale, skip = None, SRC, DST, SCALE, set()
    while args[:1] and args[0].startswith("--"):
        opt, val, args = args[0], args[1], args[2:]
        if opt == "--limit":
            limit = int(val)
        elif opt == "--src":
            src = os.path.join(HERE, val)
        elif opt == "--dst":
            dst = os.path.join(HERE, val)
        elif opt == "--scale":
            scale = int(val)
        elif opt == "--skip":
            skip = set(n[:8].upper() for n in os.listdir(os.path.join(HERE, val)))
    libs = args or sorted(d for d in os.listdir(src) if os.path.isdir(os.path.join(src, d)))
    gpu = esrgan_gpu()
    todo = []
    for lib in libs:
        out_dir = os.path.join(dst, lib)
        os.makedirs(out_dir, exist_ok=True)
        done = set(n[:8].upper() for n in os.listdir(out_dir)) | skip
        for name in sorted(os.listdir(os.path.join(src, lib))):
            if name.lower().endswith(".png") and "_" in name and name[:8].upper() not in done:
                todo.append((lib, os.path.join(src, lib, name), name[:8].upper()))
                done.add(name[:8].upper())
    if limit:
        todo = todo[:limit]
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
            prepared = list(pool.map(prepare, [(src, tin, tref, h) for _, src, h in batch], chunksize=16))
            subprocess.run([ESRGAN, "-i", tin, "-o", tout, "-n", MODEL, "-f", "png", "-t", "0", "-g", gpu, "-j", "2:4:4"],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            jobs = [(tout, tref, os.path.join(dst, lib), h, ph, pw, keyed, w, hh, scale)
                    for (lib, _, _), (h, ph, pw, keyed, w, hh) in zip(batch, prepared)]
            list(pool.map(finish, jobs, chunksize=16))
            shutil.rmtree(tmp)
            n = b + len(batch)
            el = time.time() - t0
            print(f"{n}/{len(todo)} in {el:.0f} s, about {el / n * (len(todo) - n) / 60:.0f} min left", flush=True)
    print("done", flush=True)


if __name__ == "__main__":
    main()
