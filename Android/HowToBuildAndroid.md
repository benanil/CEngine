# Android build

arm64-v8a, Vulkan 1.1+ (the engine needs shaderInt16/Float16 and 16 bit storage, see Source/Rendering/Graphics.c).

## Install once
- Android Studio (or command line tools), SDK platform 36, NDK 28.2.13676358 (SDK Manager > SDK Tools), CMake 3.22+
- JDK 17
- set `ANDROID_HOME` (e.g. `C:\Users\<you>\AppData\Local\Android\Sdk`) and `JAVA_HOME`
- `adb` on PATH (platform-tools), USB debugging on the phone

## Build
    python Android/BuildAndroid.py --install

Steps: `Shaders/CompileShaders.py --mobile --format spv`, stage `Web/assets.txt` files into `Android/assets`
(full size textures, baked `.basis`/`.abm`/`.qoa`, same gameplay set as web), `gradlew assembleDebug`
(CMake builds libSDL3.so + libCEngine.so with `CENGINE_BAKE_ASSETS`, `IS_MOBILE`), adb install.

Assets must be baked by the desktop engine first (Cache/RuntimeImages, .abm, .basis, .qoa), nothing is baked on the device.

Textures: android and web load the mobile variant of every `.basis`, `name.m.basis` (XUASTC LDR 8x8, ASTC 8x8 pages on the phone, BC7 on desktop browsers),
written by the desktop engine next to the desktop file (Source/AssetManagement/ImageBake.c, Terrain.c, TerrainGrass.c). Run the desktop engine once after
changing sources so the `.m.basis` files exist; the staging scripts ship only `.m.basis`. Terrain albedo layers are 512 there, scene textures lose their top
mips at load (`SCENE_TEXTURE_MIP_SKIP` in Include/RenderLimits.h: android quarter, web half).

## Notes
- Files are read through `SDL_IOFromFile` (APK assets first, then app internal storage). Writes land in internal storage.
- Touch: native on screen controls shared with the web build (layout `Include/TouchControls.h`, input `Source/Platform.c`, drawing `Source/UI/TouchControls.c`). Left half = floating move stick, right half drag = look, buttons for jump, swing, run, fire, previous / next tool, camera and play / stop. Outside play mode the stick and look drag fly the editor camera.
- Logs: `adb logcat -s SDL SDL/APP`

## RenderDoc (phone)
1. Install RenderDoc 1.30+ on the PC. Phone: Android 9+, USB debugging, `adb` on PATH. The debug APK (`assembleDebug`) is debuggable, which RenderDoc needs.
2. `python Android/BuildAndroid.py --install` so the APK is on the phone.
3. RenderDoc: bottom left "Replay Context: Local" > add the phone > RenderDoc installs its Vulkan layer APK and starts the remote server (accept the prompt on the phone).
4. Launch Application tab > Executable Path: pick the CEngine package activity from the list that appears for the remote host, Launch.
5. "Capture Frame(s) Immediately" in RenderDoc, or in the engine editor Graphics window press `RenderDoc Capture` (the layer is loaded, so the in-app API is live). The capture shows up in RenderDoc and is replayed on the phone.
