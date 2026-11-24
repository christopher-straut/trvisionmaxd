#!/usr/bin/env python3
# Copyright (C) 2026 Christopher Straut
# SPDX-License-Identifier: MIT
"""Generate the backgrounds for the shipped trvisionmaxd themes.

Every asset is procedural (numpy only), so the themes carry no third-party
footage or artwork and can be regenerated or tweaked at will:

    python3 tools/themegen/gen.py            # all assets
    python3 tools/themegen/gen.py nebula     # one asset

Videos are seamless loops: every moving quantity is a periodic function
of the loop phase p in [0, 1), so the last frame flows into the first.
They are written at the panel's own 480x854 portrait size as small H.264
files (the daemon scales anyway, but native size keeps them crisp and
small). Still images are written as background.jpg.

Needs: python3-numpy, python3-pil, ffmpeg (with libx264).
"""

import math
import os
import subprocess
import sys

import numpy as np
from PIL import Image

W, H = 480, 854
FPS = 30
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..",
                    "themes")

# Pixel-center coordinate grids.
YY, XX = np.mgrid[0:H, 0:W].astype(np.float32)
TAU = 2.0 * math.pi


# --------------------------------------------------------------------------
# Building blocks
# --------------------------------------------------------------------------

def spectral_noise(h, w, beta, seed):
    """Tileable fractal noise in [0, 1]: random phases with a 1/f^beta
    spectrum, so the noise wraps seamlessly in both axes."""
    rng = np.random.default_rng(seed)
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.rfftfreq(w)[None, :]
    f = np.sqrt(fx * fx + fy * fy)
    f[0, 0] = 1.0
    amp = f ** (-beta / 2.0)
    amp[0, 0] = 0.0
    phase = rng.uniform(0, TAU, size=amp.shape)
    n = np.fft.irfft2(amp * np.exp(1j * phase), s=(h, w)).astype(np.float32)
    n -= n.min()
    n /= n.max()
    return n


def sample_wrap(field, oy, ox):
    """Bilinear sample of a tileable field over the screen, shifted by a
    sub-pixel (oy, ox) offset (smooth slow drift without stepping)."""
    fh, fw = field.shape
    y = (YY * (fh / H) + oy) % fh
    x = (XX * (fw / W) + ox) % fw
    y0 = np.floor(y).astype(np.int32)
    x0 = np.floor(x).astype(np.int32)
    ty = y - y0
    tx = x - x0
    y0 %= fh          # float % can round up to exactly fh
    x0 %= fw
    y1 = (y0 + 1) % fh
    x1 = (x0 + 1) % fw
    a = field[y0, x0] * (1 - tx) + field[y0, x1] * tx
    b = field[y1, x0] * (1 - tx) + field[y1, x1] * tx
    return a * (1 - ty) + b * ty


def ramp(t, stops):
    """Map t in [0, 1] (array) through color stops [(pos, (r, g, b)), ...]
    -> float RGB array (..., 3) in 0..255."""
    t = np.clip(t, 0.0, 1.0)
    pos = np.array([p for p, _ in stops], dtype=np.float32)
    cols = np.array([c for _, c in stops], dtype=np.float32)
    out = np.empty(t.shape + (3,), dtype=np.float32)
    for ch in range(3):
        out[..., ch] = np.interp(t, pos, cols[:, ch])
    return out


def hexc(s):
    s = s.lstrip("#")
    return tuple(int(s[i:i + 2], 16) for i in (0, 2, 4))


def vgradient(stops):
    """Vertical background gradient, top (0) to bottom (1)."""
    return ramp(YY / (H - 1), stops)


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3 - 2 * t)


def ridge_line(n, seed, octaves=6, rough=0.55):
    """1-D fractal height profile of n samples in [0, 1]."""
    rng = np.random.default_rng(seed)
    x = np.linspace(0, 1, n, dtype=np.float32)
    y = np.zeros(n, dtype=np.float32)
    amp, freq = 1.0, 2.0
    for _ in range(octaves):
        ph = rng.uniform(0, TAU)
        ph2 = rng.uniform(0, TAU)
        y += amp * (np.sin(x * freq * TAU + ph) * 0.6 +
                    np.sin(x * freq * 1.7 * TAU + ph2) * 0.4)
        amp *= rough
        freq *= 2.1
    y -= y.min()
    y /= y.max()
    return y


