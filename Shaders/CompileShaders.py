import argparse
import os
import platform
import re
import struct
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import List, Optional

SHADER_DIR = Path("Shaders")
BUILD_DIR = SHADER_DIR / "Build"

# pack layout, mirrored by Source/Rendering/ShaderPack.c. every value is little endian:
#   header: magic "AXSP", u32 version, u32 entry count, u32 reserved
#   entry : char name[64], u32 offset, u32 size, u8 counts[6], u16 threads[3] (0 for vertex and fragment)
#   blobs : SPIR-V / WGSL / MSL, each aligned to PACK_ALIGN
PACK_MAGIC = b"AXSP"
PACK_VERSION = 2
PACK_HEADER = struct.Struct("<4sIII")
PACK_ENTRY = struct.Struct("<64sII6B3H")
PACK_ALIGN = 16

# preprocessor defines passed to every shader, filled by the command line (--mobile)
DEFINES: List[str] = []

# out name -> (blob, resource counts + thread counts), the content of the pack being built
PACK: dict = {}

# mtime of the pack on disk, shaders in it that are older than this are not compiled again
PACK_MTIME = [0.0]

# --format wgsl: WebGPU core has no 16-bit types, so -enable-16bit-types is dropped and IS_WEB is defined
WEB_BUILD = [False]

# maxStorageBuffersPerShaderStage every WebGPU adapter has (the spec default), see entry_counts
WEB_MAX_STORAGE_BUFFERS_PER_STAGE = 8

GRAPHICS_SHADERS = [
    ("SurfaceForward", "vert", "frag"),
    ("SkinnedForward", "vert", "frag"),
    ("SurfaceDepthOnly", "vert", "frag"),
    ("SkinnedDepthOnly", "vert", "frag"),
    ("LineDebug", "vert", "frag"),
    ("Outline", "vert", "frag"),
    ("UI/Slug", "vert", "frag"),
    ("UI/UIShape", "vert", "frag"),
    ("UI/UIImage", "vert", "frag"),
    ("MeshCapture", "vert", "frag"),
    ("CaptureResolve", "vert", "frag"),
    ("Shadow/SurfaceShadowDepthOnly", "vert", "frag"),
    ("Shadow/SkinnedShadowDepthOnly", "vert", "frag"),
    ("Shadow/SurfacePointShadowDepthOnly", "vert", "frag"),
    ("Shadow/SkinnedPointShadowDepthOnly", "vert", "frag"),
    ("TerrainDepthOnly", "vert", "frag"),
    ("TerrainChunk", "vert", "frag"),
    ("TerrainMap", "vert", "frag"),
    ("Grass", "vert", "frag"),
    ("ParticleDraw", "vert", "frag"),
]

EXTRA_GRAPHICS_SHADERS = [
    ("UI/Slug", "Slug2DVert", "vert2d", "vs_6_6"),
    ("TerrainDepthOnly", "TerrainWireFrag", "wireFrag", "ps_6_6"),
    ("TerrainDepthOnly", "TerrainShadowFrag", "shadowFrag", "ps_6_6"),
    ("Grass", "GrassDepthFrag", "depthFrag", "ps_6_6"),
    ("ParticleDraw", "ParticleCoverFrag", "coverFrag", "ps_6_6"),
    ("Shadow/SurfaceSpotShadowDepthOnly", "Shadow/SurfaceSpotShadowDepthOnlyVert", "vert", "vs_6_6"),
    ("Shadow/SkinnedSpotShadowDepthOnly", "Shadow/SkinnedSpotShadowDepthOnlyVert", "vert", "vs_6_6"),
]

# second build of a source with extra defines: (source, output, entry, target, define)
VARIANT_SHADERS = [
    ("SurfaceForward", "FoliageForwardVert", "vert", "vs_6_6", "FOLIAGE_SHADING"),
    ("SurfaceForward", "FoliageForwardFrag", "frag", "ps_6_6", "FOLIAGE_SHADING"),
    ("SurfaceForward", "TransparentForwardFrag", "frag", "ps_6_6", "TRANSPARENT_SHADING"), # no SSR: tex_ssr belongs to the opaque surface behind
    ("SurfaceDepthOnly", "FoliageDepthOnlyVert", "vert", "vs_6_6", "FOLIAGE_SHADING"),
    ("Shadow/SurfaceShadowDepthOnly", "Shadow/FoliageShadowDepthOnlyVert", "vert", "vs_6_6", "FOLIAGE_SHADING"),
    ("Shadow/SurfaceShadowDepthOnly", "Shadow/FoliageClipShadowDepthOnlyVert", "vert", "vs_6_6", "ALPHA_CLIP_SHADOW"),
    ("Shadow/SurfaceShadowDepthOnly", "Shadow/FoliageClipShadowDepthOnlyFrag", "frag", "ps_6_6", "ALPHA_CLIP_SHADOW"),
    ("Grass", "GrassDepthVert", "vert", "vs_6_6", "GRASS_DEPTH_ONLY"), # blade positions without the lighting
]

