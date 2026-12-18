"""
PoqHD: the picture of the item 《大众软件》 in the bag, made from a scan of the magazine's cover
(2002, issue 13: the one with the game on it).

  added/popsoft_cover.webp -> added/popsoft.png (28x28, as the game's items are)
                              added/popsoft_hd.png (its redrawn version, 4x)

The game's items are things lying on the black of their slot, turned a little and lit from the
upper left. So is this one: the cover (the scan's cut edges left out, its dullness taken back),
turned by TILT degrees, the block of its pages showing along its right and lower edge. Both
pictures are one master picture made smaller. library.py packs them.

usage: python magazine.py [tilt]
"""
import math, os, sys
import numpy as np
from PIL import Image, ImageDraw, ImageEnhance, ImageFilter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from common import WORK

ADDED = os.path.join(WORK, "added")
COVER = (13, 2, 800, 1006)      # the cover within the scan: without the spine's sliver and the line cut off at the bottom
SLOT = 28                       # an item's picture in the bag
HD = 4                          # the redrawn version's scale
MASTER = 32                     # the master picture's
TILT = 12                       # degrees, the top to the left
THICK = 0.035                   # the pages' thickness, of the slot
MARGIN = 0.045                  # the black left around the magazine, of the slot
PAPER, BACK = (214, 204, 184), (26, 20, 16)
EDGE_LIT, EDGE_DARK = (255, 244, 214, 255), (60, 30, 20, 255)


def cover():
    """the cover out of the scan: its full range of tones again, a little more colour, the print's grain smoothed"""
    scan = Image.open(os.path.join(ADDED, "popsoft_cover.webp")).convert("RGB").crop(COVER)
    a = np.asarray(scan).astype(np.float32)
    low, high = np.percentile(a, 0.5), np.percentile(a, 99.7)
    even = Image.fromarray((np.clip((a - low) / (high - low), 0, 1) * 255 + 0.5).astype(np.uint8))
    return ImageEnhance.Color(even).enhance(1.12).filter(ImageFilter.MedianFilter(3))


def master(front, tilt):
    """the magazine on black, the largest that fits the slot turned by tilt"""
    size = SLOT * MASTER
    t = math.radians(tilt)
    c, s = math.cos(t), math.sin(t)
    thick = THICK * size
    room = size * (1 - 2 * MARGIN) - thick
    ratio = front.width / front.height
    h = min(room / (ratio * s + c), room / (ratio * c + s))
    w = h * ratio
    centre = size / 2 - thick / 2
    corners = [(centre + x * c + y * s, centre - x * s + y * c) for x, y in ((-w / 2, -h / 2), (w / 2, -h / 2), (w / 2, h / 2), (-w / 2, h / 2))]

    out = Image.new("RGB", (size, size))
    draw = ImageDraw.Draw(out)

    # the back cover and the pages on it, each sheet a step to the lower right of the one above
    steps = max(int(thick), 1)
    for k in range(steps, 0, -1):
        sheet = BACK if k == steps else tuple(int(v * (0.72 + 0.28 * (k % 2))) for v in PAPER)
        draw.polygon([(x + thick * k / steps, y + thick * k / steps) for x, y in corners], fill=sheet)

    # the cover: lighter to the upper left, its upper and left edge catching the light
    face = np.asarray(front.resize((int(w), int(h)), Image.LANCZOS)).astype(np.float32)
    light = np.linspace(1.10, 0.86, face.shape[1])[None, :] * np.linspace(1.06, 0.92, face.shape[0])[:, None]
    lit = Image.fromarray(np.clip(face * light[..., None], 0, 255).astype(np.uint8)).convert("RGBA")
    edge = max(size // 250, 1)
    pen = ImageDraw.Draw(lit)
    pen.rectangle([0, 0, lit.width - 1, lit.height - 1], outline=EDGE_LIT, width=edge)
    pen.line([(lit.width - edge, 0), (lit.width - edge, lit.height)], fill=EDGE_DARK, width=edge)
    pen.line([(0, lit.height - edge), (lit.width, lit.height - edge)], fill=EDGE_DARK, width=edge)
    turned = lit.rotate(tilt, resample=Image.BICUBIC, expand=True)
    out.paste(turned, (round(centre - turned.width / 2), round(centre - turned.height / 2)), turned)
    return out


if __name__ == "__main__":
    picture = master(cover(), float(sys.argv[1]) if sys.argv[1:] else TILT)
    for name, scale in (("popsoft.png", 1), ("popsoft_hd.png", HD)):
        picture.resize((SLOT * scale, SLOT * scale), Image.LANCZOS).save(os.path.join(ADDED, name))
        print(os.path.join(ADDED, name))
