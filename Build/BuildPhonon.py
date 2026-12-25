#!/usr/bin/env python3
"""Builds a small phonon (Steam Audio) from source and installs it into Extern/steamaudio (Windows x64).

The prebuilt phonon.dll of the SDK is ~53 MB, mostly Embree, IPP and the GPU backends. CEngine traces acoustic
rays with Box3D (Source/Audio/AudioSteam.c), so all of those are turned off here: ~7 MB.
Run after CMake has downloaded the SDK once. Needs git, cmake, python and Visual Studio 2022.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

VERSION = "4.8.1"  # keep in sync with STEAMAUDIO_VERSION in CMakeLists.txt
ROOT = Path(__file__).resolve().parent.parent
# outside the project: thousands of third party files that editors should not index
WORK = Path(tempfile.gettempdir()) / f"cengine-phonon-{VERSION}"
CORE = WORK / "core"
GENERATOR = ["-G", "Visual Studio 17 2022", "-A", "x64"]
# the dependencies declare cmake_minimum_required versions that CMake 4 rejects
ENV = dict(os.environ, CMAKE_POLICY_VERSION_MINIMUM="3.5")


def run(*args, cwd=None):
    print(">", " ".join(str(a) for a in args), flush=True)
    subprocess.run([str(a) for a in args], cwd=cwd, env=ENV, check=True)


def main():
    installed = ROOT / "Extern" / "steamaudio" / "lib" / "windows-x64"
    if sys.platform != "win32":
        sys.exit("BuildPhonon.py only builds the Windows library")
    if not installed.is_dir():
        sys.exit(f"{installed} is missing, configure CMake once first (it downloads the SDK)")

    if not CORE.is_dir():
        run("git", "clone", "--depth", "1", "--branch", f"v{VERSION}",
            "https://github.com/ValveSoftware/steam-audio.git", WORK)
    for name in ("zlib", "mysofa", "pffft", "flatbuffers"):
        run(sys.executable, "get_dependencies.py", "--toolchain", "vs2022", "--dependency", name, cwd=CORE / "build")

    # upstream bug: the unaligned branch of the complex multiply-accumulate does one aligned load and crashes in the
    # reverb convolution. the SDK's prebuilt library takes the IPP path and never runs it
    source = CORE / "src" / "core" / "array_math.cpp"
    broken = "y = float4::add(y, float4::load(&outData[i]));\n\n            float4::storeu("
    fixed = broken.replace("float4::load(", "float4::loadu(")
    text = source.read_text()
    if broken in text:
        source.write_text(text.replace(broken, fixed))
    elif fixed not in text:
        sys.exit(f"{source} changed, check the multiplyAccumulate patch")

    # libmysofa comes out linked against the DLL runtime while phonon links the static one: build it again
    mysofa = CORE / "deps-build" / "mysofa"
    run("cmake", "-S", mysofa / "src" / "mysofa", "-B", mysofa / "mt", *GENERATOR,
        "-DBUILD_TESTS=OFF", "-DBUILD_SHARED_LIBS=OFF", "-DCMAKE_C_FLAGS_RELEASE=-MT -O2 -Ob2 -DNDEBUG",
        f"-DZLIB_INCLUDE_DIR={(CORE / 'deps/zlib/include').as_posix()}",
        f"-DZLIB_LIBRARY={(CORE / 'deps/zlib/lib/windows-x64/release/zlibstatic.lib').as_posix()}")
    run("cmake", "--build", mysofa / "mt", "--config", "Release", "--target", "mysofa-static")
    shutil.copy2(mysofa / "mt" / "src" / "Release" / "mysofa.lib",
                 CORE / "deps/mysofa/lib/windows-x64/release/mysofa.lib")

    off = ["IPP", "EMBREE", "RADEONRAYS", "TRUEAUDIONEXT"]
    skip = ["TESTS", "BENCHMARKS", "SAMPLES", "ITESTS", "DOCS"]
    run("cmake", "-S", CORE, "-B", CORE / "out", *GENERATOR, "-DBUILD_SHARED_LIBS=ON",
        *[f"-DSTEAMAUDIO_ENABLE_{x}=OFF" for x in off], *[f"-DSTEAMAUDIO_BUILD_{x}=OFF" for x in skip])
    run("cmake", "--build", CORE / "out", "--config", "Release", "--target", "phonon", "--parallel")

    built = CORE / "out" / "src" / "core" / "Release"
    for name in ("phonon.dll", "phonon.lib"):
        shutil.copy2(built / name, installed / name)
    print(f"installed phonon.dll, {(installed / 'phonon.dll').stat().st_size / 1e6:.1f} MB, into {installed}")
    print("relink CEngine to copy it next to the executable")


if __name__ == "__main__":
    main()
