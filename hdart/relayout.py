"""
PoqHD redrawn menu pages laid out for 16:9.

  out/<hash>.png (the 800x600 page, 4x) + its layout in poqhd_menus.c
  -> out/<hash>_page.png   (the 1280x720 page, 3x: 3840x2160)

The page's layout (BLOCK tables in src/poqhd_menus.c, read from there) cuts
the 800x600 picture into blocks around its controls and moves each to its
place on the 1280x720 page; bands are repeated across the page. The blocks
are kept exactly as they are (the controls drawn over them carry what was
painted under them), the space between them is painted by FLUX.1 Fill [dev]
at about the page's size, upscaled 4x with Real-ESRGAN and blended in at the
blocks' edges.

usage: python relayout.py <hash> [seed,seed,...] [scale]   (a page with nothing to paint: no seeds needed)
  e.g. relayout.py 723954C2 1,2,3 (seed 0: only the blocks, no painting)
  results in relayout_work/<hash>_s<seed>_page.png (and a preview); copy the chosen one to out/<hash>_page.png
"""
import os, re, sys, subprocess
import numpy as np
from PIL import Image, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "out")
WORK = os.path.join(HERE, "relayout_work")
SRC = os.path.join(HERE, "..", "poqhd-ddraw", "src", "poqhd_menus.c")
ESRGAN = os.path.join(HERE, "..", "tools", "realesrgan", "realesrgan-ncnn-vulkan.exe")
os.environ.setdefault("HF_HOME", os.path.join(HERE, "..", "tools", "flux", "hf"))

PAGE_W, PAGE_H = 1280, 720
S = 3                               # the page picture's scale
FW, FH = 1536, 864                  # FLUX working size (16:9, multiples of 16), set by the scale argument

# the page pictures: their layout, what the painted space is to look like, what FLUX is not shown
STONE = ("Ancient Chinese Qin dynasty game screen background: a wide panel of dark green patinated stone with subtle "
         "mottled texture, carved frame with key pattern at its edges, same lighting and colours, highly detailed, "
         "plain empty stone in the middle, no text")
PAGES = {
    "2E43D9EE": ("g_logo_blocks", None, []),        # title page: the logo on black (the space black, nothing painted)
    "B5593A4C": ("g_scene_blocks", None, []),       # credits: a palace room fading to black at its sides, on black
    "3BC55AFA": ("g_frame_blocks", STONE, []),      # two dragons
    "C694CA72": ("g_frame_blocks", STONE, []),      # two phoenixes
    "723954C2": ("g_main_blocks",
        "Ancient Chinese Qin dynasty game main menu background: one large dark bronze relief plate, bold engraved gold "
        "inlaid scroll lines, large clear cloud spirals, big running tigers, deer, horses and birds in Warring States style, green "
        "patina, worn dark stone patches, the same engraving continued seamlessly, same lighting and colours, highly "
        "detailed, no text",
        # what FLUX is not shown (it would repeat them): the holes and gems, (x, y, radius) in the 800x600 page
        [(126, 106, 46), (406, 106, 46), (682, 106, 46), (126, 296, 46), (406, 296, 46), (682, 296, 46),
         (126, 486, 46), (406, 486, 46), (682, 486, 46), (268, 190, 30), (546, 190, 30), (268, 405, 30), (546, 405, 30)]),
}


def blocks(table):
    src = open(SRC, encoding="utf-8").read()
    m = re.search(r"static const BLOCK " + table + r"\[\] =\s*\{(.*?)\};", src, re.S)
    kinds = {k: int(v) for k, v in re.findall(r"#define (BLOCK_\w+)\s+(\d+)", src)}
    rows = re.findall(r"\{\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(-?\d+),\s*(BLOCK_\w+)\s*\}", m.group(1))
    return [tuple(int(v) for v in r[:6]) + (kinds[r[6]],) for r in rows]


def esrgan_gpu():
    r = subprocess.run([ESRGAN, "-i", "none.png", "-o", "none.png", "-v"], capture_output=True, text=True)
    best = "0"
    for line in (r.stdout + r.stderr).splitlines():
        if line.startswith("[") and ("NVIDIA" in line or "Radeon RX" in line):
            best = line[1:].split()[0]
    return best


