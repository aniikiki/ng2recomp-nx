#!/usr/bin/env python3
# The application icon (packaging/windows/ng2.ico, packaging/appimage/ng2.png;
# the window's too, built in from the .ico: src/app_icon.cpp), made from the
# README banner alone (docs/images/banner.png, the project's own picture),
# nothing from the game's files: the banner's first N, chrome rim round a
# black face, on the piece of the banner's brushed-metal plate under it, cut
# to a near square that keeps the plate's slanted left tip (shortened), with a
# bevel drawn round the cut; and the banner's red brush-stroke II. The
# surround is transparent, but in sheer2-black, the packaged one, where a
# black square fills the whole icon:
#   tools/make_icon.py out/icon/own sheer2-black
#   cp out/icon/own/sheer2-black.ico packaging/windows/ng2.ico
#   cp out/icon/own/sheer2-black-256.png packaging/appimage/ng2.png
#
# Each size is drawn on its own from a 1024 px canvas and brought down, not
# scaled from the master: the small sizes make the N larger in the square,
# widen and fatten the II, and redraw the rim (a white band and a dark outline
# grown from the N's face) so that at 32 and 16 px the N still reads and the
# II is still red.
#
# Variants (small departures from one composition):
#   match   the composition of the launcher picture the icon was asked to
#           look like: plate under half the height, the II the full height
#   large   the same with the N and plate about 1.3x larger, the II's ends
#           reaching the top and bottom edges
#   clean   as large, the II only behind the plate (no stain on the plate)
#   bare    as large without the plate: the N alone, the II behind it and
#           seen between its strokes
# and with the II in front, splashed in full red over the plate and the N
# (its strokes hardly widened or fattened at the small sizes, so the N stays):
#   over        the composition of match
#   over-left   that of large, the II further left: down the N's left stem
#               and the plate's left edge, clear of most of the diagonal
#   over-sheer  that of large, the II in full red above and below the plate
#               and let through at 62% over the plate and the N
#   sheer2      a longer II (the plate about 1.15x, between match and large),
#               full red everywhere but over the N itself, face and rim,
#               where it is let through at 83%
#   sheer2-black  sheer2 on a black square, its corners not rounded, the
#               plate (without its tip) in the middle
#
# usage: tools/make_icon.py <out dir> [variant ...]
# writes <variant>-512.png (the master), -256, -128, -64, -48, -32, -16 and
# <variant>.ico (256 to 16) for each variant, and sheet.png (the II behind),
# sheet2.png (the II in front) and sheet3.png (over-sheer, sheer2 and sheer2-black): their variants at 256, 64, 48, 32 and 16
# on a dark and a light background.
import os
import sys
import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
BANNER = os.path.join(HERE, "..", "docs", "images", "banner.png")

CANVAS = 1024               # every size is drawn here first
SIZES = [512, 256, 128, 64, 48, 32, 16]
ICO_SIZES = [256, 128, 64, 48, 32, 16]
SHEET_SIZES = [256, 64, 48, 32, 16]

# Places in the banner, in its pixels ("units" below).
PLATE_L, PLATE_T, PLATE_R, PLATE_B = 125, 130, 341, 354   # the plate under the N
TIP_X, TIP_Y = 85, 56       # the banner's tip: this far left of and below the corner
N_BOX = (132, 138, 334, 344)                # the N with its rim
II_BOX = (1020, 64, 1200, 608)              # the brush-stroke II
II_ANCHOR = (1073, 223)     # a point between the II's strokes that goes ...
II_AT = (194, 130)          # ... here: on the plate's top edge, left of centre
II_SCALE = 0.93
CENTRE = (213, 236)         # the unit at the middle of the icon

RED_TOP = np.array([228, 4, 38], float)     # the II's heads
RED_LOW = np.array([196, 3, 34], float)     # its drips
STAIN = (64, 0, 32)                         # the II where it crosses the plate

