"""
PoqHD videos: the upscaled frames made into movie_hd's MP4s.

  video/<name>/in/%05d.png   the original's frames, 640x300 (ffmpeg, from the earlier 640x300 movie_hd MP4s
                             made from movie/<name>.avi)
  video/<name>/x4/%05d.png   the same, realesrgan-x4plus (2560x1200)
  -> out/movie_hd/<name>.mp4  1280x600: the 4x frames made half as large (cleaner than an upscale to 2x),
                              H.264 (High, level 4.1, yuv420p, CRF 28, the originals being 640x300; env CRF)
                              at the original's frame rate
                              + the original's audio (movie/<name>.avi, PCM) as AAC

Each frame keeps the original's tone, as the game's pictures do (world_upscale.py):
the upscale's coarse colour is replaced by the original's, its detail kept.

usage: python video_encode.py <name> [<name> ...]   (logo1 Start End; folders in the working folder, see common.py;
       the game folder: env POQ_GAME, default Steam's)
"""
import os, sys, json, subprocess, tempfile
from multiprocessing import Pool
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import WORK, keep_tone

GAME = os.environ.get("POQ_GAME", r"C:\Program Files (x86)\Steam\steamapps\common\POQ")
FFMPEG = os.environ.get("FFMPEG", "ffmpeg")
FFPROBE = os.environ.get("FFPROBE", "ffprobe")
SCALE = 2    # the output's, of the original's size
# AAC by channels, as in the earlier 640x300 MP4s (Start, End mono; logo1 stereo): their audio packet for packet
AUDIO_RATE = {1: "96k", 2: "160k"}


def frame(job):
    src, up = job
    o = Image.open(src).convert("RGB")
    u = Image.open(up).convert("RGB").resize((o.width * SCALE, o.height * SCALE), Image.LANCZOS)
    return keep_tone(u, o, SCALE).tobytes()


def source(name, tmp):
    """movie/<name>.avi; End.avi's first byte is 0 instead of the R of RIFF, which ffmpeg does not read:
    then a copy in tmp with it put back"""
    path = os.path.join(GAME, "movie", name + ".avi")
    with open(path, "rb") as f:
        if f.read(4) != b"\0IFF":
            return path
        data = f.read()
    path = os.path.join(tmp, name + ".avi")
    with open(path, "wb") as f:
        f.write(b"RIFF" + data)
    return path


def probe(path):
    """the video's frame rate (as ffprobe gives it, e.g. 24/1) and the audio's channels"""
    r = subprocess.run([FFPROBE, "-v", "error", "-show_entries", "stream=codec_type,r_frame_rate,channels", "-of", "json", path],
                       capture_output=True, text=True, check=True)
    streams = json.loads(r.stdout)["streams"]
    rate = next(s["r_frame_rate"] for s in streams if s["codec_type"] == "video")
    channels = next(s["channels"] for s in streams if s["codec_type"] == "audio")
    return rate, channels


def original(name, tmp):
    """the original's frame rate, and its audio made AAC in tmp: a file of its own, copied into the MP4
    (encoded in the same run, -shortest would end the video at another frame than in the shipped MP4s)"""
    src = source(name, tmp)
    rate, channels = probe(src)
    aac = os.path.join(tmp, name + ".m4a")
    subprocess.run([FFMPEG, "-v", "error", "-y", "-i", src, "-map", "0:a", "-c:a", "aac", "-b:a", AUDIO_RATE[channels], aac],
                   check=True)
    return rate, aac


def command(rate, aac, w, h, out):
    """ffmpeg: the frames (rgb24, w x h) from stdin at rate, the audio copied from aac"""
    return [FFMPEG, "-v", "error", "-y",
            "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", "%dx%d" % (w, h), "-r", rate, "-i", "-",
            "-i", aac, "-map", "0:v", "-map", "1:a", "-c:a", "copy",
            "-c:v", "libx264", "-preset", "slow", "-crf", os.environ.get("CRF", "28"), "-profile:v", "high", "-level", "4.1",
            "-vf", "scale=out_color_matrix=bt709:out_range=tv", "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
            "-movflags", "+faststart", "-shortest", out]


def encode(name):
    d = os.path.join(WORK, "video", name)
    names = sorted(f for f in os.listdir(os.path.join(d, "in")) if f.endswith(".png"))
    if not names or not all(os.path.exists(os.path.join(d, "x4", f)) for f in names):
        sys.exit("%s: not all frames upscaled" % name)
    w, h = (v * SCALE for v in Image.open(os.path.join(d, "in", names[0])).size)
    out_dir = os.path.join(WORK, "out", "movie_hd")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, name + ".mp4")
    with tempfile.TemporaryDirectory(prefix="poqhd_v_", ignore_cleanup_errors=True) as tmp:
        p = subprocess.Popen(command(*original(name, tmp), w, h, out), stdin=subprocess.PIPE)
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