COMPUTE_SHADERS = [
    ("TexturePageCopyRGBA", "main"),
    ("TexturePageCopyRG", "main"),
    ("UI/ColorPickCompute", "main"),
    ("ReconstructNormalCompute", "main"),
    ("PreProcessing/BuildLightGridCompute", "main"),
    ("Animation/AnimationCompute", "main"),
    ("PreProcessing/CullDrawArgsCompute", "main"),
    ("PreProcessing/HiZBuildCompute", "main"),
    ("PreProcessing/HiZDownscaleSPDCompute", "main"),
    ("PostProcessing/TonemapCompute", "main"),
    ("PostProcessing/PostSPDCompute", "main"),
    ("PostProcessing/BloomUpsampleCompute", "main"),
    ("PostProcessing/SkyCompositeCompute", "main"),
    ("PostProcessing/SkyPanoramaCompute", "main"), # mobile only: the composite reads the sky from it
    ("PostProcessing/GodRayCompute", "main"),
    ("PostProcessing/FroxelInjectCompute", "main"),
    ("PostProcessing/FroxelIntegrateCompute", "main"),
    ("PostProcessing/DOFGatherCompute", "main"),
    ("PostProcessing/AutoExposureAdaptCompute", "main"),
    ("PostProcessing/HBAOCompute", "main"),
    ("PostProcessing/HBAOBlurCompute", "main"),
    ("PostProcessing/GTAOPrefilterCompute", "main"),
    ("PostProcessing/GTAOMainCompute", "main"),
    ("PostProcessing/GTAODenoiseCompute", "main"),
    ("PostProcessing/ContactShadowsCompute", "main"),
    ("PostProcessing/SSRCompute", "main"),
    ("PostProcessing/SkyEnvironmentCompute", "main"),
    ("PostProcessing/SkyIrradianceCompute", "main"),
    ("PostProcessing/ReflectionProbeFilterCompute", "main"),
    ("PostProcessing/EnvironmentPrefilterCompute", "main"),
    ("PostProcessing/MLAAEdgeMaskCompute", "main"),
    ("PostProcessing/MLAALineLengthCompute", "main"),
    ("PostProcessing/MLAABlendCompute", "main"),
    ("Particles/ParticleEmitCompute", "main"),
    ("Particles/ParticleSimCompute", "main"),
    ("Particles/ParticleFinalizeCompute", "main"),
]

MSL_FIXUPS = {
    "SurfaceFrag": [
        ("NormalPages [[texture(0)]]", "NormalPages [[texture(1)]]"),
    ],
    "TerrainForwardFrag": [
        ("NormalLayers [[texture(0)]]", "NormalLayers [[texture(1)]]"),
    ]
}


def host_default_format() -> str:
    if platform.system() == "Darwin":
        return "msl"

    return "spv"


def find_tool(names: List[str]) -> Optional[str]:
    for name in names:
        if os.sep in name or (os.altsep and os.altsep in name):
            path = Path(name)

            if path.exists():
                return str(path)

            continue

        found = shutil.which(name)

        if found:
            return found

    return None


def find_dxc() -> Optional[str]:
    return find_tool([
        str(BUILD_DIR / "dxc.exe"),
        str(BUILD_DIR / "dxc"),
        "dxc",
    ])


def find_tint() -> Optional[str]:
    env_path = os.environ.get("TINT")
    names = []

    if env_path:
        names.append(env_path)

    names += [
        str(BUILD_DIR / "tint.exe"),
        str(BUILD_DIR / "tint"),
        "tint",
    ]

    return find_tool(names)


def find_shadercross() -> Optional[str]:
    env_path = os.environ.get("SHADERCROSS")
    names = []

    if env_path:
        names.append(env_path)

    names += [
        str(BUILD_DIR / "shadercross.exe"),
        str(BUILD_DIR / "shadercross"),
        "shadercross",
    ]

    return find_tool(names)


def run_cmd(args: List[str], error_msg: str) -> None:
    print(" ".join(str(a) for a in args), flush=True)

    result = subprocess.run(args)

    if result.returncode != 0:
        print(error_msg)
        sys.exit(result.returncode)


def require_file(path: Path) -> None:
    if not path.exists():
        print("[ERROR] Missing file: {}".format(path))
        sys.exit(1)


def patch_msl_bindings(shader_path: Path, out_name: str) -> None:
    fixups = MSL_FIXUPS.get(out_name)

    if not fixups:
        return

    source = shader_path.read_text()

    for old, new in fixups:
        if old not in source:
            print("[ERROR] Missing MSL fixup target in {}: {}".format(shader_path, old))
            sys.exit(1)

        source = source.replace(old, new)

    shader_path.write_text(source, newline="\n")


def shader_stage(target: str) -> str:
    if target.startswith("vs_"):
        return "vertex"

    if target.startswith("ps_"):
        return "fragment"

    return "compute"


