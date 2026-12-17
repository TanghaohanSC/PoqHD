"""
PoqHD art scripts: where things are, and what the scripts share. Importing it starts nothing.

  REPO, SRC  the repository (the folder above this one) and its C++ sources
  WORK       the working folder: every picture read and written, the scripts' paths are relative
             to it (env POQHD_WORK, default the hdart folder beside the repository)
  TOOLS      Real-ESRGAN and FLUX (env POQHD_TOOLS, default the tools folder beside the repository)
"""
import os, subprocess, tempfile
from functools import cache
from pathlib import Path
import numpy as np
from PIL import Image, ImageFilter

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
SRC = REPO / "src"
WORK = Path(os.environ.get("POQHD_WORK", REPO.parent / "hdart"))
TOOLS = Path(os.environ.get("POQHD_TOOLS", REPO.parent / "tools"))
ESRGAN = str(TOOLS / "realesrgan" / "realesrgan-ncnn-vulkan.exe")
MODEL = "realesrgan-x4plus"
MIN = 64    # smallest side given to Real-ESRGAN


@cache
def esrgan_gpu():
    """the discrete GPU: Vulkan device 0 can be the integrated one (slow, and black results on some pictures)"""
    with tempfile.TemporaryDirectory(prefix="poqhd_") as tmp:
        # a picture that is not there: Real-ESRGAN lists the devices, then stops
        none = os.path.join(tmp, "none.png")
        r = subprocess.run([ESRGAN, "-i", none, "-o", none, "-v"], capture_output=True, text=True)
    best = "0"
    for line in (r.stdout + r.stderr).splitlines():
        if line.startswith("[") and ("NVIDIA" in line or "Radeon RX" in line):
            best = line[1:].split()[0]
    return best


def esrgan(src, dst, model=MODEL, tile=200, jobs=None):
    """Real-ESRGAN 4x on the discrete GPU, of a picture or a folder of them"""
    cmd = [ESRGAN, "-i", src, "-o", dst, "-n", model, "-f", "png", "-t", str(tile), "-g", esrgan_gpu()]
    if jobs:
        cmd += ["-j", jobs]
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def fill_transparent(rgba):
    """the colour, its transparent pixels given the colour of their nearest opaque neighbours,
    so the key colour (magenta) does not bleed into the edges"""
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


def esrgan_in(rgba, rgb, folder, h):
    """the picture's colour (rgb, from fill_transparent) written to folder as <h>.png for Real-ESRGAN, and its
    outline as <h>_a.png if it has one; returns what esrgan_out needs: the border added, and whether there is an outline"""
    # small pictures come out black: worked on with a mirrored border, cut off again after
    ph, pw = max(0, (MIN - rgb.shape[0] + 1) // 2), max(0, (MIN - rgb.shape[1] + 1) // 2)
    if ph or pw:
        rgb = np.pad(rgb, ((ph, ph), (pw, pw), (0, 0)), mode="symmetric")
    Image.fromarray(rgb).save(os.path.join(folder, h + ".png"), compress_level=1)
    keyed = bool((rgba[..., 3] < 255).any())
    if keyed:
        # the outline too: upscaled like a picture, so it comes out as smooth curves instead of steps
        al = np.pad(rgba[..., 3], ((ph, ph), (pw, pw)), mode="symmetric") if ph or pw else rgba[..., 3]
        Image.fromarray(np.dstack([al] * 3)).save(os.path.join(folder, h + "_a.png"), compress_level=1)
    return ph, pw, keyed


def esrgan_out(folder, h, ph, pw, keyed, size=None):
    """the upscale of what esrgan_in wrote, from folder: the colour (RGB image) and the alpha (uint8 array),
    the border cut off, made size (w, h) if given"""
    def load(name, mode):
        img = Image.open(os.path.join(folder, name)).convert(mode)
        img = img.crop((pw * 4, ph * 4, img.width - pw * 4, img.height - ph * 4))
        return img.resize(size, Image.LANCZOS) if size and img.size != size else img
    up = load(h + ".png", "RGB")
    if not keyed:
        return up, np.full((up.height, up.width), 255, np.uint8)
    al = np.array(load(h + "_a.png", "L")).astype(np.float32) / 255
    # a firm edge as the original's hard outline: about 2 pixels wide at 4x, 1 at 2x
    al = np.clip((al - 0.5) * 2.5 + 0.5, 0, 1)
    return up, (al * al * (3 - 2 * al) * 255 + 0.5).astype(np.uint8)


def keep_tone(up, orig, scale):
    """the original's tone: the upscale's coarse colour replaced by the original's, its detail kept
    (up: the upscale at its final size, scale times orig, both RGB images); a uint8 array"""
    ref = orig.resize(up.size, Image.BICUBIC)
    blur = ImageFilter.GaussianBlur(scale * 1.5)
    u = np.array(up, np.float32)
    u += np.array(ref.filter(blur), np.float32) - np.array(up.filter(blur), np.float32)
    return np.clip(u + 0.5, 0, 255).astype(np.uint8)
