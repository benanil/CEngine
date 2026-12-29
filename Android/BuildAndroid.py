#!/usr/bin/env python3
"""Build the CEngine android apk (arm64-v8a, vulkan).

needs: Android SDK + NDK (ANDROID_HOME), JDK 17 (JAVA_HOME). see Android/HowToBuildAndroid.md

  python Android/BuildAndroid.py                 debug apk
  python Android/BuildAndroid.py --install       build, adb install and start
  python Android/BuildAndroid.py --skip-shaders  keep Shaders/shaders.mobile.spv.pack
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ANDROID = ROOT / "Android"
ASSETS = ANDROID / "assets"          # gradle packs this folder into the apk, SDL_IOFromFile reads it
MANIFEST = ROOT / "Web" / "assets.txt"  # same gameplay set as the web build
IMAGE_EXTENSIONS = {".png", ".jpg", ".jpeg", ".tga", ".bmp"}
AUDIO_SOURCE_EXTENSIONS = {".wav", ".ogg", ".mp3", ".flac"}
MESH_SOURCE_EXTENSIONS = {".gltf", ".glb", ".bin", ".fbx", ".obj"}
SHADER_PACK = "Shaders/shaders.mobile.spv.pack"
ACTIVITY = "com.cengine.game/.CEngineActivity"


def Fail(message):
    print("[BuildAndroid] " + message)
    sys.exit(1)


def FindAdb():
    found = shutil.which("adb")
    if found: return found
    sdk = os.environ.get("ANDROID_HOME", "")
    candidate = Path(sdk) / "platform-tools" / ("adb.exe" if os.name == "nt" else "adb")
    if candidate.exists(): return str(candidate)
    Fail("adb not found, add Android SDK platform-tools to PATH")


def Run(args, cwd=ROOT):
    print("[BuildAndroid] " + " ".join(str(a) for a in args))
    if subprocess.call([str(a) for a in args], cwd=str(cwd)) != 0:
        Fail("command failed")


def ManifestFiles():
    for line in MANIFEST.read_text(encoding="utf-8").splitlines():
        entry = line.strip()
        if not entry or entry.startswith("#"):
            continue
        if entry.startswith("stream "):
            entry = entry[len("stream "):].strip() # no download size limit on a device, ship it in the apk
        path = ROOT / entry
        if path.is_dir():
            yield from (p for p in sorted(path.rglob("*")) if p.is_file())
        elif path.is_file():
            yield path
        else:
            print("[BuildAndroid] missing, skipped: " + entry)


def StageAssets():
    staged = set()
    files = list(ManifestFiles()) + [ROOT / SHADER_PACK]
    for src in files:
        if not src.exists():
            Fail("missing " + str(src))
        ext = src.suffix.lower()
        if ext in MESH_SOURCE_EXTENSIONS and src.with_suffix(".abm").exists():
            continue # the game loads the baked .abm, it imports nothing
        if ext == ".basis" and not src.name.endswith(".m.basis"):
            continue # the desktop variant (UASTC), the phone loads the XUASTC 8x8 .m.basis written next to it
        if ext in IMAGE_EXTENSIONS and src.with_name(src.stem + ".m.basis").exists():
            continue # BAKE_ASSETS loads the .m.basis
        if ext in AUDIO_SOURCE_EXTENSIONS and src.with_suffix(".qoa").exists():
            continue # BAKE_ASSETS loads the .qoa
        dst = ASSETS / src.relative_to(ROOT)
        staged.add(dst)
        if dst.exists() and dst.stat().st_mtime >= src.stat().st_mtime:
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
    for old in [p for p in ASSETS.rglob("*") if p.is_file() and p not in staged]:
        old.unlink()
    total = sum(p.stat().st_size for p in staged)
    print("[BuildAndroid] staged {} assets, {:.0f} MB".format(len(staged), total / 1048576))


def main():
    parser = argparse.ArgumentParser(description="Build the CEngine android apk")
    parser.add_argument("--release", action="store_true", help="assembleRelease (unsigned) instead of assembleDebug")
    parser.add_argument("--skip-shaders", action="store_true", help="keep the current " + SHADER_PACK)
    parser.add_argument("--game", action="store_true", help="game build without the editor (CENGINE_GAME)")
    parser.add_argument("--dev", action="store_true", help="game build with the developer panel")
    parser.add_argument("--install", action="store_true", help="adb install and start the app")
    for flag in ("--name", "--version", "--company", "--package", "--scene", "--icon-res"):
        parser.add_argument(flag, help="published game setting, see Build/Publish.py")
    args = parser.parse_args()

    for var in ("ANDROID_HOME", "JAVA_HOME"):
        if not os.environ.get(var):
            Fail(var + " is not set, see Android/HowToBuildAndroid.md")

    if not args.skip_shaders:
        Run([sys.executable, "Shaders/CompileShaders.py", "--mobile", "--format", "spv"])
    StageAssets()

    gradlew = ANDROID / ("gradlew.bat" if os.name == "nt" else "gradlew")
    task = "assembleRelease" if args.release else "assembleDebug"
    props = {"appName": args.name, "appVersion": args.version, "appCompany": args.company, "appId": args.package,
             "gameScene": args.scene, "iconRes": args.icon_res}
    Run([gradlew, task, *(["-PgameBuild"] if args.game else []), *(["-PgameDev"] if args.dev else []),
         *("-P{}={}".format(key, value) for key, value in props.items() if value)], cwd=ANDROID)

    flavor = "release" if args.release else "debug"
    apk = next((ANDROID / "app" / "build" / "outputs" / "apk" / flavor).glob("*.apk"), None)
    if apk is None:
        Fail("apk not found")
    print("[BuildAndroid] " + str(apk))

    if args.install:
        Run([FindAdb(), "install", "-r", apk])
        activity = args.package + "/com.cengine.game.CEngineActivity" if args.package else ACTIVITY
        Run([FindAdb(), "shell", "am", "start", "-n", activity])
        print("[BuildAndroid] logs: adb logcat -s SDL SDL/APP")


if __name__ == "__main__":
    main()
