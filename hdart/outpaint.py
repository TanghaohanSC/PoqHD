"""
PoqHD redrawn menu pictures, step 2: full screen backgrounds extended to 16:9.

  orig/<hash>_800x600.png + out/<hash>.png (4x, step 1)
  -> out/<hash>_wide.png   (16:9, the 4x picture in the middle, untouched)

The sides are painted by FLUX.1 Fill [dev] (outpainting: only the masked
sides are generated, the picture itself is kept), at about 1456x816, then
upscaled 4x with Real-ESRGAN and fitted to the 4x picture's height.

usage: python outpaint.py <hash> [seed,seed,...] [prompt]
  results in wide_work\<hash>_s<seed>_wide.png; the chosen one is copied to out\<hash>_wide.png
"""
import os, sys, subprocess, tempfile
import numpy as np
import torch
from PIL import Image, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
ORIG = os.path.join(HERE, "orig")
OUT = os.path.join(HERE, "out")
WORK = os.path.join(HERE, "wide_work")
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
os.environ.setdefault("HF_HOME", os.path.join(HERE, "..", "tools", "flux", "hf"))

PROMPT = ("Ancient Chinese Qin dynasty game menu background, the same artwork continued seamlessly to the left "
          "and right: engraved dark bronze relief with gold inlaid scroll lines, green patina, worn stone texture, "
          "the same decorative border bands continue horizontally, same lighting and colours, highly detailed, "
          "no text, no new objects")

# per picture: its own description, and how much of its left and right edge (in 800 x 600 pixels) is a frame
# that belongs at the screen's edges, painted again with the sides
PICTURES = {
    "723954C2": ("Ancient Chinese Qin dynasty game main menu background, one single large dark bronze relief plate "
                 "filling the whole width edge to edge: engraved gold inlaid scroll lines, cloud spirals, tigers, deer and birds "
                 "in Warring States style, green patina, worn stone patches, the same plate continues seamlessly to the left "
                 "and right, no frame, no border, no vertical lines, no pillars, same lighting and colours, highly detailed, no text", 6),
    "3BC55AFA": ("Ancient Chinese Qin dynasty game screen background, a wide dark green patinated stone slab with subtle "
                 "mottled texture filling the whole width, a thin carved border only at the far left and far right edges "
                 "of the image, the horizontal key pattern bands at top and bottom continue straight across, "
                 "same lighting and colours, highly detailed, no text, no new objects", 22),
    "C694CA72": ("Ancient Chinese Qin dynasty game screen background, a wide dark green patinated stone slab with subtle "
                 "mottled texture filling the whole width, a thin carved border only at the far left and far right edges "
                 "of the image, the horizontal key pattern bands at top and bottom continue straight across, "
                 "same lighting and colours, highly detailed, no text, no new objects", 22),
}

H = 816                 # working height (multiple of 16)
CW = H * 4 // 3         # the picture: 1088
W = 1456                # 16:9, multiple of 16
SIDE = (W - CW) // 2    # 184


def load_pipe():
    from diffusers import FluxFillPipeline, FluxTransformer2DModel, BitsAndBytesConfig
    from transformers import T5EncoderModel, BitsAndBytesConfig as TBnb
    repo = "black-forest-labs/FLUX.1-Fill-dev"
    q = BitsAndBytesConfig(load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_compute_dtype=torch.bfloat16)
    tq = TBnb(load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_compute_dtype=torch.bfloat16)
    tr = FluxTransformer2DModel.from_pretrained(repo, subfolder="transformer", quantization_config=q, torch_dtype=torch.bfloat16)
    te = T5EncoderModel.from_pretrained(repo, subfolder="text_encoder_2", quantization_config=tq, torch_dtype=torch.bfloat16)
    pipe = FluxFillPipeline.from_pretrained(repo, transformer=tr, text_encoder_2=te, torch_dtype=torch.bfloat16)
    pipe.enable_model_cpu_offload()
    return pipe


def esrgan(src, dst):
    subprocess.run([ESRGAN, "-i", src, "-o", dst, "-n", "realesrgan-x4plus", "-f", "png", "-t", "200", "-g", GPU], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    h = sys.argv[1].upper()
    seeds = [int(s) for s in sys.argv[2].split(",")] if len(sys.argv) > 2 else [1]
    prompt, edge = PICTURES.get(h, (PROMPT, 0))
    prompt = sys.argv[3] if len(sys.argv) > 3 else prompt
    os.makedirs(WORK, exist_ok=True)
    pipe = load_pipe()
    for seed in seeds:
        run(pipe, h, seed, prompt, edge)


def run(pipe, h, seed, prompt, edge=0):

    orig = Image.open(os.path.join(ORIG, h + "_800x600.png")).convert("RGB")
    hd = Image.open(os.path.join(OUT, h + ".png")).convert("RGBA")

    # working canvas: the picture in the middle, its edge columns stretched out as a start
    mid = orig.resize((CW, H), Image.LANCZOS)
    canvas = Image.new("RGB", (W, H))
    canvas.paste(mid.crop((0, 0, 1, H)).resize((SIDE, H)), (0, 0))
    canvas.paste(mid.crop((CW - 1, 0, CW, H)).resize((SIDE, H)), (SIDE + CW, 0))
    canvas.paste(mid, (SIDE, 0))
    mask = Image.new("L", (W, H), 0)
    m = np.array(mask)
    e = 8 + edge * CW // 800
    m[:, :SIDE + e] = 255
    m[:, SIDE + CW - e:] = 255
    mask = Image.fromarray(m)

    out = pipe(prompt=prompt, image=canvas, mask_image=mask, height=H, width=W, guidance_scale=30.0,
               num_inference_steps=40, max_sequence_length=512,
               generator=torch.Generator("cpu").manual_seed(seed)).images[0]
    small = os.path.join(WORK, f"{h}_s{seed}.png")
    out.save(small)

    # 4x, fitted to the redrawn picture's height
    big = os.path.join(WORK, f"{h}_s{seed}_x4.png")
    esrgan(small, big)
    up = Image.open(big).convert("RGB")
    HH = hd.height
    WW = int(round(HH * 16 / 9 / 2)) * 2
    up = up.resize((WW, HH), Image.LANCZOS)

    # the redrawn picture in the middle; the sides from the outpainting, blended in over a few pixels
    x0 = (WW - hd.width) // 2
    wide = np.array(up).astype(np.float32)
    centre = np.array(hd)[..., :3].astype(np.float32)
    blend = 24
    k = edge * hd.width // 800     # the frame columns: the outpainting's (moved to the screen's edges)
    a = np.zeros(hd.width, np.float32)
    a[k:hd.width - k] = 1
    a[k:k + blend] = np.linspace(0, 1, blend)
    a[hd.width - k - blend:hd.width - k] = np.linspace(1, 0, blend)
    region = wide[:, x0:x0 + hd.width]
    wide[:, x0:x0 + hd.width] = region * (1 - a[None, :, None]) + centre * a[None, :, None]
    # see-through parts of the picture (holes for the animated buttons) stay see-through
    alpha = np.full((HH, WW), 255, np.uint8)
    alpha[:, x0:x0 + hd.width] = np.array(hd)[..., 3]
    res = Image.fromarray(np.dstack([np.clip(wide + 0.5, 0, 255).astype(np.uint8), alpha]), "RGBA")
    res.save(os.path.join(WORK, f"{h}_s{seed}_wide.png"))
    print("saved", h, WW, HH)


if __name__ == "__main__":
    main()
