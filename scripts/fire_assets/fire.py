# Own fire animation: 16x16, 8 looping frames, stacked vertically (16x128).
# Three flame tongues that sway and flicker on an 8-frame loop, plus a
# scrolling noise for flicker inside them.
import math, sys
import numpy as np
from PIL import Image

OUT = sys.argv[1]
W = H = 16
FRAMES = 8
TAU = 2 * math.pi
rng = np.random.default_rng(11)
grid = rng.random((8, 8))

def noise(x, y):  # tileable value noise, period 16 in x and y
    gx, gy = x / 2.0, y / 2.0
    x0, y0 = int(math.floor(gx)) % 8, int(math.floor(gy)) % 8
    x1, y1 = (x0 + 1) % 8, (y0 + 1) % 8
    fx, fy = gx - math.floor(gx), gy - math.floor(gy)
    fx, fy = fx * fx * (3 - 2 * fx), fy * fy * (3 - 2 * fy)
    a = grid[y0, x0] + (grid[y0, x1] - grid[y0, x0]) * fx
    b = grid[y1, x0] + (grid[y1, x1] - grid[y1, x0]) * fx
    return a + (b - a) * fy

# (centre x, height, half width at the base, phase)
TONGUES = [(4.5, 10.5, 3.6, 0.0), (8.0, 15.0, 4.2, 0.35), (11.6, 11.5, 3.4, 0.7)]
PAL = [(0, 0, 0, 0), (120, 24, 6, 255), (196, 52, 10, 255), (236, 104, 20, 255),
       (252, 162, 34, 255), (255, 214, 72, 255), (255, 246, 176, 255)]
THRESH = [0.05, 0.22, 0.40, 0.56, 0.72, 0.88]

def heat_at(x, up, t):
    best = 0.0
    for cx, h, w, ph in TONGUES:
        a = TAU * (t / FRAMES + ph)
        hh = h * (0.86 + 0.14 * math.sin(2 * a))      # flicker in height
        if up >= hh:
            continue
        f = up / hh                                    # 0 base .. 1 tip
        lean = 1.1 * math.sin(a + up * 0.45) * f       # sway, more at the tip
        half = w * (1.0 - f) ** 0.8 + 0.35             # taper to a point
        d = abs(x + 0.5 - (cx + lean)) / half
        if d >= 1.0:
            continue
        best = max(best, (1.0 - f) ** 0.7 * (1.0 - d * d))
    return best

frames = []
for t in range(FRAMES):
    img = Image.new("RGBA", (W, H))
    px = img.load()
    for y in range(H):
        up = H - 1 - y
        for x in range(W):
            h = heat_at(x, up, t)
            if h <= 0.0:
                continue
            h += 0.22 * (noise(x, up - 2 * t) - 0.5)   # rising flicker
            level = sum(h > th for th in THRESH)
            if level:
                px[x, y] = PAL[level]
    frames.append(img)

# Sparks drifting up above the tongues.
for t, img in enumerate(frames):
    px = img.load()
    for sx, phase in [(3, 0), (12, 3), (7, 6)]:
        y = 4 - ((phase + t) % 8) // 2 * 1 - ((phase + t) % 8 > 5)
        x = sx + (1 if (t + phase) % 4 < 2 else 0)
        if 0 <= y < H and px[x, y][3] == 0 and (t + phase) % 8 < 6:
            px[x, y] = PAL[3] if (t + phase) % 2 else PAL[2]

sheet = Image.new("RGBA", (W, H * FRAMES))
for i, f in enumerate(frames):
    sheet.paste(f, (0, H * i))
sheet.save(OUT)
