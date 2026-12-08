# Builds the bark textures TreeGen.c loads from the 1K source sets:
#   *_Albedo.png    half resolution color with part of the ambient occlusion multiplied in (no AO texture slot)
#   *_Normal.png    half resolution normal map
#   *_RoughnessSmall.png quarter resolution roughness
# Run from the project root after changing a bark set or STRENGTH.
from pathlib import Path

import numpy as np
from PIL import Image

STRENGTH = 0.5  # 0 keeps the color, 1 multiplies the full occlusion
FOLDER = Path("Assets/Foliage/CosmoTree")


def load(prefix, name, mode):
    return Image.open(FOLDER / (prefix + "_1K-PNG_" + name + ".png")).convert(mode)


def save(pixels, name):
    Image.fromarray((np.clip(pixels, 0.0, 255.0) + 0.5).astype(np.uint8)).save(FOLDER / name)


def shrink(image, divisor):
    return image.resize((image.width // divisor, image.height // divisor), Image.LANCZOS)


for ao_path in sorted(FOLDER.glob("*_1K-PNG_AmbientOcclusion.png")):
    prefix = ao_path.name.split("_")[0]

    color = np.asarray(load(prefix, "Color", "RGB"), np.float32)
    ao = np.asarray(load(prefix, "AmbientOcclusion", "L"), np.float32) / 255.0
    baked = color * (1.0 - STRENGTH * (1.0 - ao))[..., None]
    baked = Image.fromarray((baked + 0.5).astype(np.uint8))
    save(np.asarray(shrink(baked, 2), np.float32), prefix + "_Albedo.png")

    normal = np.asarray(shrink(load(prefix, "NormalGL", "RGB"), 2), np.float32) / 127.5 - 1.0
    normal /= np.maximum(np.linalg.norm(normal, axis=2, keepdims=True), 1e-5)  # averaging shortens them
    save((normal + 1.0) * 127.5, prefix + "_Normal.png")

    save(np.asarray(shrink(load(prefix, "Roughness", "L"), 4), np.float32), prefix + "_RoughnessSmall.png")
    print("baked", prefix)
