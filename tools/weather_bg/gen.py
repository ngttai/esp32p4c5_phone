#!/usr/bin/env python3
"""Background loops of the Weather app: 14 drawn skies (7 kinds x day / night, sky only) as raw MJPEG.

    python gen.py OUT_DIR [name ...]        (needs numpy, Pillow and ffmpeg)

Each clip is W x H (the app area below the status bar), FPS frames a second, N frames, and loops without a
seam: everything that moves is periodic over N frames (drifting layers cross-fade from one turn to the
next). The lower part is darker so white text stays readable. Copy OUT_DIR/*.mjpeg to /appdata/weather/ on
the card; the names match weather_video_prompts.md, so a clip made another way can replace one.
"""
import math
import os
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

W, H = 480, 760
FPS = 8
N = 64                  # 8 s
QUALITY = 5             # ffmpeg -q:v (2 best .. 31 worst)
TOP_MAX = 0.45          # mean brightness of the top 260 rows, 0..1 (white text over it)


def hexrgb(h):
    return np.array([(h >> 16) & 255, (h >> 8) & 255, h & 255], np.float32) / 255.0


def gradient(top, bottom):
    t = np.linspace(0.0, 1.0, H, dtype=np.float32)[:, None, None]
    return np.broadcast_to(hexrgb(top) * (1 - t) + hexrgb(bottom) * t, (H, W, 3)).copy()


def periodic_noise(h, w, beta, seed):
    """Smooth noise that wraps around in both directions (filtered in the frequency domain), 0..1"""
    rng = np.random.default_rng(seed)
    f = np.fft.fft2(rng.standard_normal((h, w)))
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.fftfreq(w)[None, :]
    r = np.sqrt(fx * fx + fy * fy)
    r[0, 0] = 1.0
    n = np.real(np.fft.ifft2(f / r ** beta))
    n -= n.min()
    return (n / n.max()).astype(np.float32)


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3 - 2 * t)


def over(img, color, alpha):
    """Paint color over img with an alpha map (H x W)"""
    a = alpha[..., None]
    return img * (1 - a) + np.asarray(color, np.float32) * a


class Clouds:
    """Cloud alpha that drifts sideways and slowly changes shape, the same again after N frames.

    Smooth noise made in the frequency domain; each wave turns a whole number of times a loop: about
    speed * N / W turns per width cycle (the drift), give or take one (the change of shape)."""

    def __init__(self, seed, cover, softness, top, bottom, speed, scale=1.0, fade=0.12):
        rng = np.random.default_rng(seed)
        self.h, self.w = int(H / (2 * scale)), int(W / (2 * scale))
        spec = np.fft.fft2(rng.standard_normal((self.h, self.w)))
        fy = np.fft.fftfreq(self.h)[:, None] * self.h / H        # cycles a pixel of the screen
        fx = np.fft.fftfreq(self.w)[None, :] * self.w / W
        r = np.sqrt(fx * fx + fy * fy)
        r[0, 0] = 1.0
        self.spec = spec / r ** 1.8
        self.spec[0, 0] = 0
        kx = np.fft.fftfreq(self.w)[None, :] * self.w           # cycles across the screen width
        turns = np.round(speed * N * kx / W) + rng.integers(-1, 2, (self.h, self.w))
        self.turns = turns.astype(np.float32)
        n0 = self._noise(0)
        self.scale = n0.std()
        self.edge = np.quantile(n0 / self.scale, 1.0 - cover)
        self.soft = softness * 2.5
        y = np.linspace(0, 1, H, dtype=np.float32)[:, None]
        self.band = smoothstep(top - fade, top + fade, y) * (1 - smoothstep(bottom - 2 * fade, bottom, y))
        self.t = None

    def _noise(self, t):
        return np.real(np.fft.ifft2(self.spec * np.exp(-2j * math.pi * self.turns * t / N))).astype(np.float32)

    def at(self, t):
        if self.t != t:
            n = self._noise(t) / self.scale
            n = np.asarray(Image.fromarray(n, "F").resize((W, H), Image.BICUBIC), np.float32)
            a = smoothstep(self.edge - self.soft, self.edge + self.soft, n)     # edges after the scaling: smooth
            self.a = a * self.band
            self.t = t
        return self.a

    def rim(self, t, depth=14):
        """Where light falls: the upper part of each cloud"""
        a = self.at(t)
        below = a.copy()                        # above the screen: as if the cloud went on
        below[depth:] = a[:-depth]
        return np.clip(a - 0.8 * below, 0, 1)