def stars(n, seed, max_bright=255.0):
    """Star positions / brightness / twinkle rates."""
    rng = np.random.default_rng(seed)
    return dict(
        x=rng.uniform(0, W, n), y=rng.uniform(0, H, n),
        b=rng.power(4, n) * max_bright,           # mostly dim, a few bright
        k=rng.integers(1, 4, n),                  # twinkles per loop
        ph=rng.uniform(0, 1, n))


def draw_stars(img, st, p, twinkle=0.5, ymax=H, dx=0.0, dy=0.0, tint=None):
    x = ((st["x"] + dx) % W).astype(np.int32)
    y = ((st["y"] + dy) % H).astype(np.int32)
    tw = 1.0 - twinkle * 0.5 * (1 + np.sin(TAU * (st["k"] * p + st["ph"])))
    b = st["b"] * tw
    m = y < ymax
    x, y, b = x[m], y[m], b[m]
    tint = np.array(tint if tint else (1.0, 1.0, 1.0), dtype=np.float32)
    np.add.at(img, (y, x), b[:, None] * tint)
    # The brightest get a soft cross so they read as stars, not noise.
    big = b > 160
    for oy, ox in ((0, 1), (0, -1), (1, 0), (-1, 0)):
        yy = np.clip(y[big] + oy, 0, H - 1)
        xx = np.clip(x[big] + ox, 0, W - 1)
        np.add.at(img, (yy, xx), (b[big] * 0.35)[:, None] * tint)


def gauss_kernel(r, sigma):
    a = np.arange(-r, r + 1, dtype=np.float32)
    k = np.exp(-(a[:, None] ** 2 + a[None, :] ** 2) / (2 * sigma * sigma))
    return k


def splat(img, xs, ys, strength, kernel, color):
    """Additive glow: stamp `kernel` (scaled by strength) at each point."""
    r = kernel.shape[0] // 2
    col = np.array(color, dtype=np.float32)
    for x, y, s in zip(xs, ys, strength):
        xi, yi = int(round(x)), int(round(y))
        x0, x1 = max(xi - r, 0), min(xi + r + 1, W)
        y0, y1 = max(yi - r, 0), min(yi + r + 1, H)
        if x0 >= x1 or y0 >= y1:
            continue
        k = kernel[y0 - (yi - r):y1 - (yi - r), x0 - (xi - r):x1 - (xi - r)]
        img[y0:y1, x0:x1] += (k * s)[..., None] * col


def to_u8(img):
    return np.clip(img, 0, 255).astype(np.uint8)


def vignette(strength=0.35):
    d = np.sqrt(((XX - W / 2) / (W / 2)) ** 2 + ((YY - H / 2) / (H / 2)) ** 2)
    return (1.0 - strength * smoothstep(0.6, 1.5, d))[..., None]


# --------------------------------------------------------------------------
# Output
# --------------------------------------------------------------------------

def write_video(name, frame_fn, seconds, crf=27):
    out_dir = os.path.join(ROOT, name)
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "clip.mp4")
    n = int(seconds * FPS)
    cmd = ["ffmpeg", "-loglevel", "error", "-y",
           "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}",
           "-r", str(FPS), "-i", "-",
           "-c:v", "libx264", "-preset", "slow", "-crf", str(crf),
           "-pix_fmt", "yuv420p", "-g", str(FPS * 2),
           "-movflags", "+faststart", "-an", path]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    for i in range(n):
        frame = frame_fn(i / n)
        proc.stdin.write(np.ascontiguousarray(to_u8(frame)).tobytes())
    proc.stdin.close()
    if proc.wait() != 0:
        sys.exit(f"ffmpeg failed for {name}")
    print(f"{name}: {path} ({os.path.getsize(path) / 1024:.0f} KiB, "
          f"{n} frames)")


def write_image(name, img):
    out_dir = os.path.join(ROOT, name)
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "background.jpg")
    Image.fromarray(to_u8(img), "RGB").save(path, quality=92,
                                            optimize=True,
                                            subsampling=0)
    print(f"{name}: {path} ({os.path.getsize(path) / 1024:.0f} KiB)")


# --------------------------------------------------------------------------
# Videos
# --------------------------------------------------------------------------

