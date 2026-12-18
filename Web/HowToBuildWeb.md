# How to build CEngine for the web

The browser build runs on WebGPU through SDL's GPU API. It needs a browser with WebGPU: a recent Chrome or Edge on desktop or Android.
`Web/BuildWeb.py` does every step: shaders, assets, the engine, the site, and publishing.

## Prerequisites (once)

- **Emscripten SDK** in `C:/emsdk`, or set `EMSDK` to its location:
  ```powershell
  git clone https://github.com/emscripten-core/emsdk.git C:\emsdk
  ```
  ```powershell
  C:\emsdk\emsdk.bat install latest
  ```
  ```powershell
  C:\emsdk\emsdk.bat activate latest
  ```
- **Python 3** with Pillow (`pip install pillow`), to halve the PNG/JPG textures.
- **LLVM clang++** (`C:/Program Files/LLVM/bin`), to build `Web/Tools/HalveBasis.cpp` the first time.
- **Shader tools** in `Shaders/Build`: `dxc.exe` and `tint.exe`. Tint comes from a Dawn release and converts SPIR-V to WGSL.
- **Extern/SDL3** must be on SDL `main`, which has the WebGPU backend. The build applies `Extern/patches/SDL3-webgpu.patch` to it by itself.

## Build and run locally

The default is the game build: no editor, opens `Assets/Scenes/Terrain.scene`. `--editor` builds the engine with its editor.

```powershell
python Web/BuildWeb.py --serve
```

Then open <http://localhost:8000/>. Use `Web/serve.py`, never a plain `python -m http.server`: threads need the `Cross-Origin-Opener-Policy` / `Cross-Origin-Embedder-Policy` headers that `serve.py` sends. Keep the tab in front, since browsers pause a hidden page's frame loop.

| Option | What it does |
|---|---|
| `--mobile` | `IS_MOBILE` engine and shaders, Low quality preset, keyboard help panel hidden (touch controls are in every build, they appear on the first touch). Builds in `Build/WebMobileGame`. |
| `--editor` | the engine with its editor, in `Build/Web` (`Build/WebMobile`) instead of the game build in `Build/WebGame` |
| `--both` | desktop and mobile, one after the other |
| `--debug` | source maps and engine logging (`AX_LOG`/`AX_WARN`). Builds in `Build/WebGameDbg`. |
| `--skip-shaders` | keeps the current `Shaders/shaders.wgsl.pack` when no HLSL changed |
| `--part-mb N` | size of the split data files, default 45 (GitHub warns over 50 MB and rejects over 100 MB) |

## Publish to GitHub Pages

```powershell
python Web/BuildWeb.py --both --publish C:/benanil.github.io --push
```

This copies the desktop site to `<repo>/cengine` and the mobile site to `<repo>/cenginemobile`, commits, and pushes. `--folder` picks another folder when building a single variant. GitHub Pages can't send headers, so the page installs `coi-serviceworker.js` on the first visit and reloads once.

## What gets packed

`Web/assets.txt` lists the files and folders that go into the download (one path per line, folders whole). The build copies them to `Build/WebAssets` and changes them on the way:
- `.basis` textures are re-encoded at half resolution with the same settings (`Web/Tools/HalveBasis.cpp`).
- PNG/JPG images are halved.
- A PNG/JPG next to a `.basis` with the same name is left out, because the engine loads the `.basis`.
- `Assets/Icons` keeps full size.

The web build opens `Assets/Scenes/Terrain.scene`; the scene path is `CENGINE_GAME_SCENE` in `CMakeLists.txt` (`EditorInit` in `Source/Editor/Editor.c` for `--editor`). To ship more content, add its paths to `Web/assets.txt`, and remember that every visitor downloads all of it.

## Troubleshooting

- **The page says WebGPU is not available:** use a recent Chrome or Edge, and on Linux check `chrome://gpu`.
- **"cross origin isolation" message:** the server doesn't send COOP/COEP. Use `Web/serve.py`.
- **Rendering errors:** open DevTools and run `cengineLog` in the console. The page keeps each distinct warning and error there once; engine stdout is in `cengineOut` (only `--debug` builds log).
- **A crash with a `wasm-function[...]` offset:** build with `--debug`, then run `emsymbolizer --source=sourcemap Build/WebGameDbg/RelWithDebInfo/CEngine.wasm 0xOFFSET`.
- **`SDL3-webgpu.patch does not apply`:** SDL was updated. Re-apply the fixes by hand (see `HowWebWorks.md`) and regenerate the patch with `git -C Extern/SDL3 diff > Extern/patches/SDL3-webgpu.patch`.