def cloud_layer(seed, cover, softness, top, bottom, speed, scale=1.0, fade=0.12):
    return Clouds(seed, cover, softness, top, bottom, speed, scale, fade)


def paint_clouds(img, clouds, t, dark, light, opa=1.0):
    """Clouds with a shaded body and lit tops"""
    img = over(img, dark, clouds.at(t) * opa)
    return over(img, light, clouds.rim(t) * opa * 0.8)


def dim_lower(img, amount):
    """Darker towards the bottom (white text on the cards)"""
    y = np.linspace(0, 1, H, dtype=np.float32)[:, None, None]
    return img * (1 - amount * smoothstep(0.15, 1.0, y))


def glow(cx, cy, radius, power=2.0):
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2) / radius
    return np.clip(1 - d, 0, 1) ** power


def disc(cx, cy, r, soft=1.5):
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
    return np.clip((r - d) / soft + 0.5, 0, 1)


class Stars:
    def __init__(self, seed, count, top=0.0, bottom=0.6):
        rng = np.random.default_rng(seed)
        self.x = rng.integers(0, W, count)
        self.y = (rng.random(count) ** 1.6 * (bottom - top) * H + top * H).astype(int)
        self.base = rng.uniform(0.25, 0.8, count)
        self.amp = rng.uniform(0.1, 0.4, count)
        self.k = rng.integers(1, 4, count)          # twinkles per loop
        self.ph = rng.uniform(0, 2 * math.pi, count)
        self.big = rng.random(count) < 0.12

    def alpha(self, t):
        a = np.zeros((H, W), np.float32)
        b = np.clip(self.base + self.amp * np.sin(2 * math.pi * self.k * t / N + self.ph), 0, 1)
        a[self.y, self.x] = b
        big = self.big
        for dy, dx in ((0, 1), (1, 0), (0, -1), (-1, 0)):
            a[np.clip(self.y[big] + dy, 0, H - 1), np.clip(self.x[big] + dx, 0, W - 1)] = b[big] * 0.5
        return a


class Rain:
    """Slanted streaks; each drop falls a whole number of screen heights in one loop"""

    def __init__(self, seed, count, heavy=False):
        rng = np.random.default_rng(seed)
        self.count = count
        self.x0 = rng.uniform(-80, W + 40, count)
        self.y0 = rng.uniform(0, H, count)
        self.turns = rng.integers(5 if heavy else 4, 9 if heavy else 7, count)   # screen heights a loop
        self.depth = rng.uniform(0.3, 1.0, count)
        self.slant = 0.22 if heavy else 0.14

    def layer(self, t):
        img = Image.new("L", (W, H), 0)
        d = ImageDraw.Draw(img)
        span = H + 60
        for i in range(self.count):
            v = self.turns[i] * span / N                 # pixels a frame
            y = (self.y0[i] + v * t) % span - 30
            x = self.x0[i] + y * self.slant
            ln = v * 0.9 * self.depth[i]
            d.line([(float(x), float(y)), (float(x - ln * self.slant), float(y - ln))], fill=int(60 + 120 * self.depth[i]),
                   width=1 if self.depth[i] < 0.75 else 2)
        return np.asarray(img, np.float32) / 255.0


