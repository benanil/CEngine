# How the web build works

The same C code and HLSL shaders as the desktop engine, compiled to WebAssembly with Emscripten. It renders through SDL's experimental WebGPU backend of the SDL GPU API (SDL `main`, November 2026). Platform differences sit behind `IS_WEB` (C and HLSL) and `__EMSCRIPTEN__`.

## Pieces

| Part | Where |
|---|---|
| Build, assets, site, publish | `Web/BuildWeb.py`, the `if(EMSCRIPTEN)` block of `CMakeLists.txt`, `Web/assets.txt` |
| Page | `Web/shell.html` (loader, console capture, controls panel), `Web/coi-serviceworker.js` |
| Local server | `Web/serve.py` |
| Texture halving | `Web/Tools/HalveBasis.cpp` |
| SDL WebGPU fixes | `Extern/patches/SDL3-webgpu.patch` |
| WGSL shaders | `Shaders/CompileShaders.py --format wgsl`, output `Shaders/shaders.wgsl.pack` |

## GPU

`GraphicsInit` creates the `"webgpu"` device with WGSL shaders. It loads `Shaders/shaders.wgsl.pack` (blobs and resource counts, `Source/Rendering/ShaderPack.c`), the only pack the page downloads.

**Shaders:** HLSL goes through dxc to SPIR-V (with `-DIS_WEB`, without 16-bit types), then through Tint to WGSL. A post-process then fixes the output:
- renumbers bindings to SDL's WebGPU layout: each sampled texture slot is a texture/sampler pair at bindings 2i and 2i+1, followed by storage textures, then storage buffers, in slot order;
- marks every position `@invariant`, so the depth prepass and the EQUAL forward pass agree;
- makes storage textures write-only unless they are r32.

Each WGSL blob in the pack starts with its slot table as comments. Under `IS_WEB` the HLSL also:
- uses 32-bit types instead of 16-bit ones;
- replaces wave ops with groupshared reductions;
- gets the draw id from `firstInstance` instead of DrawIndex;
- uses rgba8 instead of r8/rg8 storage targets;
- keeps the `LightGPU` struct at its CPU layout.

**C-side differences:**
- rgba8 storage targets (`TEX_FMT_STORAGE_8UNORM*`);
- an SPD mip 5 mirror buffer;
- terrain draw ids in `firstInstance`;
- hi-Z bound as a sampled texture for culling;
- a frame backbuffer: the canvas texture is acquired right before submit, because a transfer map in between yields to the browser and expires it.

**SDL patches** (`Extern/patches/SDL3-webgpu.patch`, applied by `BuildWeb.py`):
- request the adapter's full limits (the defaults cap buffers at 256 MB and storage textures at 4);
- bind storage textures as a single-mip view;
- decide debug groups from the live pass encoder;
- keep the depth test on when depth writes are off.

These are local fixes. SDL asks not to receive AI-written contributions, so don't send them upstream as they are.

## Threads and loading

Threads are pthreads from a fixed pool (`CENGINE_WEB_THREADS`, 16). They need `SharedArrayBuffer`, so the page must be cross origin isolated: `serve.py` sends the headers locally, and `coi-serviceworker.js` adds them on GitHub Pages.

WebGPU objects belong to the thread that created the device. Work that uploads to the GPU therefore runs on the main thread:
- `ParallelFor` and `AsyncRun` run inline on web;
- physics and terrain jobs stay threaded, on one shared job system capped at 6 workers.

Asyncify is on, which the SDL backend needs anyway. While the scene loads, `WebLoadYield` hands control back to the browser about every 16 ms, so the page keeps painting "Loading scene...".

## Memory and assets

- **Memory:** wasm32 has 4 GB. TLSF gets 1 GB, and the vertex/index/terrain heaps are smaller under `IS_WEB` (`RenderLimits.h`, `TerrainInternal.h`, `Memory.h`).
- **Assets:** packed into `CEngine.data` from `Build/WebAssets`, with textures at half size, then split into ≤45 MB parts. `shell.html` downloads the parts into one buffer and hands it over through `Module.getPreloadedPackage`. The engine script waits in a `<template>` until the data is there.

## Mobile variant

`--mobile` builds with `CENGINE_MOBILE=ON`:
- `IS_MOBILE` C code and shaders;
- the shaders compile into `Shaders/shaders.mobile.wgsl.pack`, so the desktop web pack is left alone;
- the Low quality preset is applied at startup.

Touch controls are native and shared with Android: the engine draws them (`Source/UI/TouchControls.c`) once a finger touches the canvas, and `Source/Platform.c` turns SDL finger events into the virtual gamepad the gameplay already reads (`Include/TouchControls.h` holds the layout). A real mouse hides them again. The page only sets `touch-action: none` so the browser does not scroll or zoom.

## 32-bit pitfalls found during the port

wasm32 has 4-byte pointers. These broke silently:
- **`PTR_VALID`:** compared pointers against a 64-bit debug fill pattern.
- **Box3D body user data:** packed kind flags above bit 31 of a `void*`. The player then moved entity 0, and harvest overlaps never found foliage or terrain. The kind now comes from the shape's `categoryBits`.
- **A 64-bit cache key passed through `void*`** (the BVH build task).
- **`AX_ASSUME` in `BitsetFindFirstEmpty`:** the assumption was false (undefined behavior), and clang's wasm build dropped the scan loop.
- **GCC vector operators on `__m128i`:** two 64-bit lanes on x86, four 32-bit lanes in Emscripten's SSE headers.

## Debugging

- `cengineLog` / `cengineOut` in the page console hold distinct warnings and errors, and engine stdout.
- `--debug` builds keep function names and source maps. Use `emsymbolizer` or `llvm-objdump -d -l` on the wasm.
- To find a bad GPU call, wrap the WebGPU method in the page (for example `GPUQueue.prototype.writeBuffer`) and record `new Error().stack`. The stack shows the C function names.
