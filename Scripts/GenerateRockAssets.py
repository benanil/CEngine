# Builds rock texture sets (albedo, normal, metallicRoughness).
# Rocks011/Rocks016: converts the downloaded PBR sets (DX normal -> GL, fake metallic from the color).
# RockBasalt: procedural.
# usage: python Scripts/GenerateRockAssets.py   (run from repo root)
import os
import numpy as np
from PIL import Image

N = 1024
OUT = "Assets/Foliage/Rocks/"

def tile_noise(rng, cells, n=N):
    # tileable value noise via bicubic-ish smooth interpolation of a wrapped lattice
    g = rng.random((cells, cells))
    xs = np.linspace(0, cells, n, endpoint=False)
    i = xs.astype(int); f = xs - i
    f = f * f * (3 - 2 * f)
    i1 = (i + 1) % cells
    a = g[np.ix_(i, i)]; b = g[np.ix_(i, i1)]; c = g[np.ix_(i1, i)]; d = g[np.ix_(i1, i1)]
    fx = f[None, :]; fy = f[:, None]
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy

def fbm(rng, base, octaves, pers=0.5):
    s = np.zeros((N, N)); amp = 1.0; tot = 0.0
    for o in range(octaves):
        s += amp * tile_noise(rng, base * 2 ** o); tot += amp; amp *= pers
    return s / tot

def ridged(rng, base, octaves):
    return 1.0 - np.abs(fbm(rng, base, octaves) * 2 - 1)

def cracks(rng, count=3000):
    # voronoi cell edges (tileable) -> thin dark cracks mask
    pts = rng.random((48, 2))
    yy, xx = np.mgrid[0:N, 0:N] / N
    d1 = np.full((N, N), 9.0); d2 = np.full((N, N), 9.0)
    for p in pts:
        dx = np.abs(xx - p[0]); dx = np.minimum(dx, 1 - dx)
        dy = np.abs(yy - p[1]); dy = np.minimum(dy, 1 - dy)
        d = np.sqrt(dx * dx + dy * dy)
        d2 = np.minimum(d2, np.maximum(d, d1)); d1 = np.minimum(d1, d)
    return np.clip((d2 - d1) * 18.0, 0, 1)  # 0 on the cell edge

def normal_from_height(h, strength):
    dx = (np.roll(h, -1, 1) - np.roll(h, 1, 1)) * strength
    dy = (np.roll(h, -1, 0) - np.roll(h, 1, 0)) * strength
    nz = np.ones_like(h)
    l = np.sqrt(dx * dx + dy * dy + nz * nz)
    return np.stack([-dx / l, -dy / l, nz / l], -1) * 0.5 + 0.5

def lerp(a, b, t): return a + (b - a) * t[..., None]

def save(name, rgb):
    Image.fromarray((np.clip(rgb, 0, 1) * 255).astype(np.uint8), "RGB").save(OUT + name)

def make(name, seed, lo, hi, height_fn, rough, metal_flecks, normal_strength, tint=None):
    rng = np.random.default_rng(seed)
    h, mask, tone = height_fn(rng)
    col = lerp(np.array(lo), np.array(hi), tone)
    col *= (0.75 + 0.25 * mask[..., None])
    if tint is not None:
        col = col * 0.8 + np.array(tint) * 0.2 * fbm(rng, 3, 3)[..., None]
    mr = np.zeros((N, N, 3))
    r = rough[0] + (rough[1] - rough[0]) * (1 - h) + 0.08 * (fbm(rng, 64, 2) - 0.5)
    mr[..., 1] = np.clip(r, 0.2, 1.0)                       # G roughness
    flecks = (fbm(rng, 96, 1) > 0.8).astype(float) if metal_flecks > 0 else np.zeros((N, N))
    mr[..., 2] = flecks * metal_flecks                      # B metallic
    mr[..., 1] = np.where(flecks > 0, mr[..., 1] * 0.55, mr[..., 1])
    col = np.where(flecks[..., None] > 0, col * 1.35, col)
    save(name + "_Albedo.png", col)
    save(name + "_Normal.png", normal_from_height(h, normal_strength))
    save(name + "_MR.png", mr)

def granite(rng):
    h = fbm(rng, 16, 5) * 0.6 + fbm(rng, 96, 2) * 0.4
    return h, np.clip(h * 1.4, 0, 1), fbm(rng, 48, 3)
def sandstone(rng):
    layers = 0.5 + 0.5 * np.sin((np.linspace(0, 1, N)[:, None] * 14 + fbm(rng, 6, 3) * 3) * 2 * np.pi)
    h = layers * 0.45 + fbm(rng, 24, 4) * 0.55
    return h, np.clip(0.4 + h * 0.6, 0, 1), layers * 0.6 + fbm(rng, 12, 3) * 0.4
def basalt(rng):
    c = cracks(rng); h = c * 0.55 + fbm(rng, 32, 4) * 0.45
    return h, c, fbm(rng, 20, 4)
def limestone(rng):
    h = ridged(rng, 6, 5) * 0.55 + fbm(rng, 64, 3) * 0.45
    return h, np.clip(0.5 + h * 0.5, 0, 1), fbm(rng, 10, 5)

make("RockBasalt", 33, (0.08, 0.08, 0.09), (0.30, 0.30, 0.32), basalt, (0.35, 0.75), 0.18, 9.0)

def blur(a, r):
    k = np.ones(2 * r + 1) / (2 * r + 1)
    for ax in (0, 1):
        a = sum(np.roll(a, i, ax) * k[i + r] for i in range(-r, r + 1))
    return a

AO_STRENGTH = 0.6  # slight darkening, 0 = none, 1 = full AO

def convert(name):
    d = OUT + name + "/" + name + "_1K-PNG_"
    col = np.asarray(Image.open(d + "Color.png").convert("RGB"), dtype=np.float32) / 255
    nrm = np.asarray(Image.open(d + "NormalDX.png").convert("RGB"), dtype=np.float32) / 255
    rgh = np.asarray(Image.open(d + "Roughness.png").convert("L"), dtype=np.float32) / 255
    nrm[..., 1] = 1.0 - nrm[..., 1]                       # DirectX -> OpenGL green
    lum = col @ np.array([0.299, 0.587, 0.114], dtype=np.float32)
    flecks = np.clip((lum - blur(lum, 6) - 0.06) * 8.0, 0, 1)   # bright mineral glints only
    # ambient occlusion: Rocks011 ships one, others get a cavity estimate from displacement
    aoPath = d + "AmbientOcclusion.png"
    if os.path.exists(aoPath):
        ao = np.asarray(Image.open(aoPath).convert("L"), dtype=np.float32) / 255
    else:
        disp = np.asarray(Image.open(d + "Displacement.png"), dtype=np.float32)
        disp = (disp - disp.min()) / max(float(disp.max() - disp.min()), 1e-6)
        cavity = np.clip(blur(disp, 8) - disp, 0, None)
        ao = 1.0 - np.clip(cavity / max(float(np.percentile(cavity, 99)), 1e-6), 0, 1)
    mr = np.zeros(col.shape, np.float32)
    mr[..., 1] = rgh                                       # G roughness
    mr[..., 2] = flecks * 0.35                             # B fake metallic
    col = col * (1.0 - AO_STRENGTH * (1.0 - ao))[..., None]   # fake metallic above used the unshaded color
    save(name + "_Albedo.png", col)
    save(name + "_Normal.png", nrm)
    save(name + "_MR.png", mr)

convert("Rocks011")
convert("Rocks016")

print("done")