# Per size: zoom (N and plate; 1 = a banner pixel is a 512 px icon's pixel),
# ii_w / ii_h (the II stretched round its anchor; ii_low: its part below the
# anchor, where the heads are squeezed more than the drips), ii_grow (its strokes
# fattened, in units), rim (width of the redrawn rim in units, 0 = the
# banner's own), outline (width of the dark line round that rim), plate
# (brightness gain), sharpen (unsharp percent after the reduction).
BASE = dict(zoom=1.0, ii_w=1.0, ii_h=1.0, ii_low=None, ii_grow=0.0, rim=0.0, outline=None,
            plate=1.0, sharpen=0)
MATCH = {
    512: dict(),
    256: dict(sharpen=40),
    128: dict(rim=7.0, ii_grow=1.0, plate=1.1, sharpen=60),
    64: dict(zoom=1.12, ii_h=0.9, ii_w=1.1, ii_grow=2.0, rim=9.0, plate=1.2, sharpen=70),
    48: dict(zoom=1.2, ii_h=0.8, ii_low=0.82, ii_w=1.15, ii_grow=3.0, rim=10.0, plate=1.25,
             sharpen=60),
    32: dict(zoom=1.35, ii_h=0.6, ii_low=0.8, ii_w=1.3, ii_grow=5.0, rim=13.0, outline=1.0, plate=1.35,
             sharpen=25),
    16: dict(zoom=1.5, ii_h=0.47, ii_low=0.74, ii_w=1.5, ii_grow=9.0, rim=16.0, outline=0.0, plate=1.5),
}
LARGE = {
    512: dict(zoom=1.3, ii_h=0.7, ii_low=0.78, ii_w=1.05),
    256: dict(zoom=1.3, ii_h=0.7, ii_low=0.78, ii_w=1.05, sharpen=40),
    128: dict(zoom=1.3, ii_h=0.7, ii_low=0.78, ii_w=1.1, ii_grow=1.0, rim=7.0, plate=1.1,
              sharpen=60),
    64: dict(zoom=1.36, ii_h=0.66, ii_low=0.76, ii_w=1.2, ii_grow=2.0, rim=9.0, plate=1.2,
             sharpen=70),
    48: dict(zoom=1.4, ii_h=0.62, ii_low=0.74, ii_w=1.25, ii_grow=3.0, rim=10.0, plate=1.25,
             sharpen=60),
    32: dict(zoom=1.45, ii_h=0.55, ii_low=0.72, ii_w=1.35, ii_grow=5.0, rim=13.0, outline=1.0, plate=1.35,
             sharpen=25),
    16: dict(zoom=1.55, ii_h=0.45, ii_low=0.72, ii_w=1.5, ii_grow=9.0, rim=16.0, outline=0.0, plate=1.5),
}
# As LARGE with the plate a little smaller, which leaves the II longer.
LONG = {sz: dict(LARGE[sz], **d) for sz, d in {
    512: dict(zoom=1.15, ii_h=0.85, ii_low=0.9),
    256: dict(zoom=1.15, ii_h=0.85, ii_low=0.9),
    128: dict(zoom=1.15, ii_h=0.85, ii_low=0.9),
    64: dict(zoom=1.22, ii_h=0.8, ii_low=0.84),
    48: dict(zoom=1.28, ii_h=0.74, ii_low=0.8),
    32: dict(zoom=1.38, ii_h=0.62, ii_low=0.76),
    16: dict(zoom=1.5, ii_h=0.5, ii_low=0.74),
}.items()}
VARIANTS = {
    "match": dict(sizes=MATCH, plate=True, stain=True),
    "large": dict(sizes=LARGE, plate=True, stain=True),
    "clean": dict(sizes=LARGE, plate=True, stain=False),
    "bare": dict(sizes=LARGE, plate=False, stain=False),
    "over": dict(sizes=MATCH, plate=True, stain=False, over=True),
    "over-left": dict(sizes=LARGE, plate=True, stain=False, over=True, ii_dx=-48),
    "over-sheer": dict(sizes=LARGE, plate=True, stain=False, over=True, sheer=0.62),
    "sheer2": dict(sizes=LONG, plate=True, stain=False, over=True, sheer=0.83, sheer_n=True),
    "sheer2-black": dict(sizes=LONG, plate=True, stain=False, over=True, sheer=0.83, sheer_n=True,
                         back=(0, 0, 0)),
}
# The sheets: which variants each one shows.
SHEETS = {
    "sheet.png": ["match", "large", "clean", "bare"],
    "sheet2.png": ["over", "over-left", "over-sheer"],
    "sheet3.png": ["over-sheer", "sheer2", "sheer2-black"],
}


