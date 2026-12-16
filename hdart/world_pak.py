"""
PoqHD world pictures: the upscaled pictures packed for the game.

  world_out/<Lib>/<hash>.png  (world_upscale.py) + world/<Lib>/<hash>_<w>x<h>.png (the original's size)
  -> <out>  (default out/world.pak, read by poqhd_hdart.c)

Pack: "PQHD", version 1, count (DWORDs); then per picture, sorted by hash:
hash, original width and height (WORDs), offset in 16 byte units, size of its
PNG (16 bytes); then the PNGs, each at a 16 byte boundary. The same picture in
several Libs is packed once.

The UI's pack the same way (its pictures 2x, as the world's; poqhd_hdart.c also uses them
where the game draws a picture whole):
  python world_pak.py --src lib --up ui_out out/ui.pak

usage: python world_pak.py [--src DIR] [--up DIR] [out]
"""
import os, sys, struct

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "world")
UP = os.path.join(HERE, "world_out")


def main():
    args = sys.argv[1:]
    src, up = SRC, UP
    while args[:1] and args[0].startswith("--"):
        if args[0] == "--src":
            src = os.path.join(HERE, args[1])
        elif args[0] == "--up":
            up = os.path.join(HERE, args[1])
        args = args[2:]
    out = args[0] if args else os.path.join(HERE, "out", "world.pak")
    pics = {}
    for lib in sorted(d for d in os.listdir(src) if os.path.isdir(os.path.join(src, d))):
        sizes = {}
        for name in os.listdir(os.path.join(src, lib)):
            if name.lower().endswith(".png") and "_" in name:
                h, wh = name[:-4].split("_", 1)
                w, hh = wh.split("x")
                sizes[h.upper()] = (int(w), int(hh))
        up_dir = os.path.join(up, lib)
        if not os.path.isdir(up_dir):
            continue
        for name in os.listdir(up_dir):
            h = name[:8].upper()
            if h in sizes and h not in pics:
                pics[h] = (os.path.join(up_dir, name), sizes[h])
    keys = sorted(pics, key=lambda h: int(h, 16))
    head = 12 + 16 * len(keys)
    pos = (head + 15) // 16 * 16
    entries, files = [], []
    for h in keys:
        path, (w, hh) = pics[h]
        size = os.path.getsize(path)
        entries.append(struct.pack("<IHHII", int(h, 16), w, hh, pos // 16, size))
        files.append((pos, path))
        pos = (pos + size + 15) // 16 * 16
    tmp = out + ".tmp"
    with open(tmp, "wb") as f:
        f.write(b"PQHD" + struct.pack("<II", 1, len(keys)))
        f.write(b"".join(entries))
        for at, path in files:
            f.write(b"\0" * (at - f.tell()))
            with open(path, "rb") as p:
                f.write(p.read())
    os.replace(tmp, out)
    print(len(keys), "pictures,", round(pos / 2**20), "MB:", out)


if __name__ == "__main__":
    main()