class Snow:
    def __init__(self, seed, count):
        rng = np.random.default_rng(seed)
        self.count = count
        self.x0 = rng.uniform(0, W, count)
        self.y0 = rng.uniform(0, H, count)
        self.depth = rng.uniform(0.25, 1.0, count)
        self.turns = np.where(self.depth > 0.6, 2, 1)     # screen heights a loop: near flakes fall faster
        self.sway = rng.uniform(6, 22, count)
        self.k = rng.integers(1, 3, count)
        self.ph = rng.uniform(0, 2 * math.pi, count)

    def layer(self, t):
        img = Image.new("L", (W * 2, H * 2), 0)          # drawn at twice the size for round edges
        d = ImageDraw.Draw(img)
        span = H + 20
        for i in range(self.count):
            y = (self.y0[i] + self.turns[i] * span * t / N) % span - 10
            x = (self.x0[i] + self.sway[i] * math.sin(2 * math.pi * self.k[i] * t / N + self.ph[i])) % W
            r = (1.0 + 3.2 * self.depth[i] ** 2) * 2
            d.ellipse([float(2 * x - r), float(2 * y - r), float(2 * x + r), float(2 * y + r)], fill=int(110 + 145 * self.depth[i]))
        img = img.resize((W, H), Image.BILINEAR).filter(ImageFilter.GaussianBlur(0.6))
        return np.asarray(img, np.float32) / 255.0


def lightning_path(seed, x0, y0, length):
    rng = np.random.default_rng(seed)
    pts = [(x0, y0)]
    x, y = x0, y0
    while y < y0 + length:
        x += rng.uniform(-28, 28)
        y += rng.uniform(14, 30)
        pts.append((x, y))
    return pts


def bolt_layer(pts):
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)
    d.line([(float(x), float(y)) for x, y in pts], fill=255, width=3)
    g = img.filter(ImageFilter.GaussianBlur(6))
    return np.maximum(np.asarray(img, np.float32), np.asarray(g, np.float32) * 2.5).clip(0, 255) / 255.0


# ---- scenes: each returns a function frame(t) -> H x W x 3 float 0..1 ----

def scene_clear(day):
    if day:
        sky = gradient(0x2F6DC0, 0x7DB2E4)
        sun = glow(W * 0.78, H * 0.08, 260, 2.2)
        high = cloud_layer(11, 0.22, 0.18, 0.02, 0.35, 0.35, 2.0)

        def frame(t):
            pulse = 0.92 + 0.08 * math.sin(2 * math.pi * t / N)
            img = sky + np.array([1.0, 0.9, 0.6], np.float32) * (sun * 0.55 * pulse)[..., None]
            img = over(img, (1, 1, 1), high.at(t) * 0.25)
            return dim_lower(img, 0.35)
        return frame
    sky = gradient(0x081230, 0x1B2B52)
    stars = Stars(21, 420)
    halo = glow(W * 0.76, H * 0.1, 170, 2.5)

    def frame(t):
        img = sky + np.array([0.5, 0.6, 0.85], np.float32) * (halo * 0.3)[..., None]
        img = over(img, (1, 1, 1), stars.alpha(t))
        return dim_lower(img, 0.3)
    return frame


def scene_partly(day):
    if day:
        sky = gradient(0x3473C2, 0x86B8E6)
        sun = glow(W * 0.74, H * 0.09, 230, 2.2)
        far = cloud_layer(31, 0.32, 0.12, 0.0, 0.62, 0.45, 1.6)
        near = cloud_layer(32, 0.28, 0.08, 0.0, 0.7, 0.9, 1.0)

        def frame(t):
            img = sky + np.array([1.0, 0.9, 0.6], np.float32) * (sun * 0.45)[..., None]
            img = paint_clouds(img, far, t, (0.80, 0.85, 0.92), (0.97, 0.98, 1.0), 0.7)
            img = paint_clouds(img, near, t, (0.78, 0.82, 0.88), (1, 1, 1), 0.95)
            return dim_lower(img, 0.38)
        return frame
    sky = gradient(0x0A1533, 0x1F2F56)
    stars = Stars(41, 300)
    halo = glow(W * 0.7, H * 0.11, 200, 2.2)
    far = cloud_layer(42, 0.32, 0.12, 0.0, 0.62, 0.5, 1.6)

    def frame(t):
        img = sky + np.array([0.5, 0.6, 0.85], np.float32) * (halo * 0.35)[..., None]
        img = over(img, (1, 1, 1), stars.alpha(t))
        img = paint_clouds(img, far, t, (0.20, 0.24, 0.36), (0.50, 0.55, 0.68), 0.9)
        return dim_lower(img, 0.3)
    return frame