def gen_nebula():
    """Sci-fi: violet / teal gas clouds drifting past twinkling stars."""
    clouds = spectral_noise(512, 512, 3.2, 11)
    detail = spectral_noise(512, 512, 2.2, 12)
    tint = spectral_noise(256, 256, 3.6, 13)
    st = stars(1400, 14)
    pal = [(0.00, hexc("#03020a")), (0.35, hexc("#120a33")),
           (0.55, hexc("#3b1466")), (0.72, hexc("#a42c8c")),
           (0.86, hexc("#f06aa8")), (1.00, hexc("#ffe6f2"))]
    pal2 = [(0.0, hexc("#020812")), (0.5, hexc("#0b3a5a")),
            (0.8, hexc("#27b3c4")), (1.0, hexc("#d8fbff"))]
    vig = vignette(0.45)

    def frame(p):
        a = TAU * p
        c = sample_wrap(clouds, 60 * math.sin(a), 40 * math.cos(a))
        d = sample_wrap(detail, -35 * math.cos(a), 30 * math.sin(a))
        mix = sample_wrap(tint, 20 * math.sin(a), 20 * math.cos(a))
        dens = np.clip(c * 1.5 - 0.3, 0, 1) ** 1.15 * (0.6 + 0.7 * d)
        img = (ramp(dens, pal) * (1 - mix[..., None]) +
               ramp(dens * 0.9, pal2) * mix[..., None])
        draw_stars(img, st, p, twinkle=0.6,
                   dx=12 * math.sin(a), dy=12 * math.cos(a))
        return img * vig

    write_video("nebula", frame, 12)


def gen_plasma():
    """Trippy: a slow, liquid color field cycling through the spectrum."""
    cx, cy = W / 2, H / 2

    def frame(p):
        a = TAU * p
        x, y = XX, YY
        # Domain-warped sine field: the warp gives the liquid swirls.
        wx = x + 40 * np.sin(y * 0.021 + a) + 25 * np.sin(x * 0.03 - 2 * a)
        wy = y + 40 * np.sin(x * 0.019 - a) + 25 * np.sin(y * 0.027 + a)
        v = (np.sin(wx * 0.022 + a) +
             np.sin(wy * 0.015 - 2 * a) +
             np.sin((wx * 0.012 + wy * 0.017) + a) +
             np.sin(np.hypot(wx - (cx + 160 * math.cos(a)),
                             wy - (cy + 260 * math.sin(2 * a))) * 0.024 - 2 * a))
        t = v * 0.18 + p
        # Cosine palette held to violet / magenta / teal / ink blue.
        img = np.empty((H, W, 3), dtype=np.float32)
        img[..., 0] = 0.42 + 0.38 * np.cos(TAU * (t + 0.00))
        img[..., 1] = 0.22 + 0.22 * np.cos(TAU * (t + 0.45))
        img[..., 2] = 0.55 + 0.35 * np.cos(TAU * (t + 0.15))
        ink = 0.65 + 0.35 * np.cos(TAU * (v * 0.35 + 2 * p))   # dark veins
        return img * ink[..., None] * 230.0

    write_video("plasma", frame, 10, crf=26)


def gen_warp():
    """Sci-fi: flying down a neon tunnel."""
    tex_rings, tex_spokes = 8.0, 20.0

    def frame(p):
        a = TAU * p
        cx = W / 2 + 40 * math.sin(a)
        cy = H * 0.42 + 60 * math.sin(2 * a)
        dx, dy = XX - cx, YY - cy
        r = np.sqrt(dx * dx + dy * dy) + 1.0
        th = np.arctan2(dy, dx)
        z = 90.0 / r                       # depth
        u = th / TAU + 0.05 * math.sin(a)  # around the tunnel
        v = z + 2.0 * p        # along the tunnel: 2 ring periods per loop
        ring = np.exp(-((np.abs((v * tex_rings) % 1.0 - 0.5) - 0.5) / 0.06) ** 2)
        spoke = np.exp(-((np.abs((u * tex_spokes) % 1.0 - 0.5) - 0.5) / 0.05) ** 2)
        glow = np.clip(ring + spoke * 0.8, 0, 1.5)
        fade = smoothstep(8, 160, r) * np.exp(-z * 0.08)   # dark far end
        hue = (z * 0.9 + p) % 1.0
        col = np.empty((H, W, 3), dtype=np.float32)
        # Cyan <-> violet <-> magenta along the tunnel.
        col[..., 0] = 0.55 + 0.45 * np.cos(TAU * (hue + 0.00))
        col[..., 1] = 0.45 + 0.40 * np.cos(TAU * (hue + 0.55))
        col[..., 2] = 0.85 + 0.15 * np.cos(TAU * (hue + 0.30))
        img = col * (glow * fade)[..., None] * 255.0
        # A faint core light at the end of the tunnel.
        img += (np.exp(-(r / 60.0) ** 2) * 70)[..., None] * np.array(
            [0.6, 0.8, 1.0], dtype=np.float32)
        return img

    write_video("warp", frame, 8)


