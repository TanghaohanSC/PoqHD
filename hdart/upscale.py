"""
PoqHD redrawn menu pictures, step 1: 4x upscale of the dumped originals.

  orig/<hash>_<w>x<h>.png  (dev build dump, alpha 0 = colour key)
  -> out/<hash>.png        (RGBA, 4x)

Transparent pixels get the colour of their nearest opaque neighbours first,
so the key colour (magenta) does not bleed into the edges; the colour is
upscaled with Real-ESRGAN (ncnn, GPU), the alpha with Lanczos.

usage: python upscale.py [model] [only-hash ...]
"""
import os, sys, subprocess, shutil, tempfile
import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
ORIG = os.path.join(HERE, "orig")
OUT = os.path.join(HERE, "out")
ESRGAN = os.path.join(HERE, "..", "tools", "realesrgan", "realesrgan-ncnn-vulkan.exe")


def esrgan_gpu():
    """the discrete GPU: Vulkan device 0 can be the integrated one (slow, and black results on some pictures)"""
    r = subprocess.run([ESRGAN, "-i", "none.png", "-o", "none.png", "-v"], capture_output=True, text=True)
    best = "0"
    for line in (r.stdout + r.stderr).splitlines():
        if line.startswith("[") and ("NVIDIA" in line or "Radeon RX" in line):
            best = line[1:].split()[0]
    return best


GPU = esrgan_gpu()
MIN = 64    # smallest side given to Real-ESRGAN


def fill_transparent(rgba):
    rgb = rgba[..., :3].astype(np.float32)
    known = rgba[..., 3] > 0
    if known.all() or not known.any():
        return rgba[..., :3]
    rgb[~known] = 0
    w = known.astype(np.float32)
    acc, wacc = rgb * w[..., None], w.copy()
    out = rgb.copy()
    filled = known.copy()
    for _ in range(64):
        if filled.all():
            break
        # 3x3 box sum of the known colours
        p = np.pad(acc, ((1, 1), (1, 1), (0, 0)))
        q = np.pad(wacc, ((1, 1), (1, 1)))
        s = sum(p[y:y + acc.shape[0], x:x + acc.shape[1]] for y in range(3) for x in range(3))
        n = sum(q[y:y + wacc.shape[0], x:x + wacc.shape[1]] for y in range(3) for x in range(3))
        new = (~filled) & (n > 0)
        out[new] = s[new] / n[new][:, None]
        filled |= new
        acc = out * filled[..., None]
        wacc = filled.astype(np.float32)
    out[~filled] = 0
    return np.clip(out + 0.5, 0, 255).astype(np.uint8)


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else "realesrgan-x4plus"
    only = set(a.upper() for a in sys.argv[2:])
    os.makedirs(OUT, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="poqhd_")
    src_dir, dst_dir = os.path.join(tmp, "in"), os.path.join(tmp, "out")
    os.makedirs(src_dir)
    os.makedirs(dst_dir)
    alphas, pads = {}, {}
    for name in sorted(os.listdir(ORIG)):
        if not name.lower().endswith(".png"):
            continue
        h = name.split("_")[0].upper()
        if only and h not in only:
            continue
        rgba = np.array(Image.open(os.path.join(ORIG, name)).convert("RGBA"))
        rgb = fill_transparent(rgba)
        # small pictures come out black: worked on with a mirrored border, cut off again after
        ph, pw = max(0, (MIN - rgb.shape[0] + 1) // 2), max(0, (MIN - rgb.shape[1] + 1) // 2)
        if ph or pw:
            rgb = np.pad(rgb, ((ph, ph), (pw, pw), (0, 0)), mode="symmetric")
        Image.fromarray(rgb).save(os.path.join(src_dir, h + ".png"))
        alphas[h] = rgba[..., 3]
        if (rgba[..., 3] < 255).any():
            # the outline too: upscaled like a picture, so it comes out as smooth curves instead of steps
            al = np.pad(rgba[..., 3], ((ph, ph), (pw, pw)), mode="symmetric") if ph or pw else rgba[..., 3]
            Image.fromarray(np.dstack([al] * 3)).save(os.path.join(src_dir, h + "_a.png"))
        pads[h] = (ph, pw)
    print(len(alphas), "pictures")
    subprocess.run([ESRGAN, "-i", src_dir, "-o", dst_dir, "-n", model, "-f", "png", "-t", "200", "-g", GPU], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for h, a in alphas.items():
        up = Image.open(os.path.join(dst_dir, h + ".png")).convert("RGB")
        ph, pw = pads[h]
        up = up.crop((pw * 4, ph * 4, up.width - pw * 4, up.height - ph * 4))
        ap = os.path.join(dst_dir, h + "_a.png")
        if os.path.exists(ap):
            al = Image.open(ap).convert("L")
            al = np.array(al.crop((pw * 4, ph * 4, al.width - pw * 4, al.height - ph * 4))).astype(np.float32) / 255
            # a firm edge about 2 pixels wide, as the original's hard outline at 4x
            al = np.clip((al - 0.5) * 2.5 + 0.5, 0, 1)
            al = (al * al * (3 - 2 * al) * 255 + 0.5).astype(np.uint8)
        else:
            al = np.full((up.height, up.width), 255, np.uint8)
        rgba = np.dstack([np.array(up), al])
        Image.fromarray(rgba, "RGBA").save(os.path.join(OUT, h + ".png"), optimize=False, compress_level=6)
    shutil.rmtree(tmp)
    print("done")


if __name__ == "__main__":
    main()
