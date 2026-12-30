"""Terrain layer of hoed ground: Assets/Textures/Terrain/tilled_soil_{diff,nor_dx,arm,disp}_1k.png.
Tileable dark earth in furrows with clods. Deterministic. The engine bakes them into the terrain texture arrays on the
next desktop start."""
import numpy as np
from GenerateOreTextures import SIZE, fbm, smooth, save

FURROWS = 12  # in a tile of 6 meters (TERRAIN_UV_SCALE), one every half meter


def main():
    rng = np.random.default_rng(71)
    # furrows along v, their line wanders a little
    u = np.arange(SIZE, dtype=np.float32)[None, :] / SIZE
    warp = fbm(rng, 6, 3) - 0.5
    ridge = 0.5 + 0.5 * np.cos((u * FURROWS + warp * 0.9) * 2.0 * np.pi)
    ridge = ridge ** 0.7
    clods = smooth(fbm(rng, 40, 3), 0.45, 0.75)
    grain = fbm(rng, 160, 2)
    height = np.clip(ridge * 0.62 + clods * 0.28 * (0.4 + 0.6 * ridge) + (grain - 0.5) * 0.16, 0.0, 1.0)

    dark = np.array((40, 27, 18), np.float32)
    light = np.array((112, 80, 52), np.float32)
    tone = np.clip(height * 0.75 + (fbm(rng, 10, 4) - 0.5) * 0.7 + (grain - 0.5) * 0.5, 0.0, 1.0)
    save("tilled_soil_diff_1k.png", dark + tone[..., None] * (light - dark))
    save("tilled_soil_disp_1k.png", height * 255.0)

    # slopes of the height as a normal (DirectX, green along +v)
    dx = (np.roll(height, -1, 1) - np.roll(height, 1, 1)) * 9.0
    dy = (np.roll(height, -1, 0) - np.roll(height, 1, 0)) * 9.0
    n = np.stack([-dx, -dy, np.ones_like(dx)], 2)
    n /= np.linalg.norm(n, axis=2, keepdims=True)
    save("tilled_soil_nor_dx_1k.png", (n + 1.0) * 127.5)

    occlusion = (0.55 + 0.45 * height) * 255.0
    rough = 235.0 - 40.0 * (1.0 - ridge)  # the furrows hold the wet
    save("tilled_soil_arm_1k.png", np.stack([occlusion, rough, np.zeros_like(height)], 2))


if __name__ == "__main__":
    main()
