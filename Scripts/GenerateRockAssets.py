# Builds the procedural rock texture sets (albedo, normal, metallicRoughness) and the driftwood set.
# Everything is generated from noise, no source images. All textures tile.
# usage: python Scripts/GenerateRockAssets.py [set ...]   (run from repo root, no names: every set)
# only name the sets that changed: a newer file is compressed again by the engine
import functools
import os
import sys
import numpy as np
from PIL import Image

N = 1024
OUT = "Assets/Foliage/Textures/"

def tile_noise(rng, cells_x, cells_y, u, v):
    # tileable value noise, u and v are in texture space (any range, the lattice wraps)
    g = rng.random((cells_y, cells_x))
    x = (u % 1.0) * cells_x
    y = (v % 1.0) * cells_y
    ix = x.astype(int) % cells_x; iy = y.astype(int) % cells_y
    fx = x - np.floor(x); fy = y - np.floor(y)
    fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy)
    jx = (ix + 1) % cells_x; jy = (iy + 1) % cells_y
    a = g[iy, ix]; b = g[iy, jx]; c = g[jy, ix]; d = g[jy, jx]
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy

V, U = np.mgrid[0:N, 0:N] / N

def fbm(rng, base, octaves, pers=0.5, u=U, v=V, stretch=1):
    s = np.zeros((N, N)); amp = 1.0; tot = 0.0
    for o in range(octaves):
        s += amp * tile_noise(rng, base * 2 ** o, base * stretch * 2 ** o, u, v); tot += amp; amp *= pers
    return s / tot

def stretch01(a):
    lo, hi = np.percentile(a, 1), np.percentile(a, 99)
    return np.clip((a - lo) / max(hi - lo, 1e-6), 0, 1)

def smooth(lo, hi, a):
    t = np.clip((a - lo) / (hi - lo), 0, 1)
    return t * t * (3 - 2 * t)

def voronoi(rng, count, u, v):
    # distance to the nearest and second nearest of wrapped random points, and the nearest point's random value
    pts = rng.random((count, 2)); ids = rng.random(count)
    d1 = np.full((N, N), 9.0); d2 = np.full((N, N), 9.0); cell = np.zeros((N, N))

    # many points: a pixel only looks at those in the grid cells around it, four or so points to a cell
    side = int(np.sqrt(count / 4))
    near = zip(pts, ids)
    if side >= 8:
        buckets = [[] for _ in range(side * side)]
        for n, p in enumerate(pts): buckets[int(p[1] * side) * side + int(p[0] * side)].append(n)
        slots = max(len(b) for b in buckets)
        table = np.array([b + [-1] * (slots - len(b)) for b in buckets])
        px = ((u % 1.0) * side).astype(int); py = ((v % 1.0) * side).astype(int)
        far = np.append(pts, [[9.0, 9.0]], 0) # -1 is no point, moved out of reach below
        def candidates():
            for oy in (-1, 0, 1):
                for ox in (-1, 0, 1):
                    bucket = (py + oy) % side * side + (px + ox) % side
                    for s in range(slots):
                        n = table[bucket, s]
                        if (n >= 0).any(): yield (far[n, 0], far[n, 1], n < 0), np.append(ids, 0.0)[n]
        near = candidates()
    for p, i in near:
        dx = np.abs((u - p[0]) % 1.0); dx = np.minimum(dx, 1 - dx)
        dy = np.abs((v - p[1]) % 1.0); dy = np.minimum(dy, 1 - dy)
        if len(p) == 3: dx = np.where(p[2], 9.0, dx)
        d = np.sqrt(dx * dx + dy * dy)
        closer = d < d1
        d2 = np.where(closer, d1, np.minimum(d2, d))
        cell = np.where(closer, i, cell)
        d1 = np.where(closer, d, d1)
    return d1, d2, cell

def warp(rng, amount, cells=6):
    return U + (fbm(rng, cells, 4) - 0.5) * amount, V + (fbm(rng, cells, 4) - 0.5) * amount

def normal_from_height(h, strength):
    dx = (np.roll(h, -1, 1) - np.roll(h, 1, 1)) * strength
    dy = (np.roll(h, -1, 0) - np.roll(h, 1, 0)) * strength
    nz = np.ones_like(h)
    l = np.sqrt(dx * dx + dy * dy + nz * nz)
    return np.stack([-dx / l, -dy / l, nz / l], -1) * 0.5 + 0.5

