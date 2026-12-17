"""
PoqHD: the game's settings panel (JM31, picture DBF1DEC0, 568x373) made taller
by a section for PoqHD's own settings ("画面与增强").

  out/DBF1DEC0.png (the 4x redrawn panel) -> out/DBF1DEC0_page.png (3x the new size)

Everything is made from the panel's own parts: the part above row Y0 as it
is, then the new section (side borders and frame continued, a title strip
from the clean part of a title strip, a stone interior with the panel's
colour and grain, value boxes copied from the 光影效果 box, check emblems
copied from the 血腥开关 one, the box's bottom edge), then the panel's bottom
band with the buttons. The labels and values are the game's text controls,
not part of the picture.

The geometry is read from src/poqhd_settings.c and inc/poqhd.h (SETTINGS_* defines); the
places of the boxes and emblems follow the same rules as the controls there.

usage: python settings_panel.py   (out/ and relayout_work/ in the working folder, see common.py)
"""
import os, re, sys
import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import WORK, REPO, SRC

OUT = os.path.join(WORK, "out")
PREVIEW = os.path.join(WORK, "relayout_work")
SRCS = [os.path.join(SRC, "poqhd_settings.c"), os.path.join(REPO, "inc", "poqhd.h")]
HASH = "DBF1DEC0"
K = 4           # the redrawn panel's scale
S = 3           # the page file's scale


def defines():
    d = {}
    for path in SRCS:
        src = open(path, encoding="utf-8").read()
        d.update({k: int(v) for k, v in re.findall(r"#define (?:POQHD_)?(SETTINGS_\w+)\s+(-?\d+)", src)})
    return d


def tile_rows(img, y0, y1, n):
    """n rows made of rows y0..y1 repeated, mirrored at each repeat so they join"""
    part = img[y0 * K:y1 * K]
    out = []
    flip = False
    while sum(p.shape[0] for p in out) < n:
        out.append(part[::-1] if flip else part)
        flip = not flip
    return np.concatenate(out, axis=0)[:n]


def tile_cols(img, x0, x1, n, rows):
    part = img[rows, x0 * K:x1 * K]
    out = []
    flip = False
    while sum(p.shape[1] for p in out) < n:
        out.append(part[:, ::-1] if flip else part)
        flip = not flip
    return np.concatenate(out, axis=1)[:, :n]


def blur(a, sigma):
    """Gaussian blur of a 2D array (wrapping), by FFT"""
    fy = np.fft.fftfreq(a.shape[0])[:, None]
    fx = np.fft.fftfreq(a.shape[1])[None, :]
    g = np.exp(-2 * (np.pi * sigma) ** 2 * (fx ** 2 + fy ** 2))
    return np.real(np.fft.ifft2(np.fft.fft2(a) * g))


def stone(h, w, ref, seed=1):
    """a stone surface with ref's colour and grain: noise at two scales, matched per channel"""
    # one brightness field for all channels (the stone's grain is not coloured)
    rng = np.random.default_rng(seed)
    fine = blur(rng.normal(0, 1, (h, w)), K * 0.6)
    coarse = blur(rng.normal(0, 1, (h, w)), K * 8)
    n = fine / (fine.std() + 1e-6) + 0.5 * coarse / (coarse.std() + 1e-6)
    n = n / (n.std() + 1e-6)
    out = np.zeros((h, w, 3), np.float32)
    for c in range(3):
        out[..., c] = ref[..., c].mean() + n * ref[..., c].std()
    return out


def main():
    d = defines()
    Y0, ADD = d["SETTINGS_Y0"], d["SETTINGS_ADD"]
    hd = np.array(Image.open(os.path.join(OUT, HASH + ".png")).convert("RGBA")).astype(np.float32)
    W, H = hd.shape[1] // K, hd.shape[0] // K
    assert (W, H) == (568, 373), (W, H)

    page = np.zeros(((H + ADD) * K, W * K, 4), np.float32)
    page[:Y0 * K] = hd[:Y0 * K]                         # the panel above the new section
    page[(Y0 + ADD) * K:] = hd[Y0 * K:]                 # the bottom band with the buttons, moved down

    sec = np.zeros((ADD * K, W * K, 4), np.float32)
    sec[..., 3] = 255

    # the interior: the stone of the lower boxes
    ref = hd[300 * K:322 * K, 230 * K:300 * K, :3]
    sec[..., :3] = stone(ADD * K, W * K, ref)

    # the side borders and the box's side frames: the columns of rows 240..322 continued downwards
    for x0, x1 in [(0, 34), (W - 34, W)]:
        sec[:, x0 * K:x1 * K] = tile_rows(hd[:, x0 * K:x1 * K], 240, 322, ADD * K)

    # the title strip: the clean right part of the 自动暂停设置 strip, along the box
    t0, t1 = d["SETTINGS_TITLE_Y"], d["SETTINGS_TITLE_Y"] + 14
    strip = tile_cols(hd, 452, 530, (W - 2 * 34) * K, slice(219 * K, 233 * K))
    sec[(t0 - Y0) * K:(t1 - Y0) * K, 34 * K:(W - 34) * K] = strip

    # the bottom edge of the box (rows 322..338 of the panel), its divider between the two lower boxes covered
    edge = hd[322 * K:Y0 * K].copy()
    edge[:, 200 * K:232 * K] = edge[:, 160 * K:192 * K]
    sec[(ADD - (Y0 - 322)) * K:] = edge

    # value boxes (the 光影效果 box) and check emblems (the 血腥开关 one)
    box = hd[82 * K:118 * K, 115 * K:279 * K]
    emblem = hd[258 * K:280 * K, 57 * K:79 * K]
    cols, count = d["SETTINGS_CHOICE_COLS"], d["SETTINGS_CHOICE_COUNT"]
    for i in range(count):
        # as poqhd_settings.c: a last row not full is centred
        r, first = i // cols, i // cols * cols
        in_row = min(cols, count - first)
        x = d["SETTINGS_CHOICE_X"] + (i - first) * d["SETTINGS_CHOICE_DX"] + (cols - in_row) * d["SETTINGS_CHOICE_DX"] // 2
        bx = x + d["SETTINGS_BOX_DX"]
        by = d["SETTINGS_CHOICE_Y"] + r * d["SETTINGS_CHOICE_DY"] + d["SETTINGS_BOX_DY"] - Y0
        sec[by * K:by * K + box.shape[0], bx * K:bx * K + box.shape[1]] = box
    for r in range(d["SETTINGS_TOGGLE_ROWS"]):
        for c in range(d["SETTINGS_TOGGLE_COLS"]):
            ex = d["SETTINGS_TOGGLE_X"] + c * d["SETTINGS_TOGGLE_DX"]
            ey = d["SETTINGS_TOGGLE_Y"] + r * d["SETTINGS_TOGGLE_DY"] - Y0
            sec[ey * K:ey * K + emblem.shape[0], ex * K:ex * K + emblem.shape[1]] = emblem

    page[Y0 * K:(Y0 + ADD) * K] = sec

    img = Image.fromarray(np.clip(page + 0.5, 0, 255).astype(np.uint8), "RGBA")
    img = img.resize((W * S, (H + ADD) * S), Image.LANCZOS)
    path = os.path.join(OUT, HASH + "_page.png")
    img.save(path)
    os.makedirs(PREVIEW, exist_ok=True)
    img.convert("RGB").save(os.path.join(PREVIEW, HASH + "_page_preview.png"))
    print("saved", path, img.size)


if __name__ == "__main__":
    main()
