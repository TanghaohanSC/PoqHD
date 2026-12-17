"""
PoqHD videos: the upscaled frames made into movie_hd's MP4s.

  video/<name>/in/%05d.png   the frames of movie_hd/<name>.mp4 (640x300, ffmpeg)
  video/<name>/x4/%05d.png   the same, realesrgan-x4plus (2560x1200)
  -> out/movie_hd/<name>.mp4  1280x600: the 4x frames made half as large (cleaner than an upscale to 2x),
                              H.264 (High, level 4.1, yuv420p, CRF 28, the originals being 640x300; env CRF)
                              + the original's audio, copied

Each frame keeps the original's tone, as the game's pictures do (world_upscale.py):
the upscale's coarse colour is replaced by the original's, its detail kept.

usage: python video_encode.py <name> [<name> ...]   (logo1 Start End)
"""
import os, sys, subprocess
from multiprocessing import Pool

import numpy as np
from PIL import Image, ImageFilter

HERE = os.path.dirname(os.path.abspath(__file__))
GAME = r"C:\Program Files (x86)\Steam\steamapps\common\POQ"
FFMPEG = os.environ.get("FFMPEG", "ffmpeg")
SCALE = 2    # the output's, of the original's size


def frame(job):
    src, up = job
    o = Image.open(src).convert("RGB")
    u = Image.open(up).convert("RGB").resize((o.width * SCALE, o.height * SCALE), Image.LANCZOS)
    ref = o.resize(u.size, Image.BICUBIC)
    blur = ImageFilter.GaussianBlur(SCALE * 1.5)
    a = np.asarray(u, np.float32)
    a += np.asarray(ref.filter(blur), np.float32) - np.asarray(u.filter(blur), np.float32)
    return np.clip(a + 0.5, 0, 255).astype(np.uint8).tobytes()


def encode(name):
    d = os.path.join(HERE, "video", name)
    names = sorted(f for f in os.listdir(os.path.join(d, "in")) if f.endswith(".png"))
    if not names or not all(os.path.exists(os.path.join(d, "x4", f)) for f in names):
        sys.exit("%s: not all frames upscaled" % name)
    w, h = (v * SCALE for v in Image.open(os.path.join(d, "in", names[0])).size)
    orig = os.path.join(GAME, "movie_hd", name + ".mp4")
    out_dir = os.path.join(HERE, "out", "movie_hd")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, name + ".mp4")
    cmd = [FFMPEG, "-v", "error", "-y",
           "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", "%dx%d" % (w, h), "-r", "24", "-i", "-",
           "-i", orig, "-map", "0:v", "-map", "1:a", "-c:a", "copy",
           "-c:v", "libx264", "-preset", "slow", "-crf", os.environ.get("CRF", "28"), "-profile:v", "high", "-level", "4.1",
           "-vf", "scale=out_color_matrix=bt709:out_range=tv", "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
           "-movflags", "+faststart", "-shortest", out]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    jobs = [(os.path.join(d, "in", f), os.path.join(d, "x4", f)) for f in names]
    with Pool(max(1, os.cpu_count() - 2)) as pool:
        for i, data in enumerate(pool.imap(frame, jobs, chunksize=4)):
            p.stdin.write(data)
            if i % 500 == 0:
                print("%s: %d/%d" % (name, i, len(jobs)), flush=True)
    p.stdin.close()
    if p.wait():
        sys.exit("%s: ffmpeg failed" % name)
    print("%s: %s, %.1f MB" % (name, out, os.path.getsize(out) / 1e6), flush=True)


if __name__ == "__main__":
    for n in sys.argv[1:]:
        encode(n)
