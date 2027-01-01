"""Publishes CEngine. Two kinds:

    game    the shipped game: CENGINE_GAME build (no editor, no importers), only the baked assets listed in
            Web/assets.txt, the shader pack of the platform. cross platform
    engine  the editor: the full desktop build with every asset, headers and the gameplay template

    python Build/Publish.py game --platform windows                 Build/Publish/Game-Windows
    python Build/Publish.py game --platform web --platform android  one after the other
    python Build/Publish.py game --platform web-mobile --out D:/out
    python Build/Publish.py engine                                  Build/Publish/Engine-Windows
    python Build/Publish.py game --name Greendeep --version 1.0.0 --zip

Game settings (all optional): --name --version --company --package --logo --scene --dev --zip. With --name the exe, apk,
window title, save folder and output folder <Name>-<Platform> carry the game name.
--dev keeps the developer panel (F1) in the game, the folder is named <Name>-<Platform>-Dev.
--logo is a square image (png, jpg, bmp, tga, webp, gif, tif, ico; 512 or more, needs Pillow): exe icon, android launcher icon and web favicon come from it.

Platforms: windows, web, web-mobile, android. The editor Publish window runs this script.
Assets must be baked by the desktop engine first (Cache/RuntimeImages, .abm, .basis, .qoa): nothing is baked
by the game. a missing manifest entry only warns, Source/Game is a private clone.
The last line of a successful run is "[Publish] done <folder>".
"""
import argparse
import functools
import hashlib
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

print = functools.partial(print, flush=True)

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "Web" / "assets.txt"
OUT_ROOT = ROOT / "Build" / "Publish"
IMAGE_EXTENSIONS = {".png", ".jpg", ".jpeg", ".tga", ".bmp"}
AUDIO_SOURCE_EXTENSIONS = {".wav", ".ogg", ".mp3", ".flac"}
MESH_SOURCE_EXTENSIONS = {".gltf", ".glb", ".bin", ".fbx", ".obj"}
LOGO_EXTENSIONS = (".png", ".jpg", ".jpeg", ".bmp", ".tga", ".webp", ".gif", ".tif", ".tiff", ".ico")
GAME_PLATFORMS = ("windows", "web", "web-mobile", "android")
DEFAULT_SCENE = "Assets/Scenes/Terrain.scene" # CENGINE_GAME_SCENE of CMakeLists.txt
# these end up in file names, cmake, C strings and gradle properties: plain characters only
SETTING_RULES = {
    "name":    (r"[A-Za-z0-9](?:[A-Za-z0-9 _-]{0,40}[A-Za-z0-9])?", "letters, digits, space, - and _"),
    "company": (r"[A-Za-z0-9](?:[A-Za-z0-9 _-]{0,40}[A-Za-z0-9])?", "letters, digits, space, - and _"),
    "version": (r"\d{1,3}\.\d{1,2}\.\d{1,2}", "three numbers like 1.0.0"),
    "package": (r"[A-Za-z]\w*(?:\.[A-Za-z]\w*)+", "a reverse domain like com.studio.game"),
}
ENGINE_FOLDERS = ("Assets", "Languages", "Include", "Math", "Docs", "Source/Gameplay")


def Fail(message: str) -> None:
    print("[Publish] error: " + message)
    sys.exit(1)


def Run(args, cwd=ROOT, env=None) -> None:
    print("[Publish] " + " ".join(str(a) for a in args))
    if subprocess.call([str(a) for a in args], cwd=str(cwd), env=env) != 0:
        Fail("command failed")


def ManifestFiles(desktop=False):
    """every file of Web/assets.txt, folders expanded, "stream" entries included (a game on disk has no download size).
    desktop: a listed name.m.basis (android and web) stands for name.basis, the file a desktop game loads, and the
    ones inside listed folders are left out"""
    for line in MANIFEST.read_text(encoding="utf-8").splitlines():
        entry = line.strip()
        if not entry or entry.startswith("#"):
            continue
        if entry.startswith("stream "):
            entry = entry[len("stream "):].strip()
        if desktop and entry.endswith(".m.basis"):
            entry = entry[:-len(".m.basis")] + ".basis"
        path = ROOT / entry
        if path.is_dir():
            yield from (p for p in sorted(path.rglob("*")) if p.is_file() and not (desktop and p.name.endswith(".m.basis")))
        elif path.is_file():
            yield path
        else:
            print("[Publish] warning: manifest entry is missing, not packed: " + entry)