def cavity_shade(h, strength):
    k = 12
    b = h
    for axis in (0, 1):
        c = np.cumsum(np.concatenate([b[-k - 1:] if axis == 0 else b[:, -k - 1:], b,
                                      b[:k] if axis == 0 else b[:, :k]], axis), axis)
        n = 2 * k + 1
        b = (c[n:n + N] - c[:N]) / n if axis == 0 else (c[:, n:n + N] - c[:, :N]) / n
    return 1.0 - np.clip((b - h) * strength, 0, 0.55)

def ramp(tone, colors):
    colors = np.array(colors, dtype=float)
    x = np.clip(tone, 0, 1) * (len(colors) - 1)
    i = np.minimum(x.astype(int), len(colors) - 2)
    f = (x - i)[..., None]
    return colors[i] * (1 - f) + colors[i + 1] * f

def mix(a, color, mask):
    return a + (np.array(color) - a) * mask[..., None]

def save(name, rgb):
    Image.fromarray((np.clip(rgb, 0, 1) * 255 + 0.5).astype(np.uint8), "RGB").save(OUT + name)

def save_set(name, col, h, roughness, metal, normal_strength):
    mr = np.zeros((N, N, 3))
    mr[..., 1] = np.clip(roughness, 0.2, 1.0)   # G roughness
    mr[..., 2] = np.clip(metal, 0, 1)           # B metallic
    save(name + "_Albedo.png", col)
    save(name + "_Normal.png", normal_from_height(h, normal_strength))
    save(name + "_MR.png", mr)

# color, height, roughness and metal of the granite, the ores grow in the same stone
@functools.lru_cache(maxsize=1) # slow, shared by the four sets
def granite_layers(seed):
    rng = np.random.default_rng(seed)
    u, v = warp(rng, 0.12)
    body = stretch01(fbm(rng, 4, 6, 0.55, u, v))
    d1, d2, cell = voronoi(rng, 26, u, v)
    crack = (1 - smooth(0.0, 0.008, d2 - d1)) * smooth(0.45, 0.7, fbm(rng, 5, 3))
    _, _, grain = voronoi(rng, 7000, *warp(rng, 0.006, 64))
    h = body * 0.7 + stretch01(fbm(rng, 32, 3)) * 0.2 + grain * 0.04 - crack * 0.25
    col = ramp(body * 0.75 + stretch01(fbm(rng, 24, 3)) * 0.25,
               [(0.24, 0.23, 0.22), (0.40, 0.38, 0.35), (0.55, 0.52, 0.47)])
    col = mix(col, (0.12, 0.11, 0.11), smooth(0.88, 0.96, grain) * 0.55)   # mica
    col = mix(col, (0.72, 0.69, 0.64), smooth(0.91, 0.97, 1 - grain) * 0.4) # quartz
    lichen = smooth(0.62, 0.72, fbm(rng, 6, 6, 0.65, u, v))
    col = mix(col, (0.45, 0.47, 0.34), lichen * 0.55)
    col = col * (cavity_shade(h, 3.0) * (1 - crack * 0.45))[..., None]
    glint = smooth(0.90, 0.96, 1 - grain)
    return col, h, 0.82 - glint * 0.3 + lichen * 0.1, glint * 0.25

GRANITE_SEED = 11

def granite():
    col, h, roughness, metal = granite_layers(GRANITE_SEED)
    save_set("RockGranite", col, h, roughness, metal, 14.0)

# branching veins: the zero lines of a noise, wide where the second noise is high. 1 in the middle of a vein, falls to 0
# at the edge. halo reaches further out, for what seeps into the stone around the vein
def veins(rng, width, cover):
    u, v = warp(rng, 0.16, 5)
    line = np.abs(fbm(rng, 3, 5, 0.55, u, v) - 0.5)
    thin = np.abs(fbm(rng, 7, 4, 0.55, u, v) - 0.5)
    swell = smooth(1.0 - cover - 0.22, 1.0 - cover + 0.22, stretch01(fbm(rng, 4, 4, 0.5, u, v)))
    reach = width * (0.25 + swell)
    vein = np.maximum(1 - line / reach, (1 - thin / (reach * 0.55)) * smooth(0.2, 0.6, swell))
    halo = np.maximum(1 - line / (reach * 2.4), 0)
    return np.clip(vein, 0, 1), halo

