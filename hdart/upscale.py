"""
PoqHD redrawn menu pictures, step 1: 4x upscale of the dumped originals.

  orig/<hash>_<w>x<h>.png  (dev build dump, alpha 0 = colour key)
  -> out/<hash>.png        (RGBA, 4x)

Transparent pixels get the colour of their nearest opaque neighbours first,
so the key colour (magenta) does not bleed into the edges; the colour is
upscaled with Real-ESRGAN (ncnn, GPU), the outline as a picture of its own.

usage: python upscale.py [model] [only-hash ...]   (folders in the working folder, see common.py)
"""
import os, sys, shutil, tempfile
import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import WORK, MODEL, esrgan, fill_transparent, esrgan_in, esrgan_out

ORIG = os.path.join(WORK, "orig")
OUT = os.path.join(WORK, "out")


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else MODEL
    only = set(a.upper() for a in sys.argv[2:])
    os.makedirs(OUT, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="poqhd_")
    src_dir, dst_dir = os.path.join(tmp, "in"), os.path.join(tmp, "out")
    os.makedirs(src_dir)
    os.makedirs(dst_dir)
    pics = {}
    for name in sorted(os.listdir(ORIG)):
        if not name.lower().endswith(".png"):
            continue
        h = name.split("_")[0].upper()
        if only and h not in only:
            continue
        rgba = np.array(Image.open(os.path.join(ORIG, name)).convert("RGBA"))
        pics[h] = esrgan_in(rgba, fill_transparent(rgba), src_dir, h)
    print(len(pics), "pictures")
    esrgan(src_dir, dst_dir, model)
    for h, (ph, pw, keyed) in pics.items():
        up, al = esrgan_out(dst_dir, h, ph, pw, keyed)
        rgba = np.dstack([np.array(up), al])
        Image.fromarray(rgba, "RGBA").save(os.path.join(OUT, h + ".png"), optimize=False, compress_level=6)
    shutil.rmtree(tmp)
    print("done")


if __name__ == "__main__":
    main()