def SoundClips() -> set:
    """the clips Sounds.txt names, without extension and in lower case: the game loads <clip>.qoa"""
    text = (ROOT / "Assets" / "Audio" / "Sounds.txt").read_text(encoding="utf-8")
    return {(ROOT / clip).with_suffix("").as_posix().lower() for clip in re.findall(r"^clip\s+(\S+)", text, re.MULTILINE)}


def DesktopSkips(src: Path, clips: set) -> bool:
    """true for a manifest file a desktop game never opens. it is a BAKE_ASSETS build: textures come from .basis
    (next to the .abm or in Cache/RuntimeImages/Basis), meshes from .abm, sounds from the .qoa of a Sounds.txt clip"""
    ext = src.suffix.lower()
    if src.name.lower().endswith(".m.basis"): # the android and web variant
        return True
    if ext in IMAGE_EXTENSIONS or ext in MESH_SOURCE_EXTENSIONS:
        return True
    return ext == ".qoa" and src.with_suffix("").as_posix().lower() not in clips


def StageManifest(dest: Path, desktop=False) -> None:
    """copies the manifest assets to dest at the same relative paths. a png/jpg next to a .basis and a wav/ogg next
    to a .qoa stay behind, the game loads the baked file. desktop: see DesktopSkips, no source format is shipped"""
    count, total = 0, 0
    clips = SoundClips() if desktop else set()
    for clip in sorted(clips):
        if not Path(clip + ".qoa").exists():
            print("[Publish] warning: sound is not baked, open the editor once: " + clip)
    for src in ManifestFiles(desktop):
        ext = src.suffix.lower()
        if desktop and (ext in AUDIO_SOURCE_EXTENSIONS or DesktopSkips(src, clips)):
            continue
        if ext in MESH_SOURCE_EXTENSIONS and src.with_suffix(".abm").exists():
            continue # the game loads the baked .abm, it imports nothing
        if ext in IMAGE_EXTENSIONS and src.with_suffix(".basis").exists():
            continue
        if ext in AUDIO_SOURCE_EXTENSIONS and src.with_suffix(".qoa").exists():
            continue
        target = dest / src.relative_to(ROOT)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, target)
        count += 1
        total += src.stat().st_size
    print("[Publish] staged {} assets, {:.0f} MB".format(count, total / 1048576))


def FreshFolder(folder: Path) -> None:
    if folder.exists():
        shutil.rmtree(folder)
    folder.mkdir(parents=True)


def WindowsBuild(buildDir: Path, defines, exeName="CEngine") -> Path:
    """configures and builds a Release desktop exe in buildDir, returns the folder with <exeName>.exe"""
    sys.path.insert(0, str(ROOT / "Build"))
    import Compile  # vcvarsall, sdk and generator discovery of the normal build

    env = Compile.get_msvc_env() if platform.system() == "Windows" else Compile.choose_unix_compiler_env()
    buildDir.mkdir(parents=True, exist_ok=True)
    Run(["cmake", "-S", ".", "-B", buildDir, "-G", Compile.choose_generator(), "-DCMAKE_BUILD_TYPE=Release",
         "-DCENGINE_MOBILE=OFF", *defines], env=env)
    Run(["cmake", "--build", buildDir, "--config", "Release"], env=env)
    exeDir = buildDir / "Release"
    if not (exeDir / (exeName + ".exe")).is_file() and not (exeDir / exeName).is_file():
        Fail("no executable {} in {}".format(exeName, exeDir))
    return exeDir


def CopyRuntime(exeDir: Path, dest: Path, exeName="CEngine") -> None:
    """the libraries and the one executable: exes of earlier names stay in the build folder"""
    for item in exeDir.iterdir():
        if item.is_file() and (item.suffix.lower() in (".dll", ".so", ".dylib") or item.name in (exeName, exeName + ".exe")):
            shutil.copy2(item, dest / item.name)


