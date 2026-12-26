"""Terrain layers of the ore deposits: Assets/Textures/Terrain/ore_<name>_{diff,nor_dx,arm,disp}_1k.png.
Tileable rock made from the granite of the mountain layer (rock062), darkened like a mine wall, with seams and lumps of
the ore. Deterministic. The engine bakes them into the terrain texture arrays on the next desktop start."""
import os
import numpy as np
from PIL import Image

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "Assets", "Textures", "Terrain")
SIZE = 1024

# rock tint, ore colors (dark, light), ore roughness, ore metalness, share of the surface, seed
ORES = {
    "coal":   ((0.62, 0.60, 0.60), (10, 10, 12),     (46, 46, 52),     0.30, 0.0,  0.34, 11),
    "copper": ((0.72, 0.64, 0.56), (150, 70, 30),    (232, 142, 78),   0.34, 0.85, 0.24, 23),
    "tin":    ((0.74, 0.70, 0.64), (158, 156, 148),  (232, 230, 220),  0.28, 0.85, 0.22, 37),
    "iron":   ((0.66, 0.54, 0.48), (92, 34, 20),     (170, 82, 46),    0.45, 0.65, 0.30, 53),
}


def value_noise(rng, cells):
    """tileable value noise, 0..1"""
    grid = rng.random((cells, cells))
    t = np.arange(SIZE) * cells / SIZE
    i = t.astype(int)
    f = t - i
    f = f * f * (3.0 - 2.0 * f)
    a, b = i % cells, (i + 1) % cells
    top = grid[a][:, a] * (1 - f) + grid[a][:, b] * f
    bottom = grid[b][:, a] * (1 - f) + grid[b][:, b] * f
    return top * (1 - f[:, None]) + bottom * f[:, None]


def fbm(rng, cells, octaves):
    total, weight, norm = 0.0, 1.0, 0.0
    for o in range(octaves):
        total = total + value_noise(rng, cells << o) * weight
        norm += weight
        weight *= 0.55
    return total / norm


def smooth(x, lo, hi):
    t = np.clip((x - lo) / (hi - lo), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def load(name, mode):
    path = os.path.join(ROOT, name)
    return np.asarray(Image.open(path).convert(mode).resize((SIZE, SIZE), Image.LANCZOS), dtype=np.float32)


def save(name, array):
    Image.fromarray(np.clip(array + 0.5, 0, 255).astype(np.uint8)).save(os.path.join(ROOT, name), optimize=True)


def main():
    diffuse = load("rock062_diff_1k.png", "RGB")
    normal = load("rock062_nor_dx_1k.png", "RGB")
    arm = load("rock062_arm_1k.png", "RGB")
    height = load("Rock062_1K-PNG_Displacement.png", "L") / 255.0

    for name, (tint, dark, light, rough, metal, share, seed) in ORES.items():
        rng = np.random.default_rng(seed)
        # seams along the folds of a warped noise, and scattered lumps
        seams = 1.0 - np.abs(fbm(rng, 4, 4) * 2.0 - 1.0)
        lumps = fbm(rng, 14, 3)
        field = np.maximum(smooth(seams, 0.80, 0.97), smooth(lumps, 0.56, 0.72))
        field += (fbm(rng, 64, 2) - 0.5) * 0.5
        cut = np.quantile(field, 1.0 - share)
        mask = smooth(field, cut - 0.06, cut + 0.06)

        facet = smooth(fbm(rng, 48, 3), 0.3, 0.7)
        ore_color = np.array(dark, np.float32) + facet[..., None] * (np.array(light, np.float32) - dark)
        rock = diffuse * np.array(tint, np.float32)
        save("ore_%s_diff_1k.png" % name, rock * (1 - mask[..., None]) + ore_color * mask[..., None])

        h = np.clip(height * 0.75 + mask * (0.18 + 0.1 * facet), 0.0, 1.0)
        save("ore_%s_disp_1k.png" % name, h * 255.0)

        # the lumps stand out of the rock: their slopes are added to the rock's normal (DirectX, green along +v)
        bump = mask * (0.6 + 0.4 * facet)
        dx = (np.roll(bump, -1, 1) - np.roll(bump, 1, 1)) * 6.0
        dy = (np.roll(bump, -1, 0) - np.roll(bump, 1, 0)) * 6.0
        n = normal / 127.5 - 1.0
        n[..., 0] -= dx
        n[..., 1] -= dy
        n /= np.linalg.norm(n, axis=2, keepdims=True)
        save("ore_%s_nor_dx_1k.png" % name, (n + 1.0) * 127.5)

        out = arm.copy()
        out[..., 1] = arm[..., 1] * (1 - mask) + rough * 255.0 * mask
        out[..., 2] = metal * 255.0 * mask
        save("ore_%s_arm_1k.png" % name, out)
        print(name, "ore share %.2f" % mask.mean())


if __name__ == "__main__":
    main()
