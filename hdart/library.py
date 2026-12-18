"""
PoqHD: the pictures PoqHD adds to the game, packed as a library of the game's own kind.

  added/<name>.png      a picture as large as the game's own of its kind (an item in the bag: 28x28)
  added/<name>_hd.png   its redrawn version
      -> added/poqhd.lib (game: PoqHD\\poqhd.lib), out/<hash>.png (game: PoqHD\\hdart)

A library of the game (Res\\*.Lib) is a header ("Lib 1.01", the count of its entries at 0x10), from
0x100 each entry's offset and size, then the entries. A picture is an "xbm": 64 bytes of header
(width and height at 0x14, 16 bits 565 in runs, the key colour F81F), each line's offset from the
table of them, and the lines: a count of bytes that show nothing, a count of bytes of pixels and
the pixels, until the line is full. What a table of the game names as an item's picture in the bag
is not the picture but a record of 44 bytes that names the picture by its number: an entry of its
own.

Each picture here is two entries, the picture and then its record. A library has a range of
numbers (Res\\Combination.json); PoqHD's begins at FIRST, as src/game/library.hpp has it, where
the pictures' numbers are too, in the order of PICTURES.

usage: python library.py          the library and the redrawn versions made
       python library.py check    every picture of the game's ResUI.Lib written again: the game's bytes?
"""
import os, struct, sys
import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import WORK

ADDED = os.path.join(WORK, "added")
OUT = os.path.join(WORK, "out")
GAME = os.environ.get("POQHD_GAME", r"C:\Program Files (x86)\Steam\steamapps\common\POQ")

FIRST = 13631488            # library::first
PICTURES = ["popsoft"]      # entry 0 the picture, entry 1 its record: number FIRST + 1
KEY = 0xF81F
RUNS_565 = 0x11010          # an xbm's kind: 16 bits, 565, in runs


def read_lib(path):
    """(the entries' places, entry(i)) of a library"""
    f = open(path, "rb")
    count = struct.unpack_from("<I", f.read(0x100), 0x10)[0]
    index = [struct.unpack("<II", f.read(8)) for _ in range(count)]

    def entry(i):
        f.seek(index[i][0])
        return f.read(index[i][1])

    return index, entry


def decode(xbm):
    """(w, h, pixels: 565, KEY where it shows nothing) of an xbm in runs without an alpha channel; None: another kind"""
    if len(xbm) < 0x40 or xbm[:4] != b"xbm\0":
        return None
    w, h, kind, _ = struct.unpack_from("<IIII", xbm, 0x14)
    if kind != RUNS_565 or xbm[0x24]:
        return None
    px = [KEY] * (w * h)
    for y in range(h):
        o = 0x40 + struct.unpack_from("<i", xbm, 0x40 + y * 4)[0]
        x = 0
        while x < w * 2:
            x += struct.unpack_from("<H", xbm, o)[0]
            if x >= w * 2:
                break
            n = struct.unpack_from("<H", xbm, o + 2)[0]
            px[y * w + x // 2:y * w + (x + n) // 2] = struct.unpack_from("<%dH" % (n // 2), xbm, o + 4)
            x += n
            o += 4 + n
    return w, h, px


def encode(w, h, px, header=None):
    """the xbm of a picture, its lines in runs (header: another xbm's, for what of it this does not set)"""
    lines = []
    for y in range(h):
        row, line, x = px[y * w:(y + 1) * w], b"", 0
        while x < w:
            start = x
            while x < w and row[x] == KEY:
                x += 1
            nothing = (x - start) * 2
            if x == w:
                line += struct.pack("<H", nothing)
                break
            start = x
            while x < w and row[x] != KEY:
                x += 1
            line += struct.pack("<HH%dH" % (x - start), nothing, (x - start) * 2, *row[start:x])
        lines.append(line)
    table, at = b"", h * 4
    for line in lines:
        table += struct.pack("<i", at)
        at += len(line)
    head = bytearray(header[:0x40] if header else b"xbm\0" + bytes(60))
    struct.pack_into("<IIII", head, 0x14, w, h, RUNS_565, KEY)
    return bytes(head) + table + b"".join(lines)


def record(number):
    """what a table names: the picture with this number, alone and still"""
    return struct.pack("<11i", 1, 1, 4, 7, 0, 4, number, 0, 0, 0, 0)


def pixels(path):
    """a picture's (w, h, pixels) as the game has them: 565, what is see-through the key colour"""
    rgba = np.asarray(Image.open(path).convert("RGBA")).astype(np.uint32)
    px = (rgba[..., 0] >> 3) << 11 | (rgba[..., 1] >> 2) << 5 | rgba[..., 2] >> 3
    shows = rgba[..., 3] >= 128
    if (shows & (px == KEY)).any():
        raise SystemExit("%s has the key colour where it shows" % path)
    px[~shows] = KEY
    return rgba.shape[1], rgba.shape[0], px.ravel().tolist()


def hash_of(w, h, px):
    """what a redrawn version is found by (draw::pictures::hash_of): FNV-1a over the pixels and the size"""
    v = 2166136261
    for b in struct.pack("<%dH" % len(px), *px):
        v = ((v ^ b) * 16777619) & 0xFFFFFFFF
    for n in (w, h):
        v = ((v ^ n) * 16777619) & 0xFFFFFFFF
    return v


def make():
    entries = []
    for name in PICTURES:
        w, h, px = pixels(os.path.join(ADDED, name + ".png"))
        number = FIRST + len(entries)
        entries += [encode(w, h, px), record(number)]
        redrawn = os.path.join(OUT, "%08X.png" % hash_of(w, h, px))
        Image.open(os.path.join(ADDED, name + "_hd.png")).convert("RGBA").save(redrawn)
        print("%s: %dx%d, the picture %d, in the tables %d, redrawn %s" % (name, w, h, number, number + 1, os.path.basename(redrawn)))
    at = 0x100 + 8 * len(entries)
    index = b""
    for e in entries:
        index += struct.pack("<II", at, len(e))
        at += len(e)
    lib = os.path.join(ADDED, "poqhd.lib")
    with open(lib, "wb") as f:
        f.write((b"Lib 1.01\0" + b"\xCC" * 7 + struct.pack("<I", len(entries))).ljust(0x100, b"\0") + index + b"".join(entries))
    print("%s: %d entries, %d bytes" % (lib, len(entries), at))


def check():
    index, entry = read_lib(os.path.join(GAME, "Res", "ResUI.Lib"))
    same = other = 0
    for i in range(len(index)):
        e = entry(i)
        picture = decode(e)
        if not picture:
            other += 1
        elif encode(*picture, header=e) == e:
            same += 1
        else:
            raise SystemExit("entry %d written again is not the game's" % i)
    print("ResUI.Lib: %d pictures in runs written again are the game's bytes (%d entries of other kinds)" % (same, other))


if __name__ == "__main__":
    check() if sys.argv[1:] == ["check"] else make()