def grow(mask, px):
    """A black-or-white L image dilated by px: a box blur reaches exactly px
    each way, so whatever it leaves above zero is the grown shape (a rank
    filter this wide is far too slow); a light blur then rounds the corners."""
    if px < 0.5:
        return mask
    out = mask.filter(ImageFilter.BoxBlur(px)).point(lambda v: 255 if v > 0 else 0)
    if px >= 3:
        out = out.filter(ImageFilter.GaussianBlur(px * 0.25))
        out = out.point(lambda v: 255 if v > 96 else 0)
    return out


def shrink(mask, px):
    return ImageChops.invert(grow(ImageChops.invert(mask), px))


class Banner:
    """The banner and the three things taken from it."""

    def __init__(self):
        self.img = Image.open(BANNER).convert("RGBA")
        a = np.asarray(self.img).astype(float)

        # The II: whatever is red in its box, as coverage; its colour is
        # painted fresh (the banner's red is a little more orange).
        x0, y0, x1, y1 = II_BOX
        box = a[y0:y1, x0:x1]
        red = box[..., 0] - np.maximum(box[..., 1], box[..., 2])
        cover = np.clip((red - 40) / 140, 0, 1) * (box[..., 3] / 255)
        self.ii = Image.fromarray((cover * 255).astype(np.uint8))

        # The plate under the N. The banner's GAIDEN reaches into its lower
        # right corner: that corner is filled with plate from the left of it,
        # mirrored back and forth.
        plate = a.copy()
        sx0, sx1 = 212, 258
        span = sx1 - sx0
        for x in range(266, PLATE_R + 2):
            k = (x - 266) % (2 * span)
            src = sx1 - 1 - k if k < span else sx0 + (k - span)
            plate[334:PLATE_B + 2, x] = a[334:PLATE_B + 2, src]
        # ... except what is the N's own lower right serif.
        keep = np.zeros(a.shape[:2], bool)
        keep[334:340, 266:PLATE_R + 2] = a[334:340, 266:PLATE_R + 2, :3].max(-1) < 30
        ys, xs = np.nonzero(keep)
        plate[ys, xs] = a[ys, xs]
        self.plate = Image.fromarray(plate.astype(np.uint8))

        # The N's face: the black inside its rim.
        x0, y0, x1, y1 = N_BOX
        lum = a[..., :3].max(-1)
        face = np.zeros(a.shape[:2])
        face[y0:y1, x0:x1] = 255 - np.clip(lum[y0:y1, x0:x1] * 5, 0, 255)
        self.face = Image.fromarray(face.astype(np.uint8))


def to_canvas(p, s, off):
    return ((p[0] - CENTRE[0]) * s + CANVAS / 2, (p[1] - CENTRE[1]) * s + CANVAS / 2 + off)


def place(src, box, s, off, sx=1.0, sy=1.0, resample=Image.BICUBIC):
    """The banner box `box` of image `src` on an empty canvas, at s px a unit."""
    crop = src.crop(box)
    w = max(1, int(round((box[2] - box[0]) * s * sx)))
    h = max(1, int(round((box[3] - box[1]) * s * sy)))
    crop = crop.resize((w, h), resample)
    out = Image.new(src.mode, (CANVAS, CANVAS), 0)
    x, y = to_canvas((box[0], box[1]), s, off)
    out.paste(crop, (int(round(x)), int(round(y))))
    return out


