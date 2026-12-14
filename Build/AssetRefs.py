"""Finds every asset a scene needs and reports references to files that don't exist.

    python Build/AssetRefs.py Assets/Scenes/Terrain.scene              report missing files
    python Build/AssetRefs.py Assets/Scenes/Terrain.scene --manifest   also print every needed file

What counts as needed:
- paths in the scene and its sidecars (<name>.terrain, .foliage, .chunks, *.ctex atlases next to it)
- "Assets/..." string literals in Source (tools, fonts, terrain textures the code loads directly)
- clip paths in Assets/Audio/Sounds.txt
- for every glTF: its buffers and images, and the engine caches next to it (.abm mesh cache, .bdc image list,
  .basis per image). An image with a .basis next to it is satisfied by the .basis.
Exit code 1 when something is missing, so a build can stop or warn on it.
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ASSET_EXT = r"gltf|glb|obj|fbx|png|jpg|jpeg|basis|ctex|wav|ogg|mp3|qoa|ttf|otf|ttc|scene|terrain|foliage|chunks"
ASSET_PATH = re.compile(r"Assets/[\w\-./() ]+?\.(?:" + ASSET_EXT + r")\b", re.IGNORECASE)
SOURCE_LITERAL = re.compile(r'"(Assets/[^"\n]+)"')
SIDE_CARS = (".terrain", ".foliage", ".chunks")


def PathsInFile(path: Path):
    try:
        text = path.read_bytes().decode("utf-8", "ignore")
    except OSError:
        return []
    return [m.group(0).strip() for m in ASSET_PATH.finditer(text)]


def SceneReferences(scene: Path):
    refs = {scene.relative_to(ROOT).as_posix()}
    refs.update(PathsInFile(scene))
    for ext in SIDE_CARS:
        sidecar = scene.with_suffix(ext)
        if sidecar.exists():
            refs.add(sidecar.relative_to(ROOT).as_posix())
            refs.update(PathsInFile(sidecar))
    text = scene.read_bytes().decode("utf-8", "ignore")
    for atlas in re.findall(r'^atlas \d+ \d+ "?([^"\s]+\.ctex)"?', text, re.MULTILINE): # atlases sit next to the scene
        refs.add((scene.parent / atlas).relative_to(ROOT).as_posix())
    return refs


def CodeReferences():
    refs = set()
    for source in (ROOT / "Source").rglob("*.c"):
        for literal in SOURCE_LITERAL.findall(source.read_text(encoding="utf-8", errors="ignore")):
            if re.search(r"\.(?:" + ASSET_EXT + r")$", literal, re.IGNORECASE):
                refs.add(literal)
    sounds = ROOT / "Assets/Audio/Sounds.txt"
    if sounds.exists():
        refs.add("Assets/Audio/Sounds.txt")
        refs.update(re.findall(r'^clip\s+"?([^"\s]+)', sounds.read_text(encoding="utf-8", errors="ignore"), re.MULTILINE))
    return refs


def GltfClosure(rel: str, needed: set, missing: dict):
    path = ROOT / rel
    folder = path.parent
    for cache in (path.with_suffix(".abm"), path.with_suffix(".bdc")):
        if cache.exists():
            needed.add(cache.relative_to(ROOT).as_posix())
    if path.suffix.lower() != ".gltf":
        return
    try:
        doc = json.loads(path.read_text(encoding="utf-8", errors="ignore"))
    except (OSError, ValueError):
        missing.setdefault(rel, set()).add("(unreadable glTF)")
        return
    for buffer in doc.get("buffers", []):
        uri = buffer.get("uri", "")
        if uri and not uri.startswith("data:"):
            Need((folder / uri).relative_to(ROOT).as_posix(), rel, needed, missing)
    for image in doc.get("images", []):
        uri = image.get("uri", "")
        if not uri or uri.startswith("data:"):
            continue
        source = folder / uri
        basis = source.with_suffix(".basis")
        Need((basis if basis.exists() else source).relative_to(ROOT).as_posix(), rel, needed, missing)


def Need(rel: str, referrer: str, needed: set, missing: dict):
    if (ROOT / rel).exists():
        needed.add(rel)
    else:
        missing.setdefault(rel, set()).add(referrer)


def main() -> int:
    parser = argparse.ArgumentParser(description="check the assets a scene references")
    parser.add_argument("scenes", nargs="+", type=Path)
    parser.add_argument("--manifest", action="store_true", help="print every needed file, one per line")
    parser.add_argument("--no-code", action="store_true", help="skip the Assets/ literals in Source")
    args = parser.parse_args()

    needed, missing = set(), {}
    roots = {}
    for scene in args.scenes:
        scene = (ROOT / scene) if not scene.is_absolute() else scene
        if not scene.exists():
            print("[AssetRefs] scene not found: {}".format(scene))
            return 1
        for ref in SceneReferences(scene):
            roots[ref] = scene.relative_to(ROOT).as_posix()
    if not args.no_code:
        for ref in CodeReferences():
            roots.setdefault(ref, "Source")

    for ref, referrer in sorted(roots.items()):
        Need(ref, referrer, needed, missing)
        if (ROOT / ref).suffix.lower() in (".gltf", ".glb") and (ROOT / ref).exists():
            GltfClosure(ref, needed, missing)

    for rel, referrers in sorted(missing.items()):
        print("[AssetRefs] missing {}  (from {})".format(rel, ", ".join(sorted(referrers))))
    print("[AssetRefs] {} files needed, {} missing".format(len(needed), len(missing)), file=sys.stderr)
    if args.manifest:
        for rel in sorted(needed):
            print(rel)
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