def compile_spv_with_dxc(
    dxc: str,
    hlsl: Path,
    output: Path,
    entry: str,
    target: str,
    extra_args: Optional[List[str]] = None,
) -> None:
    run_cmd(
        [
            dxc,
            "-spirv",
            "-fspv-target-env=vulkan1.1",
            "-T", target,
            "-E", entry,
            *([] if WEB_BUILD[0] else ["-enable-16bit-types"]),
            *["-D" + define for define in DEFINES],
            "-I", str(SHADER_DIR),
            "-I", str(hlsl.parent),
            *(extra_args or []),
            str(hlsl),
            "-Fo", str(output),
        ],
        "[ERROR] Failed to compile {} entry {}".format(hlsl, entry),
    )


# storage texel formats SDL's WebGPU backend binds read_write (without texture-formats-tier2), every other RW
# storage texture is bound write only, see WEBGPU_INTERNAL_TextureFormatSupportsStorageAccess
WGSL_READ_WRITE_FORMATS = ("r32float", "r32uint", "r32sint")

SPV_OP_NAME = 5
SPV_OP_EXECUTION_MODE = 16
SPV_EXECUTION_MODE_LOCAL_SIZE = 17
SPV_OP_TYPE_IMAGE = 25
SPV_OP_TYPE_SAMPLER = 26
SPV_OP_TYPE_ARRAY = 28
SPV_OP_TYPE_RUNTIME_ARRAY = 29
SPV_OP_TYPE_STRUCT = 30
SPV_OP_TYPE_POINTER = 32
SPV_OP_VARIABLE = 59
SPV_OP_DECORATE = 71
SPV_DECORATION_BUFFER_BLOCK = 3
SPV_DECORATION_BINDING = 33
SPV_DECORATION_DESCRIPTOR_SET = 34
SPV_STORAGE_UNIFORM = 2
SPV_STORAGE_STORAGE_BUFFER = 12


