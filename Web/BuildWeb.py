"""Builds the browser version of the game and optionally publishes it to a static site repository.

    python Web/BuildWeb.py                         build Build/WebGame, stage the site in Build/WebGame/Site
    python Web/BuildWeb.py --editor                the engine with its editor instead (Build/Web)
    python Web/BuildWeb.py --serve                 ... and serve the staged site on http://localhost:8000/
    python Web/BuildWeb.py --publish C:/benanil.github.io --push
                                                   ... and copy it to <repo>/cengine, commit and push
    python Web/BuildWeb.py --debug                 Build/WebGameDbg: source maps + engine logging
    python Web/BuildWeb.py --mobile                Build/WebMobileGame: IS_MOBILE engine and shaders, Low preset,
                                                   touch controls, published to <repo>/cenginemobile
    python Web/BuildWeb.py --both --publish ...    desktop and mobile, one after the other
    python Web/BuildWeb.py --both --publish --push
Steps: WGSL shader pack (Shaders/CompileShaders.py --format wgsl), staged assets, emcmake configure, cmake build,
then the staged site.
Assets: the Web/assets.txt paths are copied to Build/WebAssets with textures at half size: .basis files
go through Web/Tools/HalveBasis.cpp (built here with clang++), png/jpg through Pillow, and an image next
to a same named .basis is dropped (the engine loads the .basis). Icons keep their size.
Site: index.html, CEngine.js, CEngine.wasm, coi-serviceworker.js and CEngine.data split
into parts under GitHub's 100MB file limit (Web/shell.html joins them in the browser).
Needs the Emscripten SDK, found through EMSDK or at C:/emsdk.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WEB = ROOT / "Web"
WEB_ASSETS = ROOT / "Build" / "WebAssets"
# --publish mirrors WEB_ASSETS here in the site repository: the staged (half size, baked) Web/assets.txt files,
# which git does not have. CI checks this folder out and builds from it with --assets
SITE_ASSETS_FOLDER = "cengine-assets"
WEB_SCENE = "Assets/Scenes/Terrain.scene" # the scene the web build opens, EditorInit in Source/Editor/Editor.c
HALVE_TOOL = ROOT / "Build" / "WebTools" / ("HalveBasis.exe" if os.name == "nt" else "HalveBasis")
IMAGE_EXTENSIONS = (".png", ".jpg", ".jpeg")
AUDIO_SOURCE_EXTENSIONS = {".wav", ".ogg", ".mp3"}
MESH_SOURCE_EXTENSIONS = {".gltf", ".glb", ".bin", ".fbx", ".obj"}
SKIP_EXTENSIONS = (".psd",)
FULL_SIZE_FOLDERS = ("Assets/Icons/",)
BASIS_SOURCES = [
    "encoder/basisu_enc.cpp", "encoder/basisu_comp.cpp", "encoder/basisu_frontend.cpp", "encoder/basisu_backend.cpp",
    "encoder/basisu_basis_file.cpp", "encoder/basisu_etc.cpp", "encoder/basisu_gpu_texture.cpp", "encoder/basisu_pvrtc1_4.cpp",
    "encoder/basisu_resampler.cpp", "encoder/basisu_resample_filters.cpp", "encoder/basisu_ssim.cpp", "encoder/basisu_uastc_enc.cpp",
    "encoder/basisu_astc_ldr_common.cpp", "encoder/basisu_astc_ldr_encode.cpp", "encoder/basisu_astc_ldr_fencode.cpp",
    "encoder/basisu_astc_hdr_common.cpp", "encoder/basisu_astc_hdr_6x6_enc.cpp", "encoder/basisu_uastc_hdr_4x4_enc.cpp",
    "encoder/basisu_bc7enc.cpp", "encoder/basisu_xbc7_encode.cpp", "encoder/basisu_kernels_sse.cpp", "encoder/basisu_tinyexr.cpp",
    "encoder/jpgd.cpp", "encoder/pvpngreader.cpp", "encoder/basisu_opencl.cpp", "transcoder/basisu_transcoder.cpp",
    "encoder/3rdparty/android_astc_decomp.cpp",
]


def Fail(message: str) -> None:
    print("[BuildWeb] error: " + message)
    sys.exit(1)


def Run(args, cwd=ROOT, env=None) -> None:
    print("[BuildWeb] " + " ".join(str(a) for a in args))
    if subprocess.call([str(a) for a in args], cwd=str(cwd), env=env) != 0:
        Fail("command failed: " + str(args[0]))


def EmscriptenEnv():
    emsdk = Path(os.environ.get("EMSDK", "C:/emsdk"))
    emscripten = emsdk / "upstream" / "emscripten"
    if not (emscripten / "emcc.py").exists():
        Fail("Emscripten SDK not found at {} (set EMSDK)".format(emsdk))
    env = os.environ.copy()
    env["EMSDK"] = str(emsdk)
    env["PATH"] = os.pathsep.join([str(emsdk), str(emscripten), env.get("PATH", "")])
    env.pop("NoDefaultCurrentDirectoryInExePath", None)
    # the .py entry points: subprocess can't start the .bat wrappers on windows
    tool = lambda name: [sys.executable, str(emscripten / (name + ".py"))]
    return env, tool


def EnsureSdlPatch() -> None:
    # Extern/patches/SDL3-webgpu.patch: CEngine fixes for SDL's experimental WebGPU backend, kept out of
    # the submodule. applied here once, a fresh checkout or an SDL update gets it back
    sdl = ROOT / "Extern" / "SDL3"
    patch = ROOT / "Extern" / "patches" / "SDL3-webgpu.patch"
    applied = subprocess.call(["git", "-C", str(sdl), "apply", "--reverse", "--check", str(patch)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0
    if applied:
        return
    print("[BuildWeb] applying " + patch.name)
    if subprocess.call(["git", "-C", str(sdl), "apply", str(patch)]) != 0:
        Fail("{} does not apply to Extern/SDL3, the SDL version changed: update the patch".format(patch.name))


def BuildHalveTool() -> None:
    source = WEB / "Tools" / "HalveBasis.cpp"
    if HALVE_TOOL.exists() and HALVE_TOOL.stat().st_mtime > source.stat().st_mtime:
        return
    clang = shutil.which("clang++") or "C:/Program Files/LLVM/bin/clang++.exe"
    basis = ROOT / "Extern" / "basis_universal"
    HALVE_TOOL.parent.mkdir(parents=True, exist_ok=True)
    Run([clang, "-std=c++17", "-O2", "-msse4.1", "-DNOMINMAX", "-DBASISU_SUPPORT_ZSTD=0", "-DBASISD_SUPPORT_KTX2_ZSTD=0",
         "-DBASISU_SUPPORT_SSE=1", "-I" + str(basis), "-I" + str(basis / "encoder"), "-I" + str(basis / "transcoder"),
         "-Wno-everything", source, *[basis / s for s in BASIS_SOURCES], "-o", HALVE_TOOL])


# --allow-missing: manifest entries that do not exist only warn (CI: baked *.basis, *.abm, *.qoa are not in git)
ALLOW_MISSING = [False]
STREAM_MARKER = "web_stream.ready" # written into every streamed folder, Source/Terrain/TerrainFoliage.c waits for it


def ManifestEntries():
    """(path, streamed) for every Web/assets.txt line. streamed: "stream <path>", fetched after startup"""
    entries = []
    for line in (WEB / "assets.txt").read_text(encoding="utf-8").splitlines():
        entry = line.strip()
        if not entry or entry.startswith("#"):
            continue
        streamed = entry.startswith("stream ")
        entries.append((entry[len("stream "):].strip() if streamed else entry, streamed))
    return entries


def ManifestFiles():
    files = []
    for entry, _ in ManifestEntries():
        path = ROOT / entry
        if path.is_dir():
            files += [p for p in sorted(path.rglob("*")) if p.is_file()]
        elif path.is_file():
            files.append(path)
        elif ALLOW_MISSING[0]:
            print("[BuildWeb] warning: Web/assets.txt entry does not exist, skipped: " + entry)
        else:
            Fail("Web/assets.txt entry does not exist: " + entry)
    return [f for f in files if f.suffix.lower() not in SKIP_EXTENSIONS]


def HalveImage(src: Path, dst: Path) -> None:
    from PIL import Image
    with Image.open(src) as image:
        if image.mode == "P":
            image = image.convert("RGBA")
        half = image.resize((max(1, image.width // 2), max(1, image.height // 2)), Image.LANCZOS)
        if src.suffix.lower() == ".png":
            half.save(dst, optimize=True)
        else:
            half.convert("RGB").save(dst, quality=90)


def StageAssets() -> None:
    staged = set()
    basisJobs = []
    for src in ManifestFiles():
        rel = src.relative_to(ROOT).as_posix()
        ext = src.suffix.lower()
        if ext in MESH_SOURCE_EXTENSIONS and src.with_suffix(".abm").exists():
            continue # the game loads the baked .abm, it imports nothing
        if ext == ".basis" and not src.name.endswith(".m.basis"):
            continue # the desktop variant (UASTC), the web build loads the XUASTC 8x8 .m.basis written next to it
        if ext in IMAGE_EXTENSIONS and src.with_name(src.stem + ".m.basis").exists():
            continue # the engine loads the .m.basis, the source image would only cost download
        if ext in AUDIO_SOURCE_EXTENSIONS and src.with_suffix(".qoa").exists():
            continue # BAKE_ASSETS: the web build loads the .qoa only
        if ext in AUDIO_SOURCE_EXTENSIONS:
            print("[BuildWeb] warning: no .qoa, silent on web (the desktop engine writes it when it loads the sound): " + rel)
            continue
        dst = WEB_ASSETS / rel
        staged.add(dst)
        if dst.exists() and dst.stat().st_mtime >= src.stat().st_mtime:
            continue
        dst.parent.mkdir(parents=True, exist_ok=True)
        fullSize = any(rel.startswith(folder) for folder in FULL_SIZE_FOLDERS)
        if ext in IMAGE_EXTENSIONS and not fullSize:
            HalveImage(src, dst)
        else:
            shutil.copy2(src, dst)

    if basisJobs:
        BuildHalveTool()
        listFile = HALVE_TOOL.parent / "halve.txt"
        listFile.write_text("\n".join("{}|{}".format(s, d) for s, d in basisJobs) + "\n", encoding="utf-8")
        print("[BuildWeb] halving {} basis textures".format(len(basisJobs)))
        Run([HALVE_TOOL, listFile])

    for entry, streamed in ManifestEntries():
        if streamed and (ROOT / entry).is_dir():
            marker = WEB_ASSETS / entry / STREAM_MARKER
            marker.parent.mkdir(parents=True, exist_ok=True)
            marker.write_text("streamed\n")
            staged.add(marker)

    for old in [p for p in WEB_ASSETS.rglob("*") if p.is_file() and p not in staged]:
        old.unlink() # dropped from the manifest, folders are packed whole
    total = sum(p.stat().st_size for p in staged)
    print("[BuildWeb] staged {} assets, {:.0f} MB".format(len(staged), total / 1048576))


def Build(debug: bool, mobile: bool, skipShaders: bool, env, tool, game: bool, defines=()) -> Path:
    # the mobile build compiles its own wgsl variants through cmake (CENGINE_MOBILE, MobileShaders target)
    if not skipShaders and not mobile:
        Run([sys.executable, "Shaders/CompileShaders.py", "--format", "wgsl"])

    buildDir = ROOT / "Build" / ("Web" + ("Mobile" if mobile else "") + ("Game" if game else "") + ("Dbg" if debug else ""))
    if not (buildDir / "build.ninja").exists():
        configure = [*tool("emcmake"), "cmake", "-S", ".", "-B", buildDir, "-G", "Ninja",
                     "-DCENGINE_MOBILE=" + ("ON" if mobile else "OFF"),
                     "-DCENGINE_GAME=" + ("ON" if game else "OFF")]
        if debug:
            flags = "-gsource-map -DAX_ENABLE_LOGGING"
            configure += ["-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DCMAKE_C_FLAGS=" + flags, "-DCMAKE_CXX_FLAGS=" + flags,
                          "-DCMAKE_EXE_LINKER_FLAGS=-gsource-map -sASSERTIONS=1"]
        else:
            configure += ["-DCMAKE_BUILD_TYPE=Release"]
        Run(configure, env=env)
    Run(["cmake", "-S", ".", "-B", buildDir, "-DCENGINE_WEB_ASSET_ROOT=" + WEB_ASSETS.as_posix(), *defines], env=env)

    outputDir = buildDir / ("RelWithDebInfo" if debug else "Release")
    html = outputDir / "CEngine.html"
    if html.exists():
        html.unlink() # relinks, which repacks CEngine.data: cmake does not track the staged asset files
    Run(["cmake", "--build", buildDir, "--parallel"], env=env)
    return outputDir


def PackStream(site: Path, env) -> None:
    # the "stream" entries become CEngine.stream.data + CEngine.stream.js, which shell.html loads after main starts
    streamed = [entry for entry, s in ManifestEntries() if s]
    if not streamed:
        return
    packager = Path(env["EMSDK"]) / "upstream" / "emscripten" / "tools" / "file_packager.py"
    args = [sys.executable, str(packager), str(site / "CEngine.stream.data"), "--js-output=" + str(site / "CEngine.stream.js")]
    for entry in streamed:
        args += ["--preload", "{}@/{}".format((WEB_ASSETS / entry).as_posix(), entry)]
    Run(args, env=env)
    size = (site / "CEngine.stream.data").stat().st_size
    if size > 95 * 1024 * 1024:
        Fail("CEngine.stream.data is {:.0f} MB, GitHub Pages rejects files over 100 MB: stream less".format(size / 1048576))


def StageSite(outputDir: Path, partMB: int, mobile: bool, game: bool, name=None) -> Path:
    site = outputDir.parent / "Site"
    site.mkdir(parents=True, exist_ok=True)
    for old in site.iterdir(): # files only, a server may be running in this folder
        if old.is_file():
            old.unlink()

    for name in ("CEngine.js", "CEngine.wasm"):
        if not (outputDir / name).exists():
            Fail("missing build output " + name)
        shutil.copy2(outputDir / name, site / name)
    html = (outputDir / "CEngine.html").read_text(encoding="utf-8")
    if mobile: # shell.html hides the keyboard help panel when this is set, the engine draws the touch controls
        html = html.replace("</head>", "<script>window.CENGINE_MOBILE=1</script></head>", 1)
    if game and (ROOT / "Source" / "Game" / "GameplayModule.c").exists(): # it has its own menu and key settings
        html = html.replace("</head>", "<script>window.CENGINE_GAME=1</script></head>", 1)
    if name:
        html = html.replace("<title>C Engine</title>", "<title>{}</title>".format(name), 1)
    (site / "index.html").write_text(html, encoding="utf-8")
    shutil.copy2(WEB / "coi-serviceworker.js", site / "coi-serviceworker.js")

    data = (outputDir / "CEngine.data").read_bytes()
    partSize = partMB * 1024 * 1024
    parts = []
    # named by content: a cached part of an older build can never be joined with this build's list
    dataHash = hashlib.sha1(data).hexdigest()[:12]
    for i, offset in enumerate(range(0, len(data), partSize)):
        name = "CEngine.data.{}.part{:03d}".format(dataHash, i)
        (site / name).write_bytes(data[offset:offset + partSize])
        parts.append(name)
    (site / "CEngine.data.parts.json").write_text(json.dumps({"size": len(data), "parts": parts}, indent=1))

    total = sum(f.stat().st_size for f in site.iterdir())
    print("[BuildWeb] staged {} ({} data parts, {:.0f} MB)".format(site, len(parts), total / 1048576))
    return site


def StampVersion(site: Path) -> None:
    # Web/shell.html adds this as ?v= to every file it loads, see CENGINE_VERSION there
    digest = hashlib.sha1()
    for f in sorted(site.iterdir()):
        if f.is_file() and f.name != "index.html":
            digest.update(f.name.encode("utf-8"))
            digest.update(f.read_bytes())
    version = digest.hexdigest()[:12]
    index = site / "index.html"
    html = index.read_text(encoding="utf-8")
    if html.count("__CENGINE_VERSION__") != 1:
        Fail("index.html has no single __CENGINE_VERSION__ token, see Web/shell.html")
    index.write_text(html.replace("__CENGINE_VERSION__", version), encoding="utf-8")
    # the page compares this with its own version, a cached page of an older build reloads itself
    listPath = site / "CEngine.data.parts.json"
    partList = json.loads(listPath.read_text())
    partList["version"] = version
    listPath.write_text(json.dumps(partList, indent=1))
    print("[BuildWeb] site version {}".format(version))


def Publish(site: Path, repo: Path, folder: str, push: bool) -> None:
    if not (repo / ".git").exists():
        Fail("{} is not a git repository".format(repo))
    target = repo / folder
    if target.exists():
        shutil.rmtree(target)
    shutil.copytree(site, target)

    # built from the mirror itself (--assets), nothing to copy back
    assets = repo / SITE_ASSETS_FOLDER
    if assets.resolve() != WEB_ASSETS.resolve():
        if assets.exists():
            shutil.rmtree(assets)
        shutil.copytree(WEB_ASSETS, assets)

    Run(["git", "-C", repo, "add", "-A", folder, SITE_ASSETS_FOLDER])
    if subprocess.call(["git", "-C", str(repo), "diff", "--cached", "--quiet"]) == 0:
        print("[BuildWeb] {} is already up to date".format(target))
    else:
        Run(["git", "-C", repo, "commit", "-m", "Update CEngine web build"])
    if push:
        Run(["git", "-C", repo, "push"])
    print("[BuildWeb] published to {}".format(target))


def main() -> int:
    parser = argparse.ArgumentParser(description="Build and publish the CEngine web build")
    parser.add_argument("--debug", action="store_true", help="source maps and engine logging (Build/Web[Mobile]GameDbg)")
    parser.add_argument("--skip-shaders", action="store_true", help="keep the current Shaders/shaders.wgsl.pack")
    parser.add_argument("--part-mb", type=int, default=45, help="data part size, GitHub warns over 50MB and rejects over 100MB")
    parser.add_argument("--serve", action="store_true", help="serve the staged site on localhost:8000")
    parser.add_argument("--publish", type=Path, nargs="?", const=ROOT.parent / "benanil.github.io",
                        help="static site git repository to copy the build into, default: benanil.github.io next to this repository")
    parser.add_argument("--mobile", action="store_true", help="IS_MOBILE build with touch controls (Build/WebMobileGame)")
    kind = parser.add_mutually_exclusive_group()
    kind.add_argument("--game", action="store_true", help="game build without the editor (CENGINE_GAME, Build/Web[Mobile]Game), the default")
    kind.add_argument("--editor", action="store_true", help="the engine with its editor (Build/Web[Mobile])")
    parser.add_argument("--both", action="store_true", help="build and publish the desktop and the mobile site")
    parser.add_argument("--folder", help="folder inside the site repository, default cengine or cenginemobile")
    parser.add_argument("--push", action="store_true", help="git push the site repository after committing")
    parser.add_argument("--assets", type=Path, help="build from already staged assets, e.g. <site repo>/" + SITE_ASSETS_FOLDER + " in CI, instead of staging Assets/")
    parser.add_argument("--allow-missing", action="store_true", help="skip Web/assets.txt entries that do not exist (CI, baked assets are not in git)")
    parser.add_argument("--name", help="game name: page title and save folder")
    parser.add_argument("--define", action="append", default=[], help="NAME=VALUE passed to cmake, repeat for several")
    args = parser.parse_args()
    ALLOW_MISSING[0] = args.allow_missing

    env, tool = EmscriptenEnv()
    EnsureSdlPatch()
    if args.assets:
        global WEB_ASSETS
        WEB_ASSETS = args.assets.resolve()
        if not WEB_ASSETS.is_dir():
            Fail("--assets folder does not exist: {}".format(WEB_ASSETS))
        print("[BuildWeb] using staged assets from {}".format(WEB_ASSETS))
    else:
        # broken references in the shipped scene only warn: the engine falls back to default textures and skips meshes
        if subprocess.call([sys.executable, str(ROOT / "Build" / "AssetRefs.py"), WEB_SCENE]) != 0:
            print("[BuildWeb] warning: {} references missing files, see above".format(WEB_SCENE))
        StageAssets()
    variants = [False, True] if args.both else [args.mobile]
    sites = []
    for mobile in variants:
        outputDir = Build(args.debug, mobile, args.skip_shaders, env, tool, not args.editor,
                          ["-D" + define for define in args.define])
        site = StageSite(outputDir, args.part_mb, mobile, not args.editor, args.name)
        PackStream(site, env)
        StampVersion(site)
        sites.append(site)
        if args.publish:
            folder = args.folder if args.folder and not args.both else ("cenginemobile" if mobile else "cengine")
            Publish(site, args.publish.resolve(), folder, args.push)
    if args.serve:
        Run([sys.executable, WEB / "serve.py", sites[-1], "8000"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
