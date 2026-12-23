# Cactus skin maps for the generated desert plants (PropGen.c). One tile is one rib: the ridge is on the left and
# right edges, the groove is in the middle. It covers 0.42 x 0.84 world units, so shapes are drawn in world units.
# usage: python Scripts/GenerateCactusTextures.py   (run from repo root)
import numpy as np
from PIL import Image

OUT = "Assets/Foliage/Textures/Cactus_"
SIZE = 512
WIDTH, HEIGHT = 0.42, 0.84

rng = np.random.default_rng(7)
v, u = np.mgrid[0:SIZE, 0:SIZE] / SIZE
x, y = u * WIDTH, v * HEIGHT

# tiling noise: white noise low passed in frequency space, cell sizes in world units
def noise(cell_x, cell_y):
    fx = np.fft.fftfreq(SIZE, d=WIDTH / SIZE)
    fy = np.fft.fftfreq(SIZE, d=HEIGHT / SIZE)[:, None]
    low = np.exp(-((fx * cell_x) ** 2 + (fy * cell_y) ** 2))
    n = np.fft.ifft2(np.fft.fft2(rng.standard_normal((SIZE, SIZE))) * low).real
    return (n - n.mean()) / n.std()

def mix(a, b, t):
    return a + (np.asarray(b, np.float64) - a) * t[..., None]

groove = 0.5 - 0.5 * np.cos(2.0 * np.pi * u) # 0 on the ridge, 1 in the groove
albedo = np.zeros((SIZE, SIZE, 3)) + (122.0, 154.0, 98.0)
albedo = mix(albedo, (76.0, 108.0, 66.0), groove ** 2)
albedo += (noise(0.012, 0.25) * 6.0 + noise(0.07, 0.07) * 7.0 + noise(0.004, 0.004) * 4.0)[..., None]
scars = np.clip(noise(0.025, 0.04) - 1.6, 0.0, 1.0)
albedo = mix(albedo, (138.0, 122.0, 82.0), scars)

heights = noise(0.012, 0.25) * 0.0005 + noise(0.006, 0.006) * 0.0004 - scars * 0.001
roughness = np.zeros((SIZE, SIZE)) + 165.0 + noise(0.02, 0.02) * 8.0 + scars * 50.0

# areoles with their spines, on the ridge
for areole_y in (0.21, 0.63):
    dx = (x + WIDTH * 0.5) % WIDTH - WIDTH * 0.5
    dy = (y - areole_y + HEIGHT * 0.5) % HEIGHT - HEIGHT * 0.5
    dist = np.hypot(dx, dy * 0.75)

    halo = np.clip(1.0 - dist / 0.06, 0.0, 1.0)
    albedo = mix(albedo, (158.0, 160.0, 104.0), halo)
    felt = np.clip((0.028 - dist + noise(0.006, 0.006) * 0.003) / 0.006, 0.0, 1.0)
    albedo = mix(albedo, (196.0, 172.0, 128.0), felt)
    heights += felt * 0.006
    roughness += felt * 70.0

    for angle in np.arange(7) * (2.0 * np.pi / 7.0) + rng.uniform(0.0, 1.0):
        length = rng.uniform(0.055, 0.095)
        ax, ay = np.cos(angle) * length, np.sin(angle) * length
        t = np.clip((dx * ax + dy * ay) / (length * length), 0.0, 1.0)
        d = np.hypot(dx - ax * t, dy - ay * t)
        spine = np.clip((0.0042 * (1.0 - 0.7 * t) - d) / 0.0015, 0.0, 1.0)
        albedo = mix(albedo, (224.0, 208.0, 160.0), spine)
        heights += spine * 0.003

# opengl normal: green points to the top of the image
ddx = (np.roll(heights, -1, 1) - np.roll(heights, 1, 1)) / (2.0 * WIDTH / SIZE)
ddy = (np.roll(heights, -1, 0) - np.roll(heights, 1, 0)) / (2.0 * HEIGHT / SIZE)
normal = np.dstack((-ddx, ddy, np.ones_like(heights)))
normal /= np.linalg.norm(normal, axis=2, keepdims=True)

def save(array, name):
    Image.fromarray(np.clip(array + 0.5, 0, 255).astype(np.uint8)).save(OUT + name + ".png", optimize=True)

save(albedo, "Albedo")
save(normal * 127.5 + 127.5, "Normal")
save(roughness, "Roughness")