def gen_aurora():
    """Nature: northern lights over a mountain lake."""
    sky = vgradient([(0.0, hexc("#02040c")), (0.55, hexc("#071a2c")),
                     (0.66, hexc("#0d2f3f"))])
    st = stars(900, 21, 220)
    ridge = ridge_line(W, 22)
    horizon = H * 0.66
    mtn_top = horizon - 40 - ridge * 120
    mountain = YY >= mtn_top[None, :]
    rng = np.random.default_rng(23)
    streak_k = rng.uniform(0.02, 0.12, 8).astype(np.float32)
    streak_p = rng.uniform(0, TAU, 8).astype(np.float32)
    streak_n = rng.integers(1, 3, 8)

    def curtain(p, base, amp1, f1, n1, amp2, f2, n2, green, top):
        a = TAU * p
        x = XX[0]
        yc = base + amp1 * np.sin(x * f1 + n1 * a) + amp2 * np.sin(x * f2 - n2 * a)
        rays = np.zeros(W, dtype=np.float32)
        for k, ph, nn in zip(streak_k, streak_p, streak_n):
            rays += np.sin(x * k + ph + nn * a)
        rays = 0.55 + 0.45 * np.tanh(rays * 0.6)
        d = yc[None, :] - YY                       # height above the edge
        up = np.exp(-np.clip(d, 0, None) / 150.0) * (d >= 0)
        down = np.exp(-(np.clip(-d, 0, None) / 10.0) ** 2) * (d < 0)
        inten = (up + down) * rays[None, :]
        h = np.clip(d / 220.0, 0, 1)[..., None]
        col = np.array(green, np.float32) * (1 - h) + np.array(top, np.float32) * h
        return inten[..., None] * col

    def frame(p):
        a = TAU * p
        img = sky.copy()
        draw_stars(img, st, p, twinkle=0.5, ymax=int(horizon))
        img += curtain(p, H * 0.36, 40, 0.010, 1, 25, 0.023, 2,
                       (40, 255, 150), (150, 60, 220)) * 0.85
        img += curtain(p, H * 0.47, 30, 0.014, 2, 18, 0.031, 1,
                       (30, 220, 180), (60, 90, 230)) * 0.55
        # Mountains (silhouette) and the lake mirroring the sky.
        img[mountain] = img[mountain] * 0.08 + np.array([3, 8, 14])
        lake = YY > horizon
        ry = (2 * horizon - YY[lake] +
              3 * np.sin(YY[lake] * 0.35 + 4 * a)).astype(np.int32)
        ry = np.clip(ry, 0, H - 1)
        rx = np.clip((XX[lake] + 2 * np.sin(YY[lake] * 0.2 - 2 * a)).astype(np.int32),
                     0, W - 1)
        refl = img[ry, rx] * 0.45
        img[lake] = refl + np.array([2, 6, 10])
        return img

    write_video("aurora", frame, 12)


def gen_lava():
    """Trippy: a lava lamp of slow, merging blobs."""
    rng = np.random.default_rng(31)
    nb = 7
    bx = rng.uniform(0.25, 0.75, nb) * W
    by = rng.uniform(0.2, 0.8, nb) * H
    ax = rng.uniform(40, 130, nb)
    ay = rng.uniform(150, 320, nb)
    nx = rng.integers(1, 3, nb)
    ny = rng.integers(1, 3, nb)
    px = rng.uniform(0, TAU, nb)
    py = rng.uniform(0, TAU, nb)
    rad = rng.uniform(55, 95, nb)
    bg = vgradient([(0.0, hexc("#14051f")), (1.0, hexc("#3a0b2e"))])
    pal = [(0.0, hexc("#3a0b2e")), (0.25, hexc("#a3122b")),
           (0.55, hexc("#ef5a1f")), (0.8, hexc("#ffb02e")),
           (1.0, hexc("#fff1b8"))]

    def frame(p):
        a = TAU * p
        f = np.zeros((H, W), dtype=np.float32)
        for i in range(nb):
            cx = bx[i] + ax[i] * math.sin(nx[i] * a + px[i])
            cy = by[i] + ay[i] * math.sin(ny[i] * a + py[i])
            f += rad[i] ** 2 / ((XX - cx) ** 2 + (YY - cy) ** 2 + 400.0)
        inside = smoothstep(0.85, 1.15, f)
        shade = np.clip((f - 1.0) / 3.0, 0, 1)
        blob = ramp(0.25 + 0.75 * shade, pal)
        glow = smoothstep(0.3, 1.0, f)[..., None] * 0.35
        img = bg * (1 - glow) + ramp(np.full_like(f, 0.3), pal) * glow
        img = img * (1 - inside[..., None]) + blob * inside[..., None]
        return img * vignette(0.4)

    write_video("lava", frame, 12, crf=26)