def save_ore(name, col, roughness, metal):
    # no normal map of its own, the engine uses the one of the granite
    mr = np.zeros((N, N, 3))
    mr[..., 1] = np.clip(roughness, 0.2, 1.0)
    mr[..., 2] = np.clip(metal, 0, 1)
    save(name + "_Albedo.png", col)
    save(name + "_MR.png", mr)

# native copper: warm orange metal, green patina where the vein meets the stone
def copper():
    col, h, roughness, metal = granite_layers(GRANITE_SEED)
    rng = np.random.default_rng(55)
    vein, halo = veins(rng, 0.058, 0.5)
    tone = stretch01(fbm(rng, 24, 4, 0.6))
    core = smooth(0.10, 0.42, vein + (tone - 0.55) * 0.6) # the stone shows through where the noise is low
    patina = np.clip(smooth(0.12, 0.62, halo + (stretch01(fbm(rng, 12, 5, 0.6)) - 0.5) * 0.7), 0, 1)
    shade = cavity_shade(h, 3.0)[..., None]
    green = ramp(tone, [(0.15, 0.30, 0.25), (0.26, 0.45, 0.37), (0.42, 0.59, 0.49)]) * shade
    ore = ramp(tone, [(0.36, 0.16, 0.08), (0.64, 0.32, 0.15), (0.86, 0.52, 0.29)]) * shade
    col = col * 0.85
    col = col + (green - col) * (patina * 0.85)[..., None]
    col = col + (ore - col) * core[..., None]
    save_ore("OreCopper", col, roughness + patina * 0.1 + (0.42 - roughness) * core, metal + (0.45 - metal) * core)

# tin: pale silvery veins, slightly warm, in a stone darkened around them
def tin():
    col, h, roughness, metal = granite_layers(GRANITE_SEED)
    rng = np.random.default_rng(66)
    vein, halo = veins(rng, 0.066, 0.52)
    tone = stretch01(fbm(rng, 28, 4, 0.6))
    _, _, grain = voronoi(rng, 2600, *warp(rng, 0.01, 48)) # crystals
    core = smooth(0.06, 0.42, vein + (tone * 0.5 + grain * 0.5 - 0.55) * 0.7)
    shade = cavity_shade(h, 2.2)[..., None]
    ore = ramp(tone * 0.5 + grain * 0.5, [(0.48, 0.46, 0.42), (0.71, 0.69, 0.63), (0.92, 0.90, 0.83)]) * shade
    col = col * (0.78 - smooth(0.0, 0.6, halo) * 0.2)[..., None]
    col = col + (ore - col) * core[..., None]
    save_ore("OreTin", col, roughness + (0.34 + grain * 0.14 - roughness) * core, metal + (0.5 - metal) * core)

# iron: most of the stone is stained rusty red, the veins are dark metal with a bright worn middle
def iron():
    col, h, roughness, metal = granite_layers(GRANITE_SEED)
    rng = np.random.default_rng(77)
    vein, halo = veins(rng, 0.07, 0.5)
    tone = stretch01(fbm(rng, 10, 6, 0.62))
    stain = smooth(0.12, 0.55, halo * 0.6 + stretch01(fbm(rng, 4, 6, 0.6)) * 0.75)
    core = smooth(0.15, 0.36, vein + (tone - 0.5) * 0.2)
    shade = cavity_shade(h, 3.0)[..., None]
    rust = ramp(tone, [(0.22, 0.09, 0.055), (0.40, 0.16, 0.085), (0.56, 0.27, 0.14)]) * shade
    ore = ramp(tone, [(0.10, 0.09, 0.10), (0.19, 0.17, 0.18), (0.34, 0.31, 0.31)]) * shade
    col = col + (rust - col) * (stain * 0.92)[..., None]
    col = col + (ore - col) * core[..., None]
    save_ore("OreIron", col, roughness + stain * 0.08 + (0.40 - roughness) * core, metal * (1 - stain) + (0.55 - metal) * core)