def LogoImage(logo: str, size: int):
    """the logo scaled to size x size, a logo that is not square is centered on a transparent square"""
    from PIL import Image
    image = Image.open(ROOT / logo).convert("RGBA")
    side = max(image.size)
    square = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    square.paste(image, ((side - image.width) // 2, (side - image.height) // 2))
    return square.resize((size, size), Image.LANCZOS)


def LogoIco(logo: str, folder: Path) -> Path:
    """the exe icon. named by content: AppInfo.h changes with the logo, so info.rc is compiled again"""
    digest = hashlib.sha1((ROOT / logo).read_bytes()).hexdigest()[:12]
    ico = folder / "logo-{}.ico".format(digest)
    folder.mkdir(parents=True, exist_ok=True)
    LogoImage(logo, 256).save(ico, sizes=[(s, s) for s in (16, 24, 32, 48, 64, 128, 256)])
    return ico


def LogoAndroid(logo: str) -> Path:
    """launcher icons in a res folder that build.gradle lays over the default ones"""
    res = ROOT / "Android" / "app" / "build" / "logo-res"
    for density, size in (("mdpi", 48), ("hdpi", 72), ("xhdpi", 96), ("xxhdpi", 144), ("xxxhdpi", 192)):
        folder = res / ("mipmap-" + density)
        folder.mkdir(parents=True, exist_ok=True)
        LogoImage(logo, size).save(folder / "ic_launcher.png")
    return res


def AppDefines(args) -> list:
    """NAME=VALUE cmake definitions of the settings, all of them: the build folders cache the last values"""
    return ["CENGINE_APP_NAME=" + (args.name or ""), "CENGINE_APP_VERSION=" + (args.version or "0.1.0"),
            "CENGINE_APP_COMPANY=" + (args.company or ""), "CENGINE_GAME_SCENE=" + (args.scene or DEFAULT_SCENE),
            "CENGINE_DEV=" + ("ON" if args.dev else "OFF")]


def GameWindows(out: Path, args) -> Path:
    dest = out / "{}-Windows".format(args.name or "Game")
    exeName = args.name or "CEngine"
    Run([sys.executable, "Shaders/CompileShaders.py"])
    defines = ["CENGINE_GAME=ON", "CENGINE_BAKE_ASSETS=ON", "CENGINE_HOT_RELOAD=OFF", *AppDefines(args),
               "CENGINE_APP_ICON=" + (LogoIco(args.logo, ROOT / "Build" / "Game" / "Logo").as_posix() if args.logo else "")]
    exeDir = WindowsBuild(ROOT / "Build" / "Game", ["-D" + define for define in defines], exeName)
    FreshFolder(dest)
    CopyRuntime(exeDir, dest, exeName)
    (dest / "Shaders").mkdir()
    shutil.copy2(ROOT / "Shaders" / "shaders.spv.pack", dest / "Shaders" / "shaders.spv.pack")
    StageManifest(dest, desktop=True)
    return dest


def GameWeb(out: Path, mobile: bool, args) -> Path:
    dest = out / "{}-{}".format(args.name or "Game", "WebMobile" if mobile else "Web")
    command = [sys.executable, "Web/BuildWeb.py", "--game", *(["--mobile"] if mobile else [])]
    if args.name:
        command += ["--name", args.name]
    for define in AppDefines(args):
        command += ["--define", define]
    Run(command)
    site = ROOT / "Build" / ("WebMobileGame" if mobile else "WebGame") / "Site" # StageSite of BuildWeb.py
    if not site.exists():
        Fail("BuildWeb.py did not stage " + str(site))
    FreshFolder(dest)
    shutil.copytree(site, dest, dirs_exist_ok=True)
    if args.logo:
        LogoImage(args.logo, 192).save(dest / "favicon.png")
        index = dest / "index.html"
        html = index.read_text(encoding="utf-8").replace("</head>", '<link rel="icon" type="image/png" href="favicon.png"></head>', 1)
        index.write_text(html, encoding="utf-8")
    return dest


def PackageId(args):
    """com.<company>.<name> unless given, None keeps the id of build.gradle"""
    if args.package or not args.name:
        return args.package
    parts = [re.sub(r"[^a-z0-9]", "", text.lower()) for text in (args.company or "game", args.name)]
    return "com." + ".".join(part if part[:1].isalpha() else "a" + part for part in parts)


def GameAndroid(out: Path, args) -> Path:
    dest = out / "{}-Android".format(args.name or "Game")
    command = [sys.executable, "Android/BuildAndroid.py", "--game", "--release"]
    for flag, value in (("--name", args.name), ("--version", args.version), ("--company", args.company),
                        ("--package", PackageId(args)), ("--scene", args.scene)):
        if value:
            command += [flag, value]
    if args.dev:
        command.append("--dev")
    if args.logo:
        command += ["--icon-res", str(LogoAndroid(args.logo))]
    Run(command)
    apks = sorted((ROOT / "Android" / "app" / "build" / "outputs" / "apk" / "release").glob("*.apk"))
    if not apks:
        Fail("no release apk produced")
    FreshFolder(dest)
    for apk in apks:
        shutil.copy2(apk, dest / (apk.name.replace("app-release", args.name) if args.name else apk.name))
    return dest


def Engine(out: Path) -> Path:
    dest = out / "Engine-{}".format(platform.system())
    Run([sys.executable, "Shaders/CompileShaders.py"])
    exeDir = WindowsBuild(ROOT / "Build" / "Engine", ["-DCENGINE_GAME=OFF"])
    FreshFolder(dest)
    CopyRuntime(exeDir, dest)
    (dest / "Shaders").mkdir()
    for pack in sorted((ROOT / "Shaders").glob("*.pack")):
        shutil.copy2(pack, dest / "Shaders" / pack.name)
    for folder in ENGINE_FOLDERS:
        src = ROOT / folder
        if not src.exists():
            print("[Publish] warning: missing " + folder)
            continue
        shutil.copytree(src, dest / folder, dirs_exist_ok=True)
    if (ROOT / "Cache" / "RuntimeImages").exists():
        shutil.copytree(ROOT / "Cache" / "RuntimeImages", dest / "Cache" / "RuntimeImages", dirs_exist_ok=True)
    return dest


def Have(tool: str) -> bool:
    return shutil.which(tool) is not None


def Preflight(kind: str, targets, logo=None) -> None:
    """checks everything the publish needs before it builds anything. every missing piece is printed as
    MISSING|<name>|<download url>|<what to do> (the editor Publish window turns these into buttons), exit code 3.
    nothing is downloaded behind your back: install what is listed and run it again"""
    missing = []

    def Need(name: str, url: str, note: str) -> None:
        missing.append((name, url, note))

    desktop = kind == "engine" or "windows" in targets
    if not Have("cmake"):
        Need("CMake", "https://cmake.org/download/", "install and tick 'add to PATH'")
    if not Have("ninja"):
        Need("Ninja", "https://github.com/ninja-build/ninja/releases", "unzip ninja.exe to a folder on PATH, or: winget install Ninja-build.Ninja")
    if not (ROOT / "Extern" / "SDL3" / "CMakeLists.txt").exists() or not (ROOT / "Extern" / "box3d" / "CMakeLists.txt").exists():
        Need("Git submodules (SDL3, box3d)", "https://git-scm.com/downloads", "run: git submodule update --init --recursive")
    if not (ROOT / "Shaders" / "Build" / "dxc.exe").exists() and platform.system() == "Windows":
        Need("DirectX Shader Compiler (dxc.exe)", "https://github.com/microsoft/DirectXShaderCompiler/releases", "put dxc.exe and dxil.dll into Shaders/Build")
    if desktop and platform.system() == "Windows":
        sys.path.insert(0, str(ROOT / "Build"))
        try:
            import Compile
            Compile.find_vcvarsall()
        except (SystemExit, Exception):
            Need("Visual Studio Build Tools (MSVC + Windows SDK)", "https://visualstudio.microsoft.com/downloads/",
                 "install the 'Desktop development with C++' workload")
    if "web" in targets or "web-mobile" in targets:
        import os
        emsdk = Path(os.environ.get("EMSDK", "C:/emsdk"))
        if not (emsdk / "upstream" / "emscripten").exists():
            Need("Emscripten SDK", "https://emscripten.org/docs/getting_started/downloads.html", "install to C:/emsdk or set EMSDK, then: emsdk install latest && emsdk activate latest")
        if not Have("clang++") and not Path("C:/Program Files/LLVM/bin/clang++.exe").exists():
            Need("LLVM clang++", "https://github.com/llvm/llvm-project/releases", "needed once to build the texture halving tool")
        try:
            import PIL  # noqa: F401
        except ImportError:
            Need("Pillow (python)", "https://pypi.org/project/pillow/", "run: python -m pip install pillow")
    if "android" in targets:
        import os
        sdk = os.environ.get("ANDROID_HOME")
        if not sdk or not Path(sdk).exists():
            Need("Android SDK", "https://developer.android.com/studio", "install Android Studio, SDK platform 36, set ANDROID_HOME")
        elif not (Path(sdk) / "ndk" / "28.2.13676358").exists():
            Need("Android NDK 28.2.13676358", "https://developer.android.com/studio", "Android Studio > SDK Manager > SDK Tools > NDK (Side by side)")
        if not os.environ.get("JAVA_HOME") or not Path(os.environ["JAVA_HOME"]).exists():
            Need("JDK 17", "https://adoptium.net/temurin/releases/?version=17", "install and set JAVA_HOME")
    if logo and not any(name == "Pillow (python)" for name, _, _ in missing):
        try:
            import PIL  # noqa: F401
        except ImportError:
            Need("Pillow (python)", "https://pypi.org/project/pillow/", "needed for the logo, run: python -m pip install pillow")
    if kind == "game" and not MANIFEST.exists():
        Need("Web/assets.txt", "", "the game asset manifest is missing from the repository")
    if desktop and not (ROOT / "Extern" / "steamaudio" / "include" / "phonon.h").exists():
        print("[Publish] note: the first desktop build downloads Steam Audio (~180 MB), internet is needed once")

    for name, url, note in missing:
        print("MISSING|{}|{}|{}".format(name, url, note))
    if missing:
        print("[Publish] error: {} missing dependenc{}, install them and run again".format(len(missing), "y" if len(missing) == 1 else "ies"))
        sys.exit(3)


def main() -> None:
    parser = argparse.ArgumentParser(description="Publish the CEngine game or the engine")
    parser.add_argument("kind", choices=("game", "engine"))
    parser.add_argument("--platform", action="append", choices=GAME_PLATFORMS, help="game only, repeat for several, default windows")
    parser.add_argument("--out", type=Path, default=OUT_ROOT, help="folder that receives Game-<platform> / Engine-<os>")
    for flag in ("--name", "--version", "--company", "--package", "--logo", "--scene"):
        parser.add_argument(flag, help="game only")
    parser.add_argument("--dev", action="store_true", help="game only, with the developer panel (F1)")
    parser.add_argument("--zip", action="store_true", help="game only, also write <folder>.zip")
    args = parser.parse_args()
    for key, (pattern, meaning) in SETTING_RULES.items():
        value = getattr(args, key)
        if value and not re.fullmatch(pattern, value):
            Fail("{} '{}' is not valid, use {}".format(key, value, meaning))
    for key in ("logo", "scene"):
        value = getattr(args, key)
        if value and not (ROOT / value).is_file():
            Fail("{} file not found: {}".format(key, value))
    if args.logo and Path(args.logo).suffix.lower() not in LOGO_EXTENSIONS:
        Fail("logo has to be one of " + " ".join(LOGO_EXTENSIONS))
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    Preflight(args.kind, args.platform or ["windows"], args.kind == "game" and args.logo)

    if args.kind == "engine":
        print("[Publish] done " + str(Engine(out)))
        return

    for target in args.platform or ["windows"]:
        print("[Publish] game / " + target)
        if target == "windows":
            folder = GameWindows(out, args)
        elif target == "web":
            folder = GameWeb(out, False, args)
        elif target == "web-mobile":
            folder = GameWeb(out, True, args)
        else:
            folder = GameAndroid(out, args)
        if args.dev: # never mistaken for the release build
            marked = folder.with_name(folder.name + "-Dev")
            if marked.exists():
                shutil.rmtree(marked)
            folder = folder.rename(marked)
        if args.zip:
            print("[Publish] zipped " + shutil.make_archive(str(folder), "zip", folder.parent, folder.name))
        print("[Publish] done " + str(folder))


if __name__ == "__main__":
    main()
