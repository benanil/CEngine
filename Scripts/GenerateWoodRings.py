"""Generates the tree ring texture of cut trunks, log ends and the campfire logs:
Assets/Foliage/CosmoTree/WoodRings.png

Run from the repository root: python Scripts/GenerateWoodRings.py
"""
import math

import numpy as np
from PIL import Image

RINGS_OUT = "Assets/Foliage/CosmoTree/WoodRings.png"


def rings_texture(size=256):
    """Top view of a cut trunk: growth rings, a dark pith, a few cracks and a bark rim at radius 0.5."""
    rng = np.random.default_rng(7)
    ys, xs = np.mgrid[0:size, 0:size]
    x = (xs + 0.5) / size - 0.5
    y = (ys + 0.5) / size - 0.5
    r = np.hypot(x, y)
    a = np.arctan2(y, x)

    # the rings are not perfect circles
    warp = 0.012 * np.sin(a * 3 + 0.7) + 0.008 * np.sin(a * 5 + 2.1) + 0.004 * np.sin(a * 9)
    rw = r + warp

    freq = 24.0  # rings per unit of radius
    ring = 0.5 + 0.5 * np.sin(rw * freq * 2 * math.pi)
    # every few rings one is darker, like a wet year
    year = 0.5 + 0.5 * np.sin(rw * freq * 2 * math.pi / 3.7 + 1.0)
    ring = ring * 0.6 + year * 0.4

    light = np.array([0.80, 0.62, 0.40])
    dark = np.array([0.52, 0.34, 0.18])
    img = light[None, None, :] * (1 - ring[..., None]) + dark[None, None, :] * ring[..., None]

    # darker heartwood in the middle and a pith
    heart = np.clip(1.0 - r / 0.22, 0, 1) ** 1.5
    img = img * (1 - 0.25 * heart[..., None])
    pith = np.clip(1.0 - r / 0.018, 0, 1)
    img = img * (1 - 0.55 * pith[..., None])

    # radial cracks
    for angle in (0.5, 2.3, 4.1):
        d = np.abs(np.sin(a - angle)) * r
        crack = np.clip(1.0 - d / 0.004, 0, 1) * np.clip((r - 0.03) / 0.1, 0, 1) * (np.cos(a - angle) > 0)
        img = img * (1 - 0.5 * crack[..., None])

    # fine grain
    grain = rng.normal(0.0, 0.025, (size, size, 1))
    img = img * (1 + grain)

    # bark rim
    bark = np.clip((r - 0.455) / 0.02, 0, 1)
    bark_color = np.array([0.22, 0.15, 0.1])
    img = img * (1 - bark[..., None]) + bark_color[None, None, :] * bark[..., None]
    img = np.clip(img, 0, 1)

    Image.fromarray((img * 255 + 0.5).astype(np.uint8), "RGB").save(RINGS_OUT)
    print("wrote", RINGS_OUT)


if __name__ == "__main__":
    rings_texture()