def draw(banner, variant, size):
    """One size of one variant, as an RGBA image of that size."""
    v = VARIANTS[variant]
    p = dict(BASE, **v["sizes"][size])
    s = CANVAS / 512 * p["zoom"]
    # Up and down the picture is centred on what it holds, the II's heads to
    # the lower of its drips and the plate's bottom; where that is taller
    # than the square the heads stay whole and the drips fade out at the
    # bottom edge.
    wider = p["ii_w"] if not v.get("over") else 1 + (p["ii_w"] - 1) * 0.3
    isx, isy = II_SCALE * wider, II_SCALE * p["ii_h"]
    ilow = II_SCALE * (p["ii_low"] or p["ii_h"])
    margin = CANVAS * 0.012
    top = II_AT[1] - (II_ANCHOR[1] - 71) * isy
    bottom = max(II_AT[1] + (602 - II_ANCHOR[1]) * ilow, PLATE_B + 4)
    off = (CENTRE[1] - (top + bottom) / 2) * s
    off = max(off, margin - ((top - CENTRE[1]) * s + CANVAS / 2))

    # The N's face, cleaned: the banner's thin shadow lines near it are as
    # black as the face; an opening drops them, then the face is taken back to
    # its own outline where it survived.
    pad = 24
    nbox = (N_BOX[0] - pad, N_BOX[1] - pad, N_BOX[2] + pad, N_BOX[3] + pad)
    face = place(banner.face, nbox, s, off).point(lambda t: 255 if t > 128 else 0)
    core = grow(shrink(face, 4 * s), 6 * s)
    face = ImageChops.multiply(face, core)
    face = face.filter(ImageFilter.GaussianBlur(0.8)).point(lambda t: 255 if t > 127 else 0)
    n_mask = grow(face, 10.5 * s)       # the N with its rim and outline

    # The II, behind everything.
    ax, ay = II_ANCHOR
    ii = Image.new("L", (CANVAS, CANVAS), 0)
    wide = int(round((II_BOX[2] - II_BOX[0]) * isx * s))
    x, y = to_canvas((II_AT[0] + v.get("ii_dx", 0) - (ax - II_BOX[0]) * isx, II_AT[1]), s, off)
    split = ay - II_BOX[1]
    w0, h0 = banner.ii.size
    upper = banner.ii.crop((0, 0, w0, split))
    upper = upper.resize((wide, int(round(split * isy * s))), Image.LANCZOS)
    lower = banner.ii.crop((0, split, w0, h0))
    lower = lower.resize((wide, int(round((h0 - split) * ilow * s))), Image.LANCZOS)
    ii.paste(upper, (int(round(x)), int(round(y)) - upper.size[1]))
    ii.paste(lower, (int(round(x)), int(round(y))))
    if p["ii_grow"] > 0:
        g = p["ii_grow"] * s * (0.25 if v.get("over") else 1.0)
        ii = ii.filter(ImageFilter.BoxBlur(g)).point(lambda t: min(255, t * 6))
        ii = ii.filter(ImageFilter.GaussianBlur(g * 0.3))
        ii = ii.point(lambda t: min(255, int(t * 1.6)))
    fade = np.clip((CANVAS - margin - np.arange(CANVAS)) / (CANVAS * 0.07), 0, 1)[:, None]
    ii = Image.fromarray((np.asarray(ii) * fade).astype(np.uint8))
    t = np.linspace(0, 1, CANVAS)[:, None, None]
    red = (RED_TOP * (1 - t) + RED_LOW * t) * np.ones((1, CANVAS, 1))
    splash = Image.fromarray(np.dstack([red, np.asarray(ii)[..., None]]).astype(np.uint8), "RGBA")
    out = Image.new("RGBA", (CANVAS, CANVAS), 0) if v.get("over") else splash.copy()

    if v["plate"]:
        # The plate: the banner's, inside a near square with a short tip.
        tip = 0.5
        poly = [(PLATE_L - TIP_X * tip, PLATE_T), (PLATE_R, PLATE_T), (PLATE_R, PLATE_B),
                (PLATE_L, PLATE_B), (PLATE_L, PLATE_T + TIP_Y * tip)]
        mask = Image.new("L", (CANVAS, CANVAS), 0)
        ImageDraw.Draw(mask).polygon([to_canvas(q, s, off) for q in poly], fill=255)
        pbox = (PLATE_L - TIP_X - 4, PLATE_T - 4, PLATE_R + 6, PLATE_B + 6)
        plate = place(banner.plate, pbox, s, off).convert("RGB")
        if p["plate"] != 1.0:
            # Lighter metal for the small sizes; the N's own pixels stay.
            lit = plate.point(lambda t: min(255, int(t * p["plate"] + 10 * (p["plate"] - 1))))
            plate = Image.composite(plate, lit, n_mask)
        # A bevel round the cut: a lit band along the top and left edges, a
        # dark one along the bottom and right.
        b = max(2, int(round(2.6 * s)))
        inner = shrink(mask, b)
        band = ImageChops.subtract(mask, inner)
        lit_side = ImageChops.subtract(mask, ImageChops.offset(mask, b, b))
        dark_side = ImageChops.subtract(mask, ImageChops.offset(mask, -b, -b))
        lit_side = ImageChops.multiply(lit_side, band)
        dark_side = ImageChops.multiply(ImageChops.subtract(dark_side, lit_side), band)
        plate = Image.composite(Image.new("RGB", plate.size, (176, 176, 174)), plate, lit_side)
        plate = Image.composite(Image.new("RGB", plate.size, (58, 58, 58)), plate, dark_side)
        if v["stain"]:
            where = ImageChops.multiply(ii, ImageChops.invert(n_mask)).point(lambda t: int(t * 0.86))
            plate = Image.composite(Image.new("RGB", plate.size, STAIN), plate, where)
        plate.putalpha(mask)
        out.alpha_composite(plate)
    else:
        # The N alone: its pixels from the banner, with a soft dark edge so
        # the rim holds on a light background.
        nimg = place(banner.img, nbox, s, off).convert("RGB")
        edge = grow(n_mask, 1.5 * s).filter(ImageFilter.GaussianBlur(1.2 * s))
        shadow = Image.new("RGBA", (CANVAS, CANVAS), (12, 12, 14, 0))
        shadow.putalpha(edge.point(lambda t: int(t * 0.85)))
        out.alpha_composite(shadow)
        nimg.putalpha(n_mask.filter(ImageFilter.GaussianBlur(0.7)))
        out.alpha_composite(nimg)

    if p["rim"] > 0:
        # The rim again, wide enough for this size: a dark outline, a chrome
        # band (white, a little darker down the letter), the black face.
        r = p["rim"] * s
        band = grow(face, r)
        line = p["outline"] if p["outline"] is not None else p["rim"] * 0.3 + 1.5
        outline = grow(face, r + line * s)
        layer = Image.new("RGBA", (CANVAS, CANVAS), (16, 16, 18, 0))
        layer.putalpha(outline)
        out.alpha_composite(layer)
        y0 = to_canvas((0, N_BOX[1]), s, off)[1]
        y1 = to_canvas((0, N_BOX[3]), s, off)[1]
        t = np.clip((np.arange(CANVAS) - y0) / (y1 - y0), 0, 1)[:, None, None]
        chrome = (250 - 52 * t) * np.ones((1, CANVAS, 3))
        layer = Image.fromarray(np.dstack([chrome, np.asarray(band)[..., None]]).astype(np.uint8),
                                "RGBA")
        out.alpha_composite(layer)
        layer = Image.new("RGBA", (CANVAS, CANVAS), (4, 3, 5, 0))
        layer.putalpha(face)
        out.alpha_composite(layer)

    if v.get("over"):
        if v.get("sheer"):
            a = np.asarray(splash).copy()
            under = n_mask.filter(ImageFilter.GaussianBlur(0.7)) if v.get("sheer_n") \
                else out.getchannel("A")
            cover = np.asarray(under).astype(float) / 255
            a[..., 3] = (a[..., 3] * (1 - cover * (1 - v["sheer"]))).astype(np.uint8)
            splash = Image.fromarray(a, "RGBA")
        out.alpha_composite(splash)
    if v.get("back"):
        # On a square the eye takes the plate's middle, not that of the whole
        # with its tip: moved there, the tip left of it.
        middle = Image.new("RGBA", out.size, 0)
        middle.paste(out, (int(round((CENTRE[0] - (PLATE_L + PLATE_R) / 2) * s)), 0))
        out = middle
    small = out.resize((size, size), Image.LANCZOS)
    if p["sharpen"]:
        rgb = small.convert("RGB").filter(ImageFilter.UnsharpMask(0.6, p["sharpen"], 0))
        rgb.putalpha(small.getchannel("A"))
        small = rgb
    if v.get("back"):
        square = Image.new("RGBA", small.size, v["back"] + (255,))
        square.alpha_composite(small)
        small = square
    return small


