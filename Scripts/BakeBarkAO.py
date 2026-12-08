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
# the pine normal and roughness in FOLDER are exr, which PIL can't read. these are the same set as png
PINE = Path("Assets/Textures/Tree")


def load(path, mode):
    return Image.open(path).convert(mode)


def save(pixels, name):
    Image.fromarray((np.clip(pixels, 0.0, 255.0) + 0.5).astype(np.uint8)).save(FOLDER / name)


def shrink(image, divisor):
    return image.resize((image.width // divisor, image.height // divisor), Image.LANCZOS)


def bake(prefix, color, ao, normal, roughness):
    color = np.asarray(color, np.float32)
    ao = np.asarray(ao, np.float32) / 255.0
    baked = color * (1.0 - STRENGTH * (1.0 - ao))[..., None]
    baked = Image.fromarray((baked + 0.5).astype(np.uint8))
    save(np.asarray(shrink(baked, 2), np.float32), prefix + "_Albedo.png")

    normal = np.asarray(shrink(normal, 2), np.float32) / 127.5 - 1.0
    normal /= np.maximum(np.linalg.norm(normal, axis=2, keepdims=True), 1e-5)  # averaging shortens them
    save((normal + 1.0) * 127.5, prefix + "_Normal.png")

    save(np.asarray(shrink(roughness, 4), np.float32), prefix + "_RoughnessSmall.png")
    print("baked", prefix)


source = str(FOLDER / "Bark014_1K-PNG_")
bake("Bark014", load(source + "Color.png", "RGB"), load(source + "AmbientOcclusion.png", "L"),
     load(source + "NormalGL.png", "RGB"), load(source + "Roughness.png", "L"))

arm = load(PINE / "pine_bark_arm_1k.png", "RGB")  # ambient occlusion, roughness, metallic
bake("PineBark", load(FOLDER / "pine_bark_diff_1k.jpg", "RGB"), arm.getchannel(0),
     load(PINE / "pine_bark_nor_gl_1k.png", "RGB"), arm.getchannel(1))