def scene_cloudy(day):
    top, bottom = (0x67798D, 0x95A3B2) if day else (0x161D2B, 0x283142)
    sky = gradient(top, bottom)
    layers = [cloud_layer(51, 0.55, 0.2, 0.0, 0.9, 0.35, 1.8),
              cloud_layer(52, 0.5, 0.15, 0.0, 0.8, 0.7, 1.2),
              cloud_layer(53, 0.45, 0.12, 0.0, 0.7, 1.1, 0.9)]
    if day:
        shades = [((0.55, 0.60, 0.67), (0.70, 0.74, 0.79)), ((0.64, 0.68, 0.74), (0.82, 0.85, 0.89)),
                  ((0.72, 0.76, 0.81), (0.93, 0.94, 0.96))]
    else:
        shades = [((0.10, 0.13, 0.18), (0.17, 0.20, 0.27)), ((0.15, 0.18, 0.24), (0.24, 0.28, 0.36)),
                  ((0.19, 0.22, 0.29), (0.32, 0.36, 0.45))]

    def frame(t):
        img = sky
        for layer, (dark, light) in zip(layers, shades):
            img = paint_clouds(img, layer, t, dark, light, 0.9)
        return dim_lower(img, 0.4 if day else 0.25)
    return frame


def scene_fog(day):
    top, bottom = (0x8E98A2, 0xB9C0C6) if day else (0x161C24, 0x262E37)
    sky = gradient(top, bottom)
    mists = [cloud_layer(63, 0.6, 0.3, 0.0, 1.3, 0.4, 1.6, 0.3),
             cloud_layer(64, 0.55, 0.3, 0.15, 1.3, 0.7, 1.2, 0.3),
             cloud_layer(65, 0.5, 0.3, 0.3, 1.3, 1.0, 0.9, 0.3)]
    mist_color = (0.86, 0.88, 0.9) if day else (0.42, 0.46, 0.5)

    def frame(t):
        img = sky
        for mist, opa in zip(mists, (0.45, 0.5, 0.55)):
            img = over(img, mist_color, mist.at(t) * opa)
        return dim_lower(img, 0.45 if day else 0.25)
    return frame