def gen_fireflies():
    """Nature: fireflies drifting through a forest at dusk."""
    sky = vgradient([(0.0, hexc("#0a1030")), (0.45, hexc("#2b2a5e")),
                     (0.62, hexc("#8a4f6e")), (0.70, hexc("#e0915e"))])
    img0 = sky.copy()
    rng = np.random.default_rng(41)
    layers = [(0.64, hexc("#3b2c4f"), 0.55), (0.70, hexc("#231a33"), 0.75),
              (0.78, hexc("#120d1c"), 1.0)]
    for li, (base, col, scale) in enumerate(layers):
        top = np.full(W, H, dtype=np.float32)
        x = 0.0
        while x < W + 40:
            w = rng.uniform(26, 48) * scale
            h = rng.uniform(140, 300) * scale
            xs = np.arange(int(x - w), int(x + w) + 1)
            xs = xs[(xs >= 0) & (xs < W)]
            # A spruce: a tall jagged triangle.
            prof = (H * base - h) + h * np.abs(xs - x) / w
            prof += 6 * np.abs(np.sin((xs - x) * 0.9)) * scale
            top[xs] = np.minimum(top[xs], prof)
            x += rng.uniform(18, 40) * scale
        ground = H * base + 30 * scale
        top = np.minimum(top, ground)
        mask = YY >= top[None, :]
        img0[mask] = np.array(col, np.float32)
    n = 70
    fx = rng.uniform(0, W, n)
    fy = rng.uniform(H * 0.45, H * 0.97, n)
    ax = rng.uniform(10, 45, n)
    ay = rng.uniform(8, 30, n)
    kx = rng.integers(1, 3, n)
    ky = rng.integers(1, 3, n)
    pxp = rng.uniform(0, TAU, n)
    pyp = rng.uniform(0, TAU, n)
    kb = rng.integers(1, 4, n)
    pb = rng.uniform(0, 1, n)
    kern = gauss_kernel(14, 4.5)

    def frame(p):
        a = TAU * p
        img = img0.copy()
        xs = fx + ax * np.sin(kx * a + pxp)
        ys = fy + ay * np.sin(ky * a + pyp)
        blink = np.clip(np.sin(TAU * (kb * p + pb)), 0, 1) ** 3
        splat(img, xs, ys, blink * 1.1, kern, (210, 255, 110))
        splat(img, xs, ys, blink * 0.6, gauss_kernel(2, 0.8), (255, 255, 230))
        return img

    write_video("fireflies", frame, 10)


# --------------------------------------------------------------------------
# Still images
# --------------------------------------------------------------------------