def sandstone(seed):
    rng = np.random.default_rng(seed)
    u, v = warp(rng, 0.1, 4)
    band = v * 9 + (fbm(rng, 3, 4, 0.5, u, v) - 0.5) * 2.5
    layer = 0.5 + 0.5 * np.sin(band * 2 * np.pi)
    fine = 0.5 + 0.5 * np.sin((v * 31 + (fbm(rng, 6, 3, 0.5, u, v) - 0.5) * 3) * 2 * np.pi)
    body = stretch01(fbm(rng, 8, 5, 0.6, u, v))
    ledge = smooth(0.3, 0.6, layer)
    d1, _, cell = voronoi(rng, 600, u, v)
    pit = (1 - smooth(0.004, 0.012, d1)) * smooth(0.85, 0.9, cell)
    h = ledge * 0.35 + body * 0.5 + fine * 0.07 - pit * 0.15
    col = ramp(layer * 0.5 + fine * 0.15 + body * 0.35,
               [(0.34, 0.24, 0.17), (0.55, 0.41, 0.27), (0.68, 0.55, 0.38), (0.74, 0.65, 0.50)])
    col = mix(col, (0.30, 0.20, 0.15), smooth(0.6, 0.75, fbm(rng, 4, 5)) * 0.45)
    col = col * (cavity_shade(h, 2.5) * (1 - pit * 0.35))[..., None]
    save_set("RockSandstone", col, h, 0.92 - body * 0.1, np.zeros((N, N)), 11.0)

def basalt(seed):
    rng = np.random.default_rng(seed)
    u, v = warp(rng, 0.09)
    d1, d2, cell = voronoi(rng, 40, u, v)
    edge = d2 - d1
    crack = 1 - smooth(0.0, 0.012, edge)
    body = stretch01(fbm(rng, 8, 6, 0.6, u, v))
    p1, _, pid = voronoi(rng, 1400, u, v)
    pore = (1 - smooth(0.003, 0.008, p1)) * smooth(0.6, 0.7, pid)
    h = smooth(0.0, 0.04, edge) * 0.3 + cell * 0.12 + body * 0.5 - pore * 0.12
    col = ramp(body * 0.65 + cell * 0.35, [(0.07, 0.075, 0.085), (0.17, 0.17, 0.18), (0.29, 0.28, 0.27)])
    col = mix(col, (0.30, 0.22, 0.14), smooth(0.64, 0.78, fbm(rng, 5, 6, 0.65)) * 0.4)  # rust stains
    col = col * (cavity_shade(h, 3.0) * (1 - crack * 0.5) * (1 - pore * 0.4))[..., None]
    fleck = smooth(0.82, 0.9, fbm(rng, 192, 1))
    col = col * (1 + fleck * 0.5)[..., None]
    save_set("RockBasalt", col, h, 0.68 - fleck * 0.3 + (1 - body) * 0.15, fleck * 0.35, 12.0)

# weathered wood, the grain runs along v
def driftwood(seed):
    rng = np.random.default_rng(seed)
    u = U + (fbm(rng, 3, 4) - 0.5) * 0.12
    grain = fbm(rng, 48, 4, 0.6, u, V, 1) * 0.3 + tile_noise(rng, 96, 4, u, V) * 0.45 + tile_noise(rng, 24, 3, u, V) * 0.25
    grain = stretch01(grain)
    crack = smooth(0.78, 0.9, tile_noise(rng, 64, 5, u, V)) * smooth(0.4, 0.65, tile_noise(rng, 12, 6, u, V))
    blotch = stretch01(fbm(rng, 4, 5))
    h = grain * 0.45 - crack * 0.4 + blotch * 0.15
    col = ramp(grain * 0.6 + blotch * 0.4,
               [(0.30, 0.26, 0.22), (0.50, 0.45, 0.39), (0.66, 0.61, 0.53), (0.76, 0.72, 0.64)])
    col = col * (cavity_shade(h, 2.0) * (1 - crack * 0.55))[..., None]
    save("Driftwood_Albedo.png", col)
    save("Driftwood_Normal.png", normal_from_height(h, 7.0))

sets = {
    "granite":   granite,
    "sandstone": lambda: sandstone(22),
    "basalt":    lambda: basalt(33),
    "driftwood": lambda: driftwood(44),
    "copper":    copper,
    "tin":       tin,
    "iron":      iron,
}
os.makedirs(OUT, exist_ok=True)
for name in sys.argv[1:] or sets:
    if name not in sets: sys.exit("unknown set " + name + ", one of: " + " ".join(sets))
    sets[name]()
print("done")