def scene_rain(day, storm=False):
    if storm:
        top, bottom = (0x2B323E, 0x464E5C) if day else (0x080C14, 0x171D2B)
    else:
        top, bottom = (0x4A5867, 0x73808E) if day else (0x101824, 0x202A38)
    sky = gradient(top, bottom)
    layers = [cloud_layer(71, 0.62, 0.18, 0.0, 0.75, 0.5 if not storm else 0.9, 1.4),
              cloud_layer(72, 0.52, 0.12, 0.0, 0.62, 1.0 if not storm else 1.8, 1.0)]
    shades = ([((0.30, 0.34, 0.40), (0.48, 0.52, 0.58)), ((0.38, 0.42, 0.48), (0.58, 0.62, 0.68))] if day else
              [((0.07, 0.09, 0.13), (0.15, 0.18, 0.24)), ((0.11, 0.14, 0.19), (0.21, 0.25, 0.32))])
    if storm:
        shades = [tuple(tuple(c * 0.7 for c in col) for col in s) for s in shades]
    rain = Rain(73, 260 if storm else 170, storm)
    drop = (0.80, 0.85, 0.92) if day else (0.55, 0.65, 0.80)
    flashes = {}
    if storm:
        path = bolt_layer(lightning_path(74, W * 0.32, H * 0.05, H * 0.38))
        path2 = bolt_layer(lightning_path(75, W * 0.7, H * 0.02, H * 0.3))
        # frame -> (sky flash strength, bolt alpha)
        flashes = {28: (0.55, path), 29: (0.3, path), 31: (0.4, path), 32: (0.15, None),
                   70: (0.45, path2), 71: (0.2, None)}

    def frame(t):
        img = sky
        for layer, (dark, light) in zip(layers, shades):
            img = paint_clouds(img, layer, t, dark, light, 0.92)
        if t in flashes:
            k, bolt = flashes[t]
            y = np.linspace(1, 0.3, H, dtype=np.float32)[:, None, None]
            img = img + np.array([0.75, 0.8, 1.0], np.float32) * k * y
            if bolt is not None:
                img = over(img, (0.95, 0.95, 1.0), bolt)
        img = over(img, drop, rain.layer(t) * 0.55)
        return dim_lower(img, 0.35 if day else 0.2)
    return frame


def scene_snow(day):
    top, bottom = (0x8AA0B6, 0xC4D0DC) if day else (0x111C30, 0x22314A)
    sky = gradient(top, bottom)
    far = cloud_layer(82, 0.55, 0.2, 0.0, 0.7, 0.4, 1.6)
    snow_far = Snow(83, 160)
    snow_near = Snow(84, 70)
    cloud_col = (0.85, 0.88, 0.92) if day else (0.22, 0.28, 0.38)

    def frame(t):
        img = paint_clouds(sky, far, t, cloud_col, np.minimum(np.array(cloud_col) * 1.15, 1), 0.6)
        img = over(img, (1, 1, 1), snow_far.layer(t) * 0.55)
        img = over(img, (1, 1, 1), snow_near.layer(t) * 0.9)
        return dim_lower(img, 0.4 if day else 0.2)
    return frame


SCENES = {
    "clear": scene_clear,
    "partly": scene_partly,
    "cloudy": scene_cloudy,
    "fog": scene_fog,
    "rain": lambda day: scene_rain(day),
    "storm": lambda day: scene_rain(day, True),
    "snow": scene_snow,
}


def render(name, out_dir):
    kind, _, when = name.partition("_")
    frame = SCENES[kind](when == "day")
    path = os.path.join(out_dir, name + ".mjpeg")
    ff = subprocess.Popen(["ffmpeg", "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}",
                           "-r", str(FPS), "-i", "-", "-c:v", "mjpeg", "-q:v", str(QUALITY), "-pix_fmt", "yuvj420p",
                           "-f", "mjpeg", path], stdin=subprocess.PIPE)
    # white text must stay readable: the upper part (place, temperature) is held to TOP_MAX on average,
    # with one factor for the whole clip so that the loop stays seamless
    first = np.clip(frame(0), 0, 1)
    top = float((first[:260] @ np.array([0.299, 0.587, 0.114], np.float32)).mean())
    k = min(1.0, TOP_MAX / top)
    for t in range(N):
        img = np.clip(frame(t) * k, 0, 1)
        ff.stdin.write((img * 255 + 0.5).astype(np.uint8).tobytes())
    ff.stdin.close()
    if ff.wait() != 0:
        raise SystemExit(f"ffmpeg failed for {name}")
    print(f"{path}: {os.path.getsize(path) // 1024} KB, top {top:.2f} x {k:.2f}")


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    out_dir = sys.argv[1]
    os.makedirs(out_dir, exist_ok=True)
    names = sys.argv[2:] or [f"{k}_{w}" for k in SCENES for w in ("day", "night")]
    for name in names:
        render(name, out_dir)


if __name__ == "__main__":
    main()