def gen_synthwave():
    """Retro sci-fi: a striped sun setting over a neon grid."""
    horizon = H * 0.56
    img = vgradient([(0.0, hexc("#0b0221")), (0.35, hexc("#2a0845")),
                     (0.56, hexc("#ff2e88"))])
    st = stars(500, 51, 200)
    draw_stars(img, st, 0.0, twinkle=0.0, ymax=int(horizon * 0.6))
    # Sun with stripes cut through its lower half.
    cx, cy, rs = W / 2, horizon - 115, 120
    d = np.hypot(XX - cx, YY - cy)
    sun = smoothstep(rs + 1.5, rs - 1.5, d)
    band = (YY - (cy - 10)) / (rs + 10)
    stripes = np.where((band > 0) & (((YY - cy) * (0.12 + band * 0.25)) % 6 < 1.5 + band * 3.5), 0, 1)
    sun *= stripes
    sun_col = ramp((YY - (cy - rs)) / (2 * rs), [(0.0, hexc("#ffe75a")),
                                                 (1.0, hexc("#ff3d8b"))])
    glow = np.exp(-np.clip(d - rs, 0, None) / 60.0)[..., None] * 0.35
    img = img * (1 - sun[..., None]) + sun_col * sun[..., None]
    img += glow * np.array([255, 60, 140], np.float32) * (YY < horizon)[..., None]
    # Mountains with a neon rim.
    ridge = ridge_line(W, 52, octaves=5, rough=0.5)
    mt = horizon - 15 - ridge * 90
    m = (YY >= mt[None, :]) & (YY < horizon)
    img[m] = np.array([24, 6, 48], np.float32)
    rim = np.abs(YY - mt[None, :]) < 1.6
    img[rim & (YY < horizon)] = np.array([0, 230, 255], np.float32)
    # Grid floor in perspective. A ground line at distance k sits at screen
    # row horizon + F/k; ground column j at x = W/2 + j*G/k. Each pixel's
    # distance (in screen px) to the nearest line gives a crisp 1-2 px line,
    # and lines fade out where they crowd closer than a few pixels.
    floor = YY >= horizon
    F, G = 300.0, 70.0
    zz = np.maximum(YY - horizon, 0.5)
    depth = F / zz
    k = np.maximum(np.round(depth), 1.0)
    hdist = np.abs(YY - (horizon + F / k))
    hspace = F / k - F / (k + 1)
    hline = smoothstep(1.3, 0.3, hdist) * smoothstep(2.0, 6.0, hspace)
    j = np.round((XX - W / 2) * depth / G)
    vdist = np.abs(XX - (W / 2 + j * G / depth))
    vline = smoothstep(1.3, 0.3, vdist) * smoothstep(2.0, 6.0, G / depth)
    lines = np.maximum(hline, vline)
    fade = smoothstep(0, 40, zz)          # dissolve into the horizon glow
    flo = np.array([20, 0, 40], np.float32) + (
        lines * fade)[..., None] * np.array([255, 40, 200], np.float32)
    flo += np.exp(-zz / 25.0)[..., None] * np.array([255, 60, 160], np.float32) * 0.7
    img[floor] = flo[floor]
    write_image("synthwave", img * vignette(0.3))


def gen_ridges():
    """Nature: layered mountain ridges fading into an evening haze."""
    img = vgradient([(0.0, hexc("#1d2a55")), (0.30, hexc("#6d5a96")),
                     (0.48, hexc("#e98a7a")), (0.58, hexc("#ffc98f"))])
    d = np.hypot(XX - W * 0.66, YY - H * 0.47)
    img = img * (1 - smoothstep(30, 26, d)[..., None]) + \
        smoothstep(30, 26, d)[..., None] * np.array([255, 236, 200], np.float32)
    img += np.exp(-d / 70.0)[..., None] * np.array([255, 190, 140], np.float32) * 0.6
    layers = [hexc("#c78aa0"), hexc("#a26f97"), hexc("#7a568a"),
              hexc("#53427a"), hexc("#332f63"), hexc("#1a1a3e")]
    n = len(layers)
    for i, col in enumerate(layers):
        t = i / (n - 1)
        prof = ridge_line(W, 60 + i, octaves=7, rough=0.52)
        base = H * (0.52 + 0.075 * i)
        top = base - prof * (50 + 110 * t)
        col = np.array(col, np.float32)
        img[YY >= top[None, :]] = col
        # Mist pooling in the valley below the next ridge.
        if i < n - 1:
            mist = np.exp(-np.clip(YY - top[None, :], 0, None) / 60.0) * 0.22
            img = img * (1 - mist[..., None]) + \
                np.array(hexc("#f3c4b4"), np.float32) * mist[..., None]
    write_image("ridges", img * vignette(0.25))


ASSETS = {
    "nebula": gen_nebula, "plasma": gen_plasma, "warp": gen_warp,
    "aurora": gen_aurora, "lava": gen_lava, "fireflies": gen_fireflies,
    "synthwave": gen_synthwave, "ridges": gen_ridges,
}

if __name__ == "__main__":
    names = sys.argv[1:] or list(ASSETS)
    for name in names:
        if name not in ASSETS:
            sys.exit(f"unknown asset {name!r}; choose from {', '.join(ASSETS)}")
        ASSETS[name]()