def esrgan(src, dst):
    subprocess.run([ESRGAN, "-i", src, "-o", dst, "-n", "realesrgan-x4plus", "-f", "png", "-t", "200", "-g", esrgan_gpu()],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def seam(strip, extra):
    """a band made longer by extra: where a copy of its own part from extra further left continues it best"""
    g = strip.astype(np.float32)
    n = g.shape[1]
    best, best_a = 1e30, n - 8
    for a in range(extra + 8, n - 8):
        d = ((g[:, a - 3:a + 4] - g[:, a - extra - 3:a - extra + 4]) ** 2).sum()
        if d < best:
            best, best_a = d, a
    return best_a

def compose(h):
    """the page at 3x from the blocks: RGBA, and where it is known"""
    table = PAGES[h][0]
    hd = Image.open(os.path.join(OUT, h + ".png")).convert("RGBA")
    k = hd.width // 800
    src = np.array(hd.resize((800 * S, 600 * S), Image.LANCZOS)).astype(np.float32)
    page = np.zeros((PAGE_H * S, PAGE_W * S, 4), np.float32)
    known = np.zeros((PAGE_H * S, PAGE_W * S), bool)
    bands = {}
    for x0, y0, x1, y1, dx, dy, kind in blocks(table):
        if kind == 2:
            continue
        if kind == 1:
            bands[(y0, y1, dy)] = True
            continue
        page[(y0 + dy) * S:(y1 + dy) * S, (x0 + dx) * S:(x1 + dx) * S] = src[y0 * S:y1 * S, x0 * S:x1 * S]
        known[(y0 + dy) * S:(y1 + dy) * S, (x0 + dx) * S:(x1 + dx) * S] = True
    orig = np.array(Image.open(os.path.join(HERE, "orig", h + "_800x600.png")).convert("RGB"))
    extra = PAGE_W - 800
    for (y0, y1, dy) in bands:
        # the band up to the seam, then again from extra further left: as long as the page, both ends as they were
        a = seam(orig[y0:y1], extra)
        strip = src[y0 * S:y1 * S]
        row = np.concatenate([strip[:, :a * S], strip[:, (a - extra) * S:]], axis=1)
        b = 2 * S
        w = np.linspace(0, 1, 2 * b)[None, :, None]
        row[:, a * S - b:a * S + b] = strip[:, a * S - b:a * S + b] * (1 - w) + strip[:, (a - extra) * S - b:(a - extra) * S + b] * w
        page[(y0 + dy) * S:(y1 + dy) * S] = row
        known[(y0 + dy) * S:(y1 + dy) * S] = True
        print("band", y0, y1, "seam at", a)
    return page, known


def load_pipe():
    import torch
    from diffusers import FluxFillPipeline, FluxTransformer2DModel, BitsAndBytesConfig
    from transformers import T5EncoderModel, BitsAndBytesConfig as TBnb
    # the cached model, read from where it is (no hub lookups)
    snaps = os.path.join(os.environ["HF_HOME"], "hub", "models--black-forest-labs--FLUX.1-Fill-dev", "snapshots")
    repo = os.path.join(snaps, os.listdir(snaps)[0])
    q = BitsAndBytesConfig(load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_compute_dtype=torch.bfloat16)
    tq = TBnb(load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_compute_dtype=torch.bfloat16)
    tr = FluxTransformer2DModel.from_pretrained(repo, subfolder="transformer", quantization_config=q, torch_dtype=torch.bfloat16)
    te = T5EncoderModel.from_pretrained(repo, subfolder="text_encoder_2", quantization_config=tq, torch_dtype=torch.bfloat16)
    pipe = FluxFillPipeline.from_pretrained(repo, transformer=tr, text_encoder_2=te, torch_dtype=torch.bfloat16)
    pipe.enable_model_cpu_offload()
    return pipe


def run(pipe, h, seed, page, known):
    import torch
    table, prompt, hide = PAGES[h]

    # the working canvas: the blocks, the space between them a flat average to start from; FLUX paints the
    # space and the parts it is not to see (it would repeat them), only the space is taken from it
    rgb = page[..., :3].copy()
    rgb[~known] = rgb[known].mean(axis=0)
    painted = ~known
    yy, xx = np.mgrid[0:PAGE_H * S, 0:PAGE_W * S]
    for x0, y0, x1, y1, dx, dy, kind in blocks(table):
        for cx, cy, r in hide:
            if kind == 0 and x0 <= cx < x1 and y0 <= cy < y1:
                painted = painted | ((xx - (cx + dx) * S) ** 2 + (yy - (cy + dy) * S) ** 2 < (r * S) ** 2)
    canvas = Image.fromarray(np.clip(rgb, 0, 255).astype(np.uint8)).resize((FW, FH), Image.LANCZOS)
    mask = Image.fromarray(np.where(painted, 255, 0).astype(np.uint8)).resize((FW, FH), Image.NEAREST)
    mask = mask.filter(ImageFilter.MaxFilter(9))     # a few pixels into the blocks: painted across their edges

    out = pipe(prompt=prompt, image=canvas, mask_image=mask, height=FH, width=FW, guidance_scale=30.0,
               num_inference_steps=40, max_sequence_length=512,
               generator=torch.Generator("cpu").manual_seed(seed)).images[0]
    small = os.path.join(WORK, f"{h}_s{seed}.png")
    out.save(small)

    big = os.path.join(WORK, f"{h}_s{seed}_x4.png")
    esrgan(small, big)
    up = np.array(Image.open(big).convert("RGB").resize((PAGE_W * S, PAGE_H * S), Image.LANCZOS)).astype(np.float32)

    # the blocks as they are, the painted space around them, blended over 4 page pixels inside the blocks' edges
    soft = Image.fromarray(np.where(known, 255, 0).astype(np.uint8)).filter(ImageFilter.MinFilter(4 * S + 1))
    soft = np.array(soft.filter(ImageFilter.GaussianBlur(2 * S))).astype(np.float32) / 255.0
    a = np.where(known, soft, 0.0)[..., None]
    res = rgb * a + up * (1 - a)
    alpha = np.where(known, page[..., 3], 255)
    img = Image.fromarray(np.dstack([np.clip(res + 0.5, 0, 255).astype(np.uint8), np.clip(alpha, 0, 255).astype(np.uint8)]), "RGBA")
    path = os.path.join(WORK, f"{h}_s{seed}_page.png")
    img.save(path)
    img.convert("RGB").resize((PAGE_W, PAGE_H), Image.LANCZOS).save(os.path.join(WORK, f"{h}_s{seed}_preview.png"))
    print("saved", path)


def main():
    global FW, FH
    h = sys.argv[1].upper()
    seeds = [int(s) for s in sys.argv[2].split(",")] if len(sys.argv) > 2 else [1]
    if len(sys.argv) > 3:
        k = float(sys.argv[3])     # FLUX works at the page's size times k (2: lines as wide as at 1080p)
        FW, FH = int(PAGE_W * k) // 16 * 16, int(PAGE_H * k) // 16 * 16
    os.makedirs(WORK, exist_ok=True)
    page, known = compose(h)
    Image.fromarray(np.clip(page[..., :3], 0, 255).astype(np.uint8)).resize((PAGE_W, PAGE_H)).save(os.path.join(WORK, f"{h}_blocks.png"))
    if PAGES[h][1] is None:
        # nothing to paint: the space black; a picture's side that was the screen's edge fades into it
        fade = 24 * S
        for x0, y0, x1, y1, dx, dy, kind in blocks(PAGES[h][0]):
            if kind != 0:
                continue
            ys = slice((y0 + dy) * S, (y1 + dy) * S)
            ramp = np.linspace(0, 1, fade)[None, :, None]
            if x0 == 0:
                l = (x0 + dx) * S
                page[ys, l:l + fade, :3] *= ramp
            if x1 == 800:
                r = (x1 + dx) * S
                page[ys, r - fade:r, :3] *= ramp[:, ::-1]
        page[~known] = (0, 0, 0, 255)
        img = Image.fromarray(np.clip(page + 0.5, 0, 255).astype(np.uint8), "RGBA")
        img.save(os.path.join(WORK, f"{h}_s0_page.png"))
        img.convert("RGB").resize((PAGE_W, PAGE_H), Image.LANCZOS).save(os.path.join(WORK, f"{h}_s0_preview.png"))
        print("saved", h, "black")
        return
    if seeds == [0]:
        return
    pipe = load_pipe()
    for seed in seeds:
        run(pipe, h, seed, page, known)


if __name__ == "__main__":
    main()