def sheet(icons, path):
    """Every variant at the sheet sizes, on a dark and a light background."""
    names = list(icons)
    label_w, pad = 150, 24
    row_w = sum(SHEET_SIZES) + pad * (len(SHEET_SIZES) + 1)
    row_h = SHEET_SIZES[0] + 2 * pad
    img = Image.new("RGB", (label_w + 2 * row_w, row_h * len(names) + 30), (255, 255, 255))
    d = ImageDraw.Draw(img)
    font = ImageFont.load_default(16)
    x = label_w + pad
    for sz in SHEET_SIZES:
        d.text((x, 6), str(sz), font=font, fill=(0, 0, 0))
        d.text((x + row_w, 6), str(sz), font=font, fill=(0, 0, 0))
        x += sz + pad
    for r, name in enumerate(names):
        y = 30 + r * row_h
        d.text((10, y + row_h // 2 - 8), name, font=font, fill=(0, 0, 0))
        for k, back in enumerate([(0x1e, 0x23, 0x30), (0xec, 0xec, 0xec)]):
            d.rectangle([label_w + k * row_w, y, label_w + (k + 1) * row_w - 1, y + row_h - 1],
                        fill=back)
            x = label_w + k * row_w + pad
            for sz in SHEET_SIZES:
                icon = icons[name][sz]
                img.paste(icon, (x, y + pad), icon)
                x += sz + pad
    img.save(path)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__ or "usage: tools/make_icon.py <out dir> [variant ...]")
    out = sys.argv[1]
    names = sys.argv[2:] or list(VARIANTS)
    os.makedirs(out, exist_ok=True)
    banner = Banner()
    icons = {}
    for name in names:
        icons[name] = {sz: draw(banner, name, sz) for sz in SIZES}
        for sz, icon in icons[name].items():
            icon.save(os.path.join(out, f"{name}-{sz}.png"))
        by = icons[name]
        by[256].save(os.path.join(out, f"{name}.ico"), format="ICO",
                     sizes=[(sz, sz) for sz in ICO_SIZES],
                     append_images=[by[sz] for sz in ICO_SIZES[1:]])
    for name, rows in SHEETS.items():
        rows = {r: icons[r] for r in rows if r in icons}
        if rows:
            sheet(rows, os.path.join(out, name))


if __name__ == "__main__":
    main()
