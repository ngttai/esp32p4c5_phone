#!/usr/bin/env python3
"""Makes the built-in wallpapers "def:1" .. "def:6" (phone_wallpaper.cpp), 480x800, each in a blue-violet and a
teal version: layered waves, sharp rings, low-poly facets. Drawn 4x larger and scaled down, so edges are sharp
without steps. Baseline JPEG (the hardware decoder reads no progressive JPEG), quality 95, 4:4:4 colour.
Plain full-range JPEG: the firmware sets the decoder's YUV -> RGB matrix to JFIF (main/jpeg_full_range.c).
Usage: tools/gen_wallpapers.py   (writes ../wallpapers/wall_d1.jpg .. wall_d6.jpg)"""
import math
import os
import random
from PIL import Image, ImageDraw

W, H, S = 480, 800, 4
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "wallpapers")

BLUE = ((14, 26, 58), (78, 36, 104))        # night blue to violet
TEAL = ((8, 46, 46), (16, 22, 38))          # deep teal to slate


def lerp(a, b, t):
    return tuple(int(a[i] + (b[i] - a[i]) * t) for i in range(3))


def gradient(w, h, c1, c2, angle):
    # larger than the picture, turned, then its center: no corner left unfilled
    side = int((w * w + h * h) ** 0.5) + 2
    m = Image.linear_gradient("L").resize((side, side)).rotate(angle, resample=Image.BICUBIC)
    m = m.crop(((side - w) // 2, (side - h) // 2, (side - w) // 2 + w, (side - h) // 2 + h))
    return Image.composite(Image.new("RGB", (w, h), c2), Image.new("RGB", (w, h), c1), m)


def waves(top, bot, layers, seed):
    """bands of waves, lighter toward the bottom, a thin light rim on each crest; the top stays plain"""
    w, h = W * S, H * S
    img = gradient(w, h, top, bot, -20)
    rnd = random.Random(seed)
    for y0, amp, col, alpha in layers:
        over = Image.new("RGBA", (w, h))
        d = ImageDraw.Draw(over)
        f1, f2 = rnd.uniform(0.6, 1.4), rnd.uniform(1.6, 2.8)
        p1, p2 = rnd.uniform(0, 6.28), rnd.uniform(0, 6.28)
        pts = [(x, y0 * h + amp * h * (math.sin(x / w * f1 * 6.28 + p1) * 0.7 +
                                       math.sin(x / w * f2 * 6.28 + p2) * 0.3)) for x in range(0, w + 8, 8)]
        d.polygon(pts + [(w, h), (0, h)], fill=col + (alpha,))
        d.line(pts, fill=(255, 255, 255, 40), width=S * 3 // 2)
        img = Image.alpha_composite(img.convert("RGBA"), over).convert("RGB")
    return img.resize((W, H), Image.LANCZOS)


def rings(top, bot, seed):
    """sharp circles: flat fills and outlines, some overlapping"""
    w, h = W * S, H * S
    img = gradient(w, h, top, bot, -25).convert("RGBA")
    rnd = random.Random(seed)
    for _ in range(9):
        r = rnd.randint(40, 230) * S
        cx, cy = rnd.randint(-60, W + 60) * S, rnd.randint(-60, H + 60) * S
        over = Image.new("RGBA", (w, h))
        d = ImageDraw.Draw(over)
        if rnd.random() < 0.55:
            d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(255, 255, 255, rnd.randint(12, 26)))
        else:
            d.ellipse([cx - r, cy - r, cx + r, cy + r], outline=(255, 255, 255, rnd.randint(40, 70)), width=2 * S)
        img = Image.alpha_composite(img, over)
    return img.convert("RGB").resize((W, H), Image.LANCZOS)


def facets(c1, c2, seed):
    """low-poly: a jittered grid of triangles, each shaded from the gradient plus a little noise"""
    rnd = random.Random(seed)
    w, h = W * S, H * S
    img = Image.new("RGB", (w, h))
    d = ImageDraw.Draw(img)
    cols, rows = 6, 10
    pts = [[(min(max((x + rnd.uniform(-0.38, 0.38) * (0 < x < cols)) * w / cols, 0), w),
             min(max((y + rnd.uniform(-0.38, 0.38) * (0 < y < rows)) * h / rows, 0), h))
            for x in range(cols + 1)] for y in range(rows + 1)]
    for y in range(rows):
        for x in range(cols):
            a, b, c, e = pts[y][x], pts[y][x + 1], pts[y + 1][x], pts[y + 1][x + 1]
            for tri in ((a, b, e), (a, e, c)) if (x + y) % 2 else ((a, b, c), (b, e, c)):
                cx = sum(p[0] for p in tri) / 3 / w
                cy = sum(p[1] for p in tri) / 3 / h
                t = min(max(cx * 0.35 + cy * 0.65 + rnd.uniform(-0.08, 0.08), 0), 1)
                k = rnd.uniform(0.9, 1.12)
                d.polygon(tri, fill=tuple(min(255, int(v * k)) for v in lerp(c1, c2, t)))
    return img.resize((W, H), Image.LANCZOS)


WALLPAPERS = [
    ("wall_d1.jpg", lambda: waves(*BLUE, [(0.42, 0.05, (60, 70, 150), 70), (0.58, 0.06, (110, 60, 160), 80),
                                          (0.74, 0.05, (150, 70, 170), 90), (0.88, 0.04, (190, 90, 180), 100)], 3)),
    ("wall_d2.jpg", lambda: waves(*TEAL, [(0.42, 0.05, (30, 110, 110), 70), (0.58, 0.06, (30, 90, 120), 80),
                                          (0.74, 0.05, (40, 70, 120), 90), (0.88, 0.04, (60, 60, 120), 100)], 5)),
    ("wall_d3.jpg", lambda: rings(*BLUE, 1)),
    ("wall_d4.jpg", lambda: rings(*TEAL, 7)),
    ("wall_d5.jpg", lambda: facets((22, 36, 84), (92, 42, 118), 2)),
    ("wall_d6.jpg", lambda: facets((14, 70, 66), (18, 26, 46), 4)),
]


def main():
    os.makedirs(OUT, exist_ok=True)
    for name, make in WALLPAPERS:
        path = os.path.join(OUT, name)
        make().save(path, "JPEG", quality=95, subsampling=0, progressive=False, optimize=True)
        print(f"{path}: {os.path.getsize(path)} bytes")


if __name__ == "__main__":
    main()
