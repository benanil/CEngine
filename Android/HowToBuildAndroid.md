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

## Notes
- Files are read through `SDL_IOFromFile` (APK assets first, then app internal storage). Writes land in internal storage.
- Touch: native on screen controls shared with the web build (layout `Include/TouchControls.h`, input `Source/Platform.c`, drawing `Source/UI/TouchControls.c`). Left half = floating move stick, right half drag = look, buttons for jump, swing, run, fire, previous / next tool, camera and play / stop. Outside play mode the stick and look drag fly the editor camera.
- Logs: `adb logcat -s SDL SDL/APP`
