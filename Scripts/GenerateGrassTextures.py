"""Paints the grass card textures Assets/Textures/Grass0.png and Grass1.png.

Gray in RGB (Grass.hlsl tints it), blade shape in alpha, roots at the bottom edge.
The engine caches them in Assets/Textures/Grass.basis and Grass.m.basis, delete both after running.
"""
import math
import random

from PIL import Image, ImageDraw

SIZE = 1024
SS = 2           # supersampling
SEGMENTS = 24    # along one blade
BACKGROUND = 215 # gray under the transparent pixels, keeps mip edges from going dark or white


def bezier(p0, p1, p2, t):
    u = 1.0 - t
    return (u * u * p0[0] + 2.0 * u * t * p1[0] + t * t * p2[0],
            u * u * p0[1] + 2.0 * u * t * p1[1] + t * t * p2[1])


def draw_blade(gray, alpha, root, bend, tip, width, shade):
    center = [bezier(root, bend, tip, i / SEGMENTS) for i in range(SEGMENTS + 1)]
    left, right = [], []
    for i, (x, y) in enumerate(center):
        t = i / SEGMENTS
        ax, ay = center[max(i - 1, 0)]
        bx, by = center[min(i + 1, SEGMENTS)]
        length = math.hypot(bx - ax, by - ay) or 1.0
        nx, ny = -(by - ay) / length, (bx - ax) / length
        half = width * 0.5 * (1.0 - t ** 1.7) * (0.8 + 0.2 * min(t * 5.0, 1.0))
        left.append((x + nx * half, y + ny * half))
        right.append((x - nx * half, y - ny * half))

    # two halves folded along the midrib, brighter toward the tip
    for i in range(SEGMENTS):
        t = (i + 0.5) / SEGMENTS
        value = shade * (0.78 + 0.22 * t)
        for side, fold in ((left, 1.06), (right, 0.88)):
            quad = [center[i], center[i + 1], side[i + 1], side[i]]
            quad = [(px * SS, py * SS) for px, py in quad]
            gray.polygon(quad, fill=max(128, min(255, int(value * fold))))
            alpha.polygon(quad, fill=255)


def paint(path, seed, count, height, width, spread, droop):
    rng = random.Random(seed)
    gray = Image.new("L", (SIZE * SS, SIZE * SS), BACKGROUND)
    alpha = Image.new("L", (SIZE * SS, SIZE * SS), 0)
    gray_draw, alpha_draw = ImageDraw.Draw(gray), ImageDraw.Draw(alpha)

    order = list(range(count))
    rng.shuffle(order)
    for depth, i in enumerate(order):
        side = (i + rng.uniform(0.2, 0.8)) / count * 2.0 - 1.0  # -1..1 across the clump
        root = (SIZE * (0.5 + side * 0.17), SIZE + 8.0)
        length = SIZE * height * rng.uniform(0.68, 1.0) * (1.0 - 0.3 * abs(side))
        lean = side * spread + rng.uniform(-0.12, 0.12)
        tip_x = min(max(root[0] + lean * length, 30.0), SIZE - 30.0)
        tip_y = SIZE - length * (1.0 - droop * abs(lean))
        bend = (root[0] + lean * length * 0.25, SIZE - length * 0.72)
        shade = 165.0 + 75.0 * depth / max(count - 1, 1) + rng.uniform(-10.0, 10.0)  # front blades are brighter
        draw_blade(gray_draw, alpha_draw, root, bend, (tip_x, tip_y), width * rng.uniform(0.75, 1.15), shade)

    gray = gray.resize((SIZE, SIZE), Image.LANCZOS).point(lambda v: max(128, v))
    alpha = alpha.resize((SIZE, SIZE), Image.LANCZOS)
    Image.merge("RGBA", (gray, gray, gray, alpha)).save(path, optimize=True)
    covered = sum(alpha.histogram()[128:]) / float(SIZE * SIZE)
    print(f"{path}: {covered * 100.0:.1f}% covered")


if __name__ == "__main__":
    # tall slender tuft
    paint("Assets/Textures/Grass0.png", seed=7, count=17, height=0.97, width=66.0, spread=0.52, droop=0.45)
    # shorter, wider spread for the lighter patches
    paint("Assets/Textures/Grass1.png", seed=23, count=17, height=0.80, width=96.0, spread=0.72, droop=0.55)