def parse_spirv_local_size(spv: Path) -> tuple:
    # [numthreads(x, y, z)] of a compute module, one entry point per module
    data = spv.read_bytes()
    words = struct.unpack("<{}I".format(len(data) // 4), data)
    i = 5

    while i < len(words):
        count = words[i] >> 16

        # OpExecutionMode: entry point, mode, operands
        if words[i] & 0xFFFF == SPV_OP_EXECUTION_MODE and words[i + 2] == SPV_EXECUTION_MODE_LOCAL_SIZE:
            return words[i + 3:i + 6]

        i += count

    print("[ERROR] {}: compute shader without LocalSize".format(spv))
    sys.exit(1)


def parse_spirv_resources(spv: Path) -> dict:
    # name -> (descriptor set, binding, class), class: texture | sampler | storage_texture | buffer | uniform
    data = spv.read_bytes()
    words = struct.unpack("<{}I".format(len(data) // 4), data)
    names = {}
    decorations = {}
    types = {}
    variables = []
    i = 5

    while i < len(words):
        opcode = words[i] & 0xFFFF
        count = words[i] >> 16
        ops = words[i + 1:i + count]

        if opcode == SPV_OP_NAME:
            raw = struct.pack("<{}I".format(len(ops) - 1), *ops[1:])
            names[ops[0]] = raw.split(b"\0")[0].decode()
        elif opcode == SPV_OP_DECORATE:
            decorations.setdefault(ops[0], {})[ops[1]] = ops[2] if len(ops) > 2 else 0
        elif opcode in (SPV_OP_TYPE_IMAGE, SPV_OP_TYPE_SAMPLER, SPV_OP_TYPE_ARRAY,
                        SPV_OP_TYPE_RUNTIME_ARRAY, SPV_OP_TYPE_STRUCT, SPV_OP_TYPE_POINTER):
            types[ops[0]] = (opcode, ops)
        elif opcode == SPV_OP_VARIABLE:
            variables.append(ops)

        i += count

    resources = {}

    for result_type, var_id, storage in variables[:]:
        deco = decorations.get(var_id, {})

        if SPV_DECORATION_BINDING not in deco:
            continue

        pointee = types[result_type][1][2]

        while types.get(pointee, (0,))[0] in (SPV_OP_TYPE_ARRAY, SPV_OP_TYPE_RUNTIME_ARRAY):
            pointee = types[pointee][1][1]

        op, type_ops = types.get(pointee, (0, ()))
        cls = None

        if op == SPV_OP_TYPE_IMAGE:
            cls = "storage_texture" if type_ops[6] == 2 else "texture"
            # Vulkan read-only storage textures are declared as Texture2D (SDL binds them as sampled images)
            # but occupy a storage texture slot: HLSL names them *_RO to mark them
            if cls == "texture" and names.get(var_id, "").endswith("_RO"):
                cls = "storage_texture"
        elif op == SPV_OP_TYPE_SAMPLER:
            cls = "sampler"
        elif op == SPV_OP_TYPE_STRUCT:
            is_buffer = storage == SPV_STORAGE_STORAGE_BUFFER or (
                storage == SPV_STORAGE_UNIFORM and SPV_DECORATION_BUFFER_BLOCK in decorations.get(pointee, {}))
            cls = "buffer" if is_buffer else "uniform"

        if cls is None:
            print("[ERROR] {}: can not classify resource {}".format(spv, names.get(var_id, var_id)))
            sys.exit(1)

        resources[names.get(var_id, "id{}".format(var_id))] = (deco.get(SPV_DECORATION_DESCRIPTOR_SET, 0),
                                                               deco[SPV_DECORATION_BINDING], cls)

    return resources


def sdl_webgpu_bindings(resources: dict, stage: str, hlsl: Path):
    # SDL's WebGPU backend (SDL_gpu_webgpu.c, WEBGPU_INTERNAL_GenerateBindGroupLayoutsFor*Binds) builds the
    # layouts from what is bound, dense in slot order:
    #   graphics resource group (vertex 0, fragment 2): sampler slot i -> texture 2i, sampler 2i + 1,
    #     then the storage textures, then the storage buffers
    #   compute group 0: sampler pairs, read-only storage textures, read-only storage buffers
    #   compute group 1: read-write storage textures, then read-write storage buffers
    #   uniforms: vertex group 1, fragment group 3, compute group 2, binding = slot
    # dxc keeps SDL's Vulkan numbering (each class continues where the previous one ended, a sampled texture
    # and its sampler share a binding), so the SDL slot is the Vulkan binding minus the classes before it.
    # Slot counts come from every declared resource (-fspv-preserve-bindings), C binds that many per class.
    groups = {"vertex": (0, None, 1), "fragment": (2, None, 3), "compute": (0, 1, 2)}
    res_set, rw_set, uni_set = groups[stage]
    mapping = {}
    counts = {}

    def fail(msg):
        print("[ERROR] {}: {}".format(hlsl, msg))
        sys.exit(1)

    in_set = {name: r for name, r in resources.items() if r[0] == res_set}
    sampled = [r[1] for r in in_set.values() if r[2] in ("texture", "sampler")]
    num_samplers = max(sampled) + 1 if sampled else 0
    storage_tex = [r[1] - num_samplers for r in in_set.values() if r[2] == "storage_texture"]
    num_storage_tex = max(storage_tex) + 1 if storage_tex else 0
    counts["samplers"] = num_samplers
    counts["storage_textures"] = num_storage_tex
    counts["storage_buffers"] = 0

    for name, (dset, binding, cls) in in_set.items():
        if cls == "texture":
            mapping[name] = (dset, 2 * binding, cls, binding)
        elif cls == "sampler":
            mapping[name] = (dset, 2 * binding + 1, cls, binding)
        elif cls == "storage_texture":
            slot = binding - num_samplers
            mapping[name] = (dset, 2 * num_samplers + slot, cls, slot)
        elif cls == "buffer":
            slot = binding - num_samplers - num_storage_tex
            if slot < 0:
                fail("storage buffer {} at binding {} overlaps the texture slots".format(name, binding))
            mapping[name] = (dset, 2 * num_samplers + num_storage_tex + slot, cls, slot)
            counts["storage_buffers"] = max(counts["storage_buffers"], slot + 1)
        else:
            fail("{} {} in resource group {}".format(cls, name, dset))

    if rw_set is not None:
        rw = {name: r for name, r in resources.items() if r[0] == rw_set}
        rw_tex = [r[1] for r in rw.values() if r[2] == "storage_texture"]
        num_rw_tex = max(rw_tex) + 1 if rw_tex else 0
        counts["rw_storage_textures"] = num_rw_tex
        counts["rw_storage_buffers"] = 0

        for name, (dset, binding, cls) in rw.items():
            if cls == "storage_texture":
                mapping[name] = (dset, binding, cls, binding)
            elif cls == "buffer" and binding >= num_rw_tex:
                mapping[name] = (dset, binding, cls, binding - num_rw_tex)
                counts["rw_storage_buffers"] = max(counts["rw_storage_buffers"], binding - num_rw_tex + 1)
            else:
                fail("{} {} at read-write binding {}".format(cls, name, binding))

    for name, (dset, binding, cls) in resources.items():
        if dset == uni_set and cls == "uniform":
            mapping[name] = (dset, binding, cls, binding)

    return mapping, counts


def wgsl_call_args(source: str, open_paren: int):
    # top level argument spans of the call whose "(" is at open_paren
    depth = 0
    spans = []
    arg_start = open_paren + 1

    for pos in range(open_paren, len(source)):
        ch = source[pos]

        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth -= 1
            if depth == 0:
                spans.append((arg_start, pos))
                return spans
        elif ch == "," and depth == 1:
            spans.append((arg_start, pos))
            arg_start = pos + 1

    return spans


def remap_wgsl_bindings(wgsl: Path, spv_all: Path, hlsl: Path, target: str) -> List[str]:
    stage = shader_stage(target)
    resources = parse_spirv_resources(spv_all)
    mapping, counts = sdl_webgpu_bindings(resources, stage, hlsl)
    source = wgsl.read_text()
    decl = re.compile(r"@group\((\d+)u?\) @binding\((\d+)u?\) var(<[^>]*>)? (\w+) : ([^;]+);")
    declared = {}

    def fail(msg):
        print("[ERROR] {}: {}".format(hlsl, msg))
        sys.exit(1)

    def rewrite(m):
        name = m.group(4)

        if name not in mapping:
            fail("WGSL resource {} has no SPIR-V binding of this stage".format(name))

        dset, binding, cls, slot = mapping[name]
        declared[name] = m.group(5)
        return "@group({}) @binding({}) var{} {} : {};".format(dset, binding, m.group(3) or "", name, m.group(5))

    source = decl.sub(rewrite, source)

    # a texture sampled with another slot's sampler uses its own slot's sampler instead: SDL binds one with every
    # texture and its filtering type follows that texture's sample type (C binds the same sampler on desktop)
    sampler_of_slot = {m[3]: name for name, m in mapping.items() if m[2] == "sampler"}
    texture_slot = {name: m[3] for name, m in mapping.items() if m[2] == "texture"}
    sampler_names = {name for name, m in mapping.items() if m[2] == "sampler"}
    added = []
    edits = []

    for call in re.finditer(r"\b(textureSample\w*|textureGather\w*)\(", source):
        spans = wgsl_call_args(source, call.end() - 1)

        for idx in range(min(len(spans), 3) - 1):
            tex = source[spans[idx][0]:spans[idx][1]].strip()
            smp_span = spans[idx + 1]
            smp = source[smp_span[0]:smp_span[1]].strip()

            if tex not in texture_slot or smp not in sampler_names:
                continue

            slot = texture_slot[tex]
            own = sampler_of_slot.get(slot)

            if own is None:
                own = "{}_Sampler".format(tex)
                sampler_of_slot[slot] = own
                mapping[own] = (mapping[tex][0], 2 * slot + 1, "sampler", slot)
                added.append("@group({}) @binding({}) var {} : sampler;".format(mapping[tex][0], 2 * slot + 1, own))

            if own != smp:
                edits.append((smp_span, " " + own if source[smp_span[0]] == " " else own))
                if own not in declared and own not in [a.split(" var ")[1].split(" :")[0] for a in added]:
                    dset, binding, cls, s = mapping[own]
                    added.append("@group({}) @binding({}) var {} : sampler;".format(dset, binding, own))
            break

    for (a, b), text in sorted(edits, reverse=True):
        source = source[:a] + text + source[b:]

    if added:
        first_decl = decl.search(source)
        insert_at = source.rfind("\n", 0, first_decl.start()) + 1 if first_decl else 0
        source = source[:insert_at] + "\n".join(added) + "\n" + source[insert_at:]

    # storage texture access must equal the SDL layout: read-only groups read, read-write group read_write for
    # r32 formats and write for the rest (no texture-formats-tier2)
    for m in re.finditer(r"@group\((\d+)\) @binding\((\d+)\) var (\w+) : (texture_storage_\w+)<(\w+), (\w+)>", source):
        dset, binding, name, kind, fmt, access = m.groups()
        is_rw_group = stage == "compute" and int(dset) == 1
        is_read = re.search(r"textureLoad\(\s*{}\b".format(re.escape(name)), source) is not None
        want = "read"

        if is_rw_group:
            want = "read_write" if fmt in WGSL_READ_WRITE_FORMATS else "write"
            if is_read and want != "read_write":
                fail("{} is read and written but {} read_write storage is not core WebGPU".format(name, fmt))
        elif access != "read":
            fail("{} is a read-only storage texture slot but declared {} (needs an IS_WEB NonWritable RWTexture)".format(name, access))

        source = source.replace(m.group(0), "@group({}) @binding({}) var {} : {}<{}, {}>".format(dset, binding, name, kind, fmt, want))

    # the forward passes depth test EQUAL against the prepass, which is a different vertex shader with the same
    # position math: @invariant makes the browser backends (Metal fast math, D3D/Vulkan contraction) compute it
    # bit identically in both. Fragment position inputs get it too so the stage interfaces match on GLSL backends.
    if stage != "compute" and "@invariant" not in source:
        source = source.replace("@builtin(position)", "@builtin(position) @invariant")

    wgsl.write_text(source, newline="\n")

    table = ["SDL WebGPU bind slots ({}): {}".format(stage, ", ".join("{} {}".format(k, v) for k, v in counts.items())),
             "group binding  class            slot  name"]
    for name, (dset, binding, cls, slot) in sorted(mapping.items(), key=lambda kv: (kv[1][0], kv[1][1])):
        used = "" if name in declared or any(name in a for a in added) else "  (unused here)"
        table.append("{:5d} {:7d}  {:15s} {:5d}  {}{}".format(dset, binding, cls, slot, name, used))

    return table


def entry_counts(dxc: Optional[str], shadercross: Optional[str], hlsl: Path, out_name: str, entry: str, target: str) -> tuple:
    # SDL create info counts from the declared registers (unused ones included, C binds every declared slot), in the
    # pack entry order: samplers, storage textures, storage buffers, uniform buffers, rw textures, rw buffers,
    # thread counts x, y, z.
    # Without dxc (macOS) shadercross' SPIR-V stands in, it drops unused trailing registers
    spv_all = SHADER_DIR / "{}.counts.spv".format(out_name)
    spv_all.parent.mkdir(parents=True, exist_ok=True)
    if dxc:
        compile_spv_with_dxc(dxc, hlsl, spv_all, entry, target, ["-fspv-preserve-bindings"])
    else:
        compile_with_shadercross(shadercross, hlsl, spv_all, entry, target, "spv")
    stage = shader_stage(target)
    mapping, counts = sdl_webgpu_bindings(parse_spirv_resources(spv_all), stage, hlsl)
    threads = parse_spirv_local_size(spv_all) if stage == "compute" else (0, 0, 0)
    spv_all.unlink()
    uniforms = [m[1] for m in mapping.values() if m[2] == "uniform"]

    # WebGPU guarantees 8 storage buffers per stage (read only and read write together). adapters may allow more,
    # so a shader over 8 can work on one machine and leave the screen black on another: fail the build instead
    storage_buffers = counts["storage_buffers"] + counts.get("rw_storage_buffers", 0)
    if WEB_BUILD[0] and storage_buffers > WEB_MAX_STORAGE_BUFFERS_PER_STAGE:
        print("[ERROR] {} binds {} storage buffers in its {} stage, WebGPU guarantees {}".format(
            out_name, storage_buffers, stage, WEB_MAX_STORAGE_BUFFERS_PER_STAGE))
        sys.exit(1)

    return (counts["samplers"], counts["storage_textures"], counts["storage_buffers"],
            max(uniforms) + 1 if uniforms else 0,
            counts.get("rw_storage_textures", 0), counts.get("rw_storage_buffers", 0), *threads)


def pack_path(fmt: str, mobile: bool) -> Path:
    return SHADER_DIR / "shaders{}.{}.pack".format(".mobile" if mobile else "", fmt)


def read_pack(path: Path) -> dict:
    # an unreadable or older version pack is treated as empty, so everything compiles again
    if not path.exists():
        return {}

    data = path.read_bytes()

    if len(data) < PACK_HEADER.size:
        return {}

    magic, version, count, _ = PACK_HEADER.unpack_from(data)

    if magic != PACK_MAGIC or version != PACK_VERSION:
        return {}

    entries = {}

    for i in range(count):
        name, offset, size, *counts = PACK_ENTRY.unpack_from(data, PACK_HEADER.size + i * PACK_ENTRY.size)
        entries[name.rstrip(b"\0").decode()] = (data[offset:offset + size], tuple(counts))

    return entries


def write_pack(path: Path, entries: dict, mtime: float) -> None:
    names = sorted(entries)
    table = bytearray()
    blobs = bytearray()
    start = PACK_HEADER.size + len(names) * PACK_ENTRY.size
    start += -start % PACK_ALIGN

    for name in names:
        blob, counts = entries[name]
        encoded = name.encode()

        if len(encoded) >= 64:
            print("[ERROR] shader name is too long for the pack: {}".format(name))
            sys.exit(1)

        table += PACK_ENTRY.pack(encoded, start + len(blobs), len(blob), *counts)
        blobs += blob
        blobs += bytes(-len(blobs) % PACK_ALIGN)

    data = PACK_HEADER.pack(PACK_MAGIC, PACK_VERSION, len(names), 0) + table
    data += bytes(start - len(data)) + blobs

    # replaced in one step, a running engine never reads a half written pack
    temp = path.with_suffix(".tmp")
    temp.write_bytes(data)
    # the time the run started: a source edited while compiling is newer than the pack and compiles next run
    os.utime(temp, (mtime, mtime))
    os.replace(temp, path)
    print("Wrote {} ({} shaders, {} KB)".format(path, len(names), len(data) // 1024))


# buffer layouts that exist only on web, see the IS_WEB notes in the HLSL (PostSPD Mip5Buffer)
WEB_ONLY_LAYOUTS = ("%type_RWStructuredBuffer_v2uint", "%_runtimearr_v2uint")


def buffer_layout(dxc: str, hlsl: Path, entry: str, target: str, web: bool) -> set:
    asm = SHADER_DIR / "layout_check.spvasm"
    args = [dxc, "-spirv", "-fspv-target-env=vulkan1.1", "-fspv-preserve-bindings", "-T", target, "-E", entry]
    args += ["-D" + d for d in DEFINES if d != "IS_WEB=1"]
    args += ["-DIS_WEB=1"] if web else ["-enable-16bit-types"]
    args += ["-I", str(SHADER_DIR), "-I", str(hlsl.parent), str(hlsl), "-Fc", str(asm), "-Fo", str(asm.with_suffix(".spv"))]
    result = subprocess.run(args, capture_output=True, text=True)
    if result.returncode != 0:
        print(result.stdout + result.stderr)
        print("[ERROR] layout check compile failed: {}".format(hlsl))
        sys.exit(1)
    text = asm.read_text()
    asm.unlink()
    asm.with_suffix(".spv").unlink()
    found = re.findall(r"Op(?:Member)?Decorate (%\S+ (?:\d+ )?(?:Offset|ArrayStride|MatrixStride) \d+)", text)
    return {d for d in found if not d.startswith(WEB_ONLY_LAYOUTS)}


def check_web_layout(dxc: str, hlsl: Path, entry: str, target: str) -> None:
    # the web build drops the 16-bit types, so any f16/u16 left in a buffer or cbuffer struct silently changes its
    # stride against the C struct (LightGPU did). Desktop and web must agree on every buffer offset and stride.
    desktop = buffer_layout(dxc, hlsl, entry, target, False)
    web = buffer_layout(dxc, hlsl, entry, target, True)
    if desktop != web:
        print("[ERROR] {} entry {}: web buffer layout differs from desktop".format(hlsl, entry))
        print("  desktop only: {}".format(sorted(desktop - web)[:8]))
        print("  web only:     {}".format(sorted(web - desktop)[:8]))
        sys.exit(1)


def compile_wgsl_with_tint(
    dxc: str,
    tint: str,
    hlsl: Path,
    output: Path,
    entry: str,
    target: str,
) -> List[str]:
    # HLSL -> SPIR-V (dxc, same register layout as desktop) -> WGSL (tint) -> SDL WebGPU binding numbers
    spv = output.with_suffix(".spv")
    spv_all = output.with_suffix(".all.spv")

    compile_spv_with_dxc(dxc, hlsl, spv, entry, target)
    # second compile keeps unused resources, so the slot counts per class match what the C side binds
    compile_spv_with_dxc(dxc, hlsl, spv_all, entry, target, ["-fspv-preserve-bindings"])

    run_cmd(
        [
            tint,
            "--format", "wgsl",
            # HLSL/SPIR-V never required uniform control flow for derivatives (ddx/ddy, implicit lod sampling),
            # this emits diagnostic(off, derivative_uniformity) so WGSL keeps the desktop behaviour
            "--allow-non-uniform-derivatives", "true",
            "-o", str(output),
            str(spv),
        ],
        "[ERROR] tint failed to convert {} entry {} to WGSL".format(hlsl, entry),
    )

    table = remap_wgsl_bindings(output, spv_all, hlsl, target)
    spv.unlink()
    spv_all.unlink()

    # the remapped module must still be valid WGSL
    check = output.with_suffix(".check.wgsl")
    run_cmd([tint, "--format", "wgsl", "-o", str(check), str(output)],
            "[ERROR] remapped WGSL of {} entry {} is invalid".format(hlsl, entry))
    check.unlink()

    return table


def compile_with_shadercross(
    shadercross: str,
    hlsl: Path,
    output: Path,
    entry: str,
    target: str,
    fmt: str,
) -> None:
    run_cmd(
        [
            shadercross,
            "-s", "HLSL",
            "-d", "MSL" if fmt == "msl" else "SPIRV",
            "-t", shader_stage(target),
            "-e", entry,
            "-I", str(hlsl.parent),
            *["-D" + define for define in DEFINES],
            "-o", str(output),
            str(hlsl),
        ],
        "[ERROR] Failed to compile {} entry {}".format(hlsl, entry),
    )


INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.M)
INCLUDE_MTIMES: dict = {}


def source_mtime(path: Path, visiting: Optional[set] = None) -> float:
    # newest mtime of a shader source and every file it includes, followed transitively. Includes resolve like dxc:
    # next to the including file first, then Shaders/. #if blocks are ignored, so a header behind one still counts
    path = Path(os.path.normpath(path))
    if path in INCLUDE_MTIMES:
        return INCLUDE_MTIMES[path]
    visiting = visiting if visiting is not None else set()
    if path in visiting:
        return 0.0
    visiting.add(path)

    newest = path.stat().st_mtime
    for name in INCLUDE_RE.findall(path.read_text(encoding="utf-8", errors="ignore")):
        for base in (path.parent, SHADER_DIR):
            include = base / name
            if include.is_file():
                newest = max(newest, source_mtime(include, visiting))
                break

    visiting.discard(path)
    INCLUDE_MTIMES[path] = newest
    return newest


def compile_shader(
    src_name: str,
    out_name: str,
    entry: str,
    target: str,
    fmt: str,
    dxc: Optional[str],
    shadercross: Optional[str],
    tint: Optional[str] = None,
) -> bool:
    hlsl = SHADER_DIR / "{}.hlsl".format(src_name)
    shader = SHADER_DIR / "{}.{}".format(out_name, fmt)

    require_file(hlsl)
    table: Optional[List[str]] = None

    # skip when the pack has the shader and is newer than the source, everything it includes (GPUStructs.h,
    # RenderLimits.h, helper .hlsl files) and this script
    if out_name in PACK and PACK_MTIME[0] > max(source_mtime(hlsl), Path(__file__).stat().st_mtime):
        return False

    print("Compiling {}.hlsl entry {} -> {}.{}...".format(src_name, entry, out_name, fmt))

    shader.parent.mkdir(parents=True, exist_ok=True)

    if fmt == "msl":
        if not shadercross:
            print("[ERROR] shadercross is required for macOS MSL shader compilation.")
            print("Install SDL_shadercross and ensure `shadercross` is on PATH, or set SHADERCROSS=/path/to/shadercross.")
            sys.exit(1)

        compile_with_shadercross(shadercross, hlsl, shader, entry, target, fmt)
        patch_msl_bindings(shader, out_name)

    elif fmt == "wgsl":
        if not dxc or not tint:
            print("[ERROR] dxc and tint are required for WGSL shader compilation.")
            print("Place dxc and tint (Dawn release bin/tint.exe) in Shaders/Build, or set TINT=/path/to/tint.")
            sys.exit(1)

        table = compile_wgsl_with_tint(dxc, tint, hlsl, shader, entry, target)

    elif shadercross:
        compile_with_shadercross(shadercross, hlsl, shader, entry, target, fmt)

    elif dxc:
        compile_spv_with_dxc(dxc, hlsl, shader, entry, target)

    else:
        print("[ERROR] Missing shader compiler.")
        print("Install `dxc` or SDL_shadercross, or place dxc/dxc.exe in Shaders/Build.")
        sys.exit(1)

    blob = shader.read_bytes()
    shader.unlink()

    # WGSL is text, the slot table of the remap stays readable in the pack
    if table:
        blob = "".join("// {}\n".format(line) for line in table).encode() + blob

    if fmt == "wgsl":
        check_web_layout(dxc, hlsl, entry, target)

    PACK[out_name] = (blob, entry_counts(dxc, shadercross, hlsl, out_name, entry, target))

    return True


def compile_all_shaders(fmt: str, mobile: bool) -> None:
    dxc = find_dxc()
    shadercross = find_shadercross()
    tint = find_tint() if fmt == "wgsl" else None

    if dxc:
        print("Using dxc: {}".format(dxc))

    if shadercross:
        print("Using shadercross: {}".format(shadercross))

    if tint:
        print("Using tint: {}".format(tint))

    start_time = time.time()
    path = pack_path(fmt, mobile)
    PACK.update(read_pack(path))
    PACK_MTIME[0] = path.stat().st_mtime if PACK else 0.0
    old_names = set(PACK)
    built_names = set()

    print("Processing Graphics Shaders...")

    graphics_compiled = 0
    graphics_skipped = 0

    def build(src_name: str, out_name: str, entry: str, target: str) -> bool:
        built_names.add(out_name)
        return compile_shader(src_name, out_name, entry, target, fmt, dxc, shadercross, tint)

    graphics = []

    for name, vs_entry, ps_entry in GRAPHICS_SHADERS:
        graphics.append((name, "{}Vert".format(name), vs_entry, "vs_6_6", None))
        graphics.append((name, "{}Frag".format(name), ps_entry, "ps_6_6", None))

    graphics += [(name, out_name, entry, target, None) for name, out_name, entry, target in EXTRA_GRAPHICS_SHADERS]
    graphics += VARIANT_SHADERS

    for name, out_name, entry, target, define in graphics:
        if define:
            DEFINES.append(define)

        if build(name, out_name, entry, target):
            graphics_compiled += 1
        else:
            graphics_skipped += 1

        if define:
            DEFINES.remove(define)

    print_shader_summary("Graphics", graphics_compiled, graphics_skipped)

    print("\nProcessing Compute Shaders...")

    compute_compiled = 0
    compute_skipped = 0

    for name, entry in COMPUTE_SHADERS:
        if build(name, name, entry, "cs_6_6"):
            compute_compiled += 1
        else:
            compute_skipped += 1

    print_shader_summary("Compute", compute_compiled, compute_skipped)

    # left alone when nothing changed, the web build relinks whenever the pack is written
    if graphics_compiled or compute_compiled or old_names - built_names:
        write_pack(path, {name: PACK[name] for name in built_names}, start_time)


def print_shader_summary(label: str, compiled: int, skipped: int) -> None:
    total = compiled + skipped

    if skipped == total:
        print("{}: all {} shaders up to date.".format(label, total))
    else:
        print("{}: compiled {}, skipped {}.".format(label, compiled, skipped))


def main() -> int:
    parser = argparse.ArgumentParser()

    parser.add_argument(
        "--format",
        choices=["spv", "msl", "wgsl"],
        default=host_default_format(),
        help="Shader format of the pack (Shaders/shaders.<format>.pack). Defaults to msl on macOS, spv elsewhere. "
             "wgsl is the web build (defines IS_WEB, no 16-bit types).",
    )

    parser.add_argument(
        "--mobile",
        action="store_true",
        help="Compile the cheaper mobile variants (defines IS_MOBILE) into Shaders/shaders.mobile.<format>.pack.",
    )

    args = parser.parse_args()

    if args.format == "wgsl":
        WEB_BUILD[0] = True
        DEFINES.append("IS_WEB=1")

    if args.mobile:
        DEFINES.append("IS_MOBILE=1")

    compile_all_shaders(args.format, args.mobile)

    print("\nSUCCESS: All shaders processed.")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
