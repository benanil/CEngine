cmake_minimum_required(VERSION 3.18) # file(ARCHIVE_EXTRACT) for the steam audio sdk

# set the output directory for built objects.
# This makes sure that the dynamic library goes into the build directory automatically.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIGURATION>")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIGURATION>")

# prevent installing to system directories. 
set(CMAKE_INSTALL_PREFIX "${CMAKE_BINARY_DIR}" CACHE INTERNAL "")

set(CMAKE_MSVC_PARALLEL_COMPILE OFF)

# Declare the project
project(CEngine)

option(CENGINE_GAME "Game build without the editor" OFF)
# the shipped game runs on a PC without the Visual C++ Redistributable: the runtime is linked into the exe and into
# every library built here (set before add_subdirectory). not for the editor, it shares its heap with Gameplay.dll
if(CENGINE_GAME)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# the CPU SHA instructions of Source/Network/Sha256Dispatch.c, which picks at runtime with the same conditions
function(cengine_add_sha256 target)
    set(sha ${CMAKE_SOURCE_DIR}/Extern/SHA-Intrinsics)
    target_sources(${target} PRIVATE ${sha}/sha256.c)
    # apple: one build can hold both CPUs, Sha256Dispatch.c includes the right file itself
    if(EMSCRIPTEN OR APPLE)
        return()
    endif()
    if(ANDROID OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        if(NOT MSVC)
            target_sources(${target} PRIVATE ${sha}/sha256-arm.c)
            set_source_files_properties(${sha}/sha256-arm.c PROPERTIES COMPILE_OPTIONS "-march=armv8-a+crypto")
        endif()
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x86|i[3-6]86)$")
        target_sources(${target} PRIVATE ${sha}/sha256-x86.c)
        if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
            set_source_files_properties(${sha}/sha256-x86.c PROPERTIES COMPILE_OPTIONS "-msse4.1;-msha")
        endif()
    endif()
endfunction()

option(CENGINE_TESTS "Build unit tests only" OFF)

if(CENGINE_TESTS)
    set(SDL_SHARED ON)
    add_subdirectory(Extern/SDL3 EXCLUDE_FROM_ALL)
    add_subdirectory(Extern/box3d)

    add_executable(RenderSetTests
        Tests/RenderSetTests.c
        Source/Rendering/RenderSet.c
        Source/Memory.c
        Source/Algorithm.c
        Source/Platform.c
        Source/DataStructures/Array.c
        Source/FileSystem.c
        Source/CTex.c
        Extern/tlsf.c
    )

    target_include_directories(RenderSetTests PRIVATE
        ${CMAKE_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/Source
    )

    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(RenderSetTests PRIVATE -mavx2 -mf16c -mfma -g)
    elseif(MSVC)
        target_compile_options(RenderSetTests PRIVATE /arch:AVX2)
    endif()

    target_link_libraries(RenderSetTests PRIVATE SDL3::SDL3 box3d::box3d)
    if(WIN32)
        target_link_libraries(RenderSetTests PRIVATE Dbghelp dwmapi)
    endif()

    set_property(TARGET RenderSetTests PROPERTY VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

    # miniperf comparison of RenderSet_CompactEntities, run from an admin shell
    add_executable(RenderSetBench
        Tests/RenderSetBench.c
        Source/Rendering/RenderSet.c
        Source/Memory.c
        Source/Algorithm.c
        Source/Platform.c
        Source/DataStructures/Array.c
        Source/FileSystem.c
        Source/CTex.c
        Extern/tlsf.c
    )
    target_include_directories(RenderSetBench PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/Source ${CMAKE_SOURCE_DIR}/Tests)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(RenderSetBench PRIVATE -mavx2 -mf16c -mfma -g -O2)
    elseif(MSVC)
        target_compile_options(RenderSetBench PRIVATE /arch:AVX2 /O2)
    endif()
    target_link_libraries(RenderSetBench PRIVATE SDL3::SDL3 box3d::box3d)
    if(WIN32)
        target_link_libraries(RenderSetBench PRIVATE Dbghelp dwmapi)
    endif()

    # a small heap budget, so that it runs out. any argument shows the message box
    add_executable(MemoryTests
        Tests/MemoryTests.c
        Source/Memory.c
        Source/Algorithm.c
        Source/Platform.c
        Source/DataStructures/Array.c
        Source/FileSystem.c
        Source/CTex.c
        Extern/tlsf.c
    )
    target_include_directories(MemoryTests PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/Source)
    target_compile_definitions(MemoryTests PRIVATE TLSF_MEMORY_SIZE=16777216ull)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(MemoryTests PRIVATE -mavx2 -mf16c -mfma -g)
    elseif(MSVC)
        target_compile_options(MemoryTests PRIVATE /arch:AVX2)
    endif()
    target_link_libraries(MemoryTests PRIVATE SDL3::SDL3 box3d::box3d)
    if(WIN32)
        target_link_libraries(MemoryTests PRIVATE Dbghelp dwmapi)
    endif()

    add_executable(NetTests Tests/NetTests.c Source/Network/Net.c Source/Network/NetSocket.c Source/Network/Sha256Dispatch.c)
    cengine_add_sha256(NetTests)
    target_include_directories(NetTests PRIVATE ${CMAKE_SOURCE_DIR})
    target_link_libraries(NetTests PRIVATE SDL3::SDL3)
    if(WIN32)
        target_link_libraries(NetTests PRIVATE ws2_32)
    endif()

    add_executable(JobSystemTests Tests/JobSystemTests.c Source/JobSystem.c)
    target_include_directories(JobSystemTests PRIVATE ${CMAKE_SOURCE_DIR})
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(JobSystemTests PRIVATE -mavx2 -mf16c -mfma -g)
    elseif(MSVC)
        target_compile_options(JobSystemTests PRIVATE /arch:AVX2)
    endif()
    target_link_libraries(JobSystemTests PRIVATE SDL3::SDL3)

    enable_testing()
    add_test(NAME RenderSet COMMAND RenderSetTests)
    add_test(NAME Memory COMMAND MemoryTests)
    add_test(NAME Net COMMAND NetTests)
    add_test(NAME JobSystem COMMAND JobSystemTests)
    return()
endif()

if ((APPLE AND NOT CMAKE_SYSTEM_NAME MATCHES "Darwin") OR EMSCRIPTEN)
    set(BUILD_SHARED_LIBS OFF CACHE INTERNAL "")    # Disable shared builds on platforms where it does not make sense to use them
    set(SDL_SHARED OFF)
else()
    set(SDL_SHARED ON)
endif()

# if(MSVC)
#     if(NOT CMAKE_GENERATOR STREQUAL "Ninja")
#         add_definitions(/MP)				# parallelize each target, unless Ninja is the generator
#     endif()
# endif()

# Set the name of the executable
set(EXECUTABLE_NAME ${PROJECT_NAME})

include_directories(${CMAKE_SOURCE_DIR})

if(ANDROID)
    # SDLActivity loads libCEngine.so and calls SDL_main (SDL_main.h renames main)
    add_library(${EXECUTABLE_NAME} SHARED)
else()
    add_executable(${EXECUTABLE_NAME})
endif()

if(NOT EMSCRIPTEN AND NOT ANDROID AND NOT CENGINE_GAME)
    find_package(OpenMP)
endif()
if (OPENMP_FOUND)
    set (CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${OpenMP_C_FLAGS}")
    set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${OpenMP_CXX_FLAGS}")
    set (CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${OpenMP_EXE_LINKER_FLAGS}")
endif()

set(BASIS_ENCODER_SOURCES
    Extern/basis_universal/encoder/basisu_enc.cpp
    Extern/basis_universal/encoder/basisu_comp.cpp
    Extern/basis_universal/encoder/basisu_frontend.cpp
    Extern/basis_universal/encoder/basisu_backend.cpp
    Extern/basis_universal/encoder/basisu_basis_file.cpp
    Extern/basis_universal/encoder/basisu_etc.cpp
    Extern/basis_universal/encoder/basisu_gpu_texture.cpp
    Extern/basis_universal/encoder/basisu_pvrtc1_4.cpp
    Extern/basis_universal/encoder/basisu_resampler.cpp
    Extern/basis_universal/encoder/basisu_resample_filters.cpp
    Extern/basis_universal/encoder/basisu_ssim.cpp
    Extern/basis_universal/encoder/basisu_uastc_enc.cpp
    Extern/basis_universal/encoder/basisu_astc_ldr_common.cpp
    Extern/basis_universal/encoder/basisu_astc_ldr_encode.cpp
    Extern/basis_universal/encoder/basisu_astc_ldr_fencode.cpp
    Extern/basis_universal/encoder/basisu_astc_hdr_common.cpp
    Extern/basis_universal/encoder/basisu_astc_hdr_6x6_enc.cpp
    Extern/basis_universal/encoder/basisu_uastc_hdr_4x4_enc.cpp
    Extern/basis_universal/encoder/basisu_bc7enc.cpp
    Extern/basis_universal/encoder/basisu_xbc7_encode.cpp
    Extern/basis_universal/encoder/basisu_kernels_sse.cpp
    Extern/basis_universal/encoder/basisu_tinyexr.cpp
    Extern/basis_universal/encoder/jpgd.cpp
    Extern/basis_universal/encoder/pvpngreader.cpp
    Extern/basis_universal/encoder/basisu_opencl.cpp
    Source/BasisCompressWrapper.cpp
    Extern/basis_universal/transcoder/basisu_transcoder.cpp
    Extern/basis_universal/encoder/3rdparty/android_astc_decomp.cpp
    Extern/ufbx.c
    # Extern/basis_universal/encoder/3rdparty/exr_reader.hh
    # Extern/basis_universal/encoder/3rdparty/qoi.h
    # Extern/basis_universal/encoder/3rdparty/streamreader.hh
    # Extern/basis_universal/encoder/3rdparty/tinydds.h
    # Extern/basis_universal/encoder/3rdparty/tinyexr.h
)

# CENGINE_BAKE_ASSETS (defines BAKE_ASSETS): the build loads assets the desktop engine already baked and never bakes,
# imports or writes a cache itself: .abm meshes, .bdc/.basis images, the Cache/RuntimeImages basis cache, .qoa audio.
# leaves out the FBX/OBJ importer (ufbx), the basis encoder and the audio converters. on for web and android
if(EMSCRIPTEN OR ANDROID)
    set(CENGINE_BAKE_ASSETS_DEFAULT ON)
else()
    set(CENGINE_BAKE_ASSETS_DEFAULT OFF)
endif()
option(CENGINE_BAKE_ASSETS "Load prebaked assets only, no runtime baking or caching" ${CENGINE_BAKE_ASSETS_DEFAULT})
if(CENGINE_BAKE_ASSETS)
    list(REMOVE_ITEM BASIS_ENCODER_SOURCES Extern/ufbx.c)
    list(FILTER BASIS_ENCODER_SOURCES EXCLUDE REGEX "^Extern/basis_universal/encoder/")
endif()

foreach(src ${BASIS_ENCODER_SOURCES})
    set_source_files_properties(${src} PROPERTIES
        COMPILE_DEFINITIONS "NOMINMAX;BASISU_SUPPORT_ZSTD=0;BASISD_SUPPORT_KTX2_ZSTD=0"
    )
endforeach()

if(MSVC)
    foreach(src ${BASIS_ENCODER_SOURCES})
        set_source_files_properties(${src} PROPERTIES
            COMPILE_OPTIONS "/wd4244;/wd4267;/wd4018;/wd4005;$<$<AND:$<CONFIG:Debug>,$<COMPILE_LANGUAGE:CXX>>:/O2>"
        )
    endforeach()
    # the encoder (C++) is optimized in Debug too, unoptimized it takes minutes to bake textures.
    # /O2 can't be combined with /RTC1, the engine is C and keeps it
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
endif()

set_source_files_properties(
    Extern/basis_universal/transcoder/basisu_transcoder.cpp
    PROPERTIES COMPILE_DEFINITIONS
    "NOMINMAX;BASISD_SUPPORT_PVRTC2=0;BASISD_SUPPORT_FXT1=0;BASISD_SUPPORT_ATC=0;BASISD_SUPPORT_KTX2_ZSTD=0;BASISU_SUPPORT_ZSTD=0"
)

target_sources(${EXECUTABLE_NAME} PRIVATE
    Source/Main.c
    Source/Profiler.c
    Source/StatsOverlay.c
    Source/Language.c
    Source/ProfilerBench.c
    Source/RenderDoc.c
    Source/DataStructures/Array.c
    Extern/tlsf.c
    Extern/mikktspace.c
    Extern/ExternAll.cpp

    Source/Animation.c
    Source/ScriptHost.c
    Source/Algorithm.c
    Source/Async.c
    Source/JobSystem.c
    Source/ParallelFor.c
    Source/Memory.c
    Source/FileSystem.c
    Source/CTex.c
    Source/Platform.c
    Source/AnimationBake.c
    Source/Raycast.c
    Source/Scene.c
    Source/SceneBundleCache.c
    Source/SceneBundleAuthoring.c
    Source/SelfTest.c
    Source/SceneSerializer.c
    Source/Material.c
    Source/DemoScene.c
    Source/DDSTexture.c
    Source/Physics.c
    Source/DynamicMover.c
    Source/Ragdoll.c
    Source/Network/Net.c
    Source/Network/NetSocket.c
    Source/Network/Sha256Dispatch.c

    Source/Audio/Audio.c
    Source/Audio/AudioMixer.c
    Source/Audio/AudioClip.c

    Source/Terrain/Terrain.c
    Source/Terrain/TerrainMap.c
    Source/Terrain/TerrainMaterial.c
    Source/Terrain/TerrainFoliage.c
    Source/Terrain/TerrainGrass.c
    Source/Terrain/TerrainDensity.c
    Source/Terrain/TerrainEdit.c
    Source/Terrain/TerrainMesh.c
    Source/Terrain/MarchingMesher.c
    Source/Terrain/MarchingTerrain.c


    Source/Rendering/Graphics.c
    Source/Rendering/MeshCapture.c
    Source/Rendering/Rendering.c
    Source/Rendering/RenderSet.c
    Source/Rendering/RenderingPipelines.c
    Source/Rendering/RenderingCompute.c
    Source/Rendering/RenderingDraw.c
    Source/Rendering/Particles.c
    Source/Rendering/Shadow.c
    Source/Rendering/ReflectionProbes.c
    Source/Rendering/ShaderPack.c
    Source/Rendering/WeatherManager.c

    Source/UI/KBTextShape.c
    Source/UI/Slug.c
    Source/UI/UIRenderer.c
    Source/UI/UIText.c
    Source/UI/UIWindow.c
    Source/UI/DragDrop.c
    Source/UI/TouchControls.c
    Source/UI/IconAtlas.c

    Source/AssetManagement/GLTFParser.c
    Source/AssetManagement/FBX.c
    Source/AssetManagement/SceneNormalize.c
    Source/AssetManagement/MeshBake.c
    Source/AssetManagement/ImageBake.c
    Source/AssetManagement/MeshBuilder.c
    Source/AssetManagement/Rock.c
    Source/AssetManagement/TreeGen.c
    Source/AssetManagement/TreeImpostor.c
    Source/AssetManagement/TreeCut.c
    Source/AssetManagement/PropGen.c
    Source/AssetManagement/AssetManager.c
    Source/AssetManagement/BasisBinding.cpp
    Source/AssetManagement/TextureSystem.c
    
    ${BASIS_ENCODER_SOURCES}
)

# CENGINE_GAME (defines GAME_BUILD): the shipped game. no editor windows, gizmos, importers or tab bar, Source/GameShell.c
# stands in for them and opens CENGINE_GAME_SCENE. what the game loads is the Web/assets.txt manifest, baked by the
# desktop engine. Build/Publish.py (or the editor Publish window) builds it for every platform
set(CENGINE_GAME_SCENE "Assets/Scenes/Terrain.scene" CACHE STRING "scene the game build opens")
option(CENGINE_DEV "game build with the developer panel of the gameplay module" OFF)
if(CENGINE_GAME)
    target_sources(${EXECUTABLE_NAME} PRIVATE Source/GameShell.c)
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE GAME_BUILD=1 GAME_START_SCENE="${CENGINE_GAME_SCENE}")
    # no console window next to the published game (SDL_main.h brings the WinMain)
    set_target_properties(${EXECUTABLE_NAME} PROPERTIES WIN32_EXECUTABLE TRUE)
    if(CENGINE_DEV)
        target_compile_definitions(${EXECUTABLE_NAME} PRIVATE GAME_DEV=1)
    endif()
else()
    target_sources(${EXECUTABLE_NAME} PRIVATE
        Source/Editor/Editor.c
        Source/Editor/Window/AssetsEditor.c
        Source/Editor/Window/SceneEditor.c
        Source/Editor/Window/TerrainEditor.c
        Source/Editor/Window/ConsoleEditor.c
        Source/Editor/EditorGizmo.c
        Source/Editor/Lights.c
        Source/Editor/Inspector.c
        Source/Editor/MaterialInspector.c
        Source/Editor/MaterialPreview.c
        Source/Editor/SceneTree.c
        Source/Editor/ImportDetail.c
        Source/Editor/Window/TexturesWindow.c
        Source/Editor/Window/AudioWindow.c
        Source/Editor/Window/AudioTestScenes.c
        Source/Editor/Window/ParticleDemo.c
        Source/Editor/Window/SSRDemo.c
        Source/Editor/Window/TreeEditor.c
        Source/Editor/PopupWindows.c
        Source/Editor/Window/GraphicsWindow.c
        Source/Editor/Window/SettingsWindow.c
        Source/Editor/Window/TestWindow.c
        Source/Editor/Window/PublishWindow.c
        Source/Editor/Window/SceneViewWindow.c
    )
endif()

# name, version and icon of the shipped game, set by Build/Publish.py. AppInfo.h is read by C and info.rc
set(CENGINE_APP_NAME "" CACHE STRING "game name: exe name, window title, save folder. empty: engine defaults")
set(CENGINE_APP_VERSION "0.1.0" CACHE STRING "major.minor.patch")
set(CENGINE_APP_COMPANY "" CACHE STRING "company in the exe properties and the save folder path")
set(CENGINE_APP_ICON "" CACHE STRING ".ico of the windows exe, empty: Assets/Icons/CLogo.ico")
set(APP_INFO "// written by CMakeLists.txt\n")
if(CENGINE_APP_NAME)
    set(APP_COMPANY "${CENGINE_APP_COMPANY}")
    if(NOT APP_COMPANY)
        set(APP_COMPANY "${CENGINE_APP_NAME}")
    endif()
    string(APPEND APP_INFO "#define APP_NAME \"${CENGINE_APP_NAME}\"\n#define APP_COMPANY \"${APP_COMPANY}\"\n")
    # every source sees these, the gameplay module too: window and menu title, save folder name
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE
        GAME_WINDOW_TITLE="${CENGINE_APP_NAME}" APPLICATION_NAME="${CENGINE_APP_NAME}")
    if(NOT ANDROID AND NOT EMSCRIPTEN) # java loads libCEngine.so and the web scripts expect CEngine.js
        set_target_properties(${EXECUTABLE_NAME} PROPERTIES OUTPUT_NAME "${CENGINE_APP_NAME}")
    endif()
endif()
string(REPLACE "." "," APP_VERSION_COMMAS "${CENGINE_APP_VERSION}")
string(APPEND APP_INFO "#define APP_VERSION \"${CENGINE_APP_VERSION}\"\n#define APP_VERSION_COMMAS ${APP_VERSION_COMMAS},0\n")
if(CENGINE_APP_ICON)
    get_filename_component(APP_ICON_PATH "${CENGINE_APP_ICON}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    string(APPEND APP_INFO "#define APP_ICON \"${APP_ICON_PATH}\"\n")
endif()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/Generated/AppInfo.h" CONTENT "${APP_INFO}" @ONLY)
target_include_directories(${EXECUTABLE_NAME} PRIVATE "${CMAKE_BINARY_DIR}/Generated")

if(WIN32)
    target_sources(${EXECUTABLE_NAME} PRIVATE Source/Windows/info.rc)
endif()

# ---------------------------------------------------------------------------------------------
# Gameplay and native C scripts (Include/Script.h), new files are picked up by the next build
# the gameplay folder: Source/Gameplay is the template. a repository cloned to Source/Game (git ignored)
# replaces it, -DCENGINE_GAMEPLAY_DIR=path picks any other folder
# CENGINE_HOT_RELOAD: the gameplay becomes Gameplay.dll, the running engine rebuilds and swaps it.
# off: linked into the executable. use off for shipping builds
if(WIN32 AND NOT ANDROID AND NOT EMSCRIPTEN AND NOT CENGINE_GAME)
    set(CENGINE_HOT_RELOAD_DEFAULT ON)
else()
    set(CENGINE_HOT_RELOAD_DEFAULT OFF)
endif()
option(CENGINE_HOT_RELOAD "Build the gameplay as a hot reloadable dll (Windows)" ${CENGINE_HOT_RELOAD_DEFAULT})

set(CENGINE_GAMEPLAY_DIR "" CACHE PATH "gameplay sources, empty: Source/Game when it has a module, else Source/Gameplay")
# watched so that cloning or removing Source/Game reconfigures
file(GLOB CENGINE_GAME_PROBE CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/Source/Game/GameplayModule.c")
if(CENGINE_GAMEPLAY_DIR)
    get_filename_component(CENGINE_GAMEPLAY_PATH "${CENGINE_GAMEPLAY_DIR}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
elseif(CENGINE_GAME_PROBE)
    set(CENGINE_GAMEPLAY_PATH "${CMAKE_SOURCE_DIR}/Source/Game")
else()
    set(CENGINE_GAMEPLAY_PATH "${CMAKE_SOURCE_DIR}/Source/Gameplay")
endif()
file(RELATIVE_PATH CENGINE_GAMEPLAY_RELATIVE "${CMAKE_SOURCE_DIR}" "${CENGINE_GAMEPLAY_PATH}")
message(STATUS "CEngine gameplay: ${CENGINE_GAMEPLAY_RELATIVE}")

file(GLOB_RECURSE CENGINE_GAMEPLAY_SOURCES CONFIGURE_DEPENDS "${CENGINE_GAMEPLAY_PATH}/*.c")

# every Scripts/Name.c defines Script_Name, the registry lists them
file(GLOB CENGINE_SCRIPTS CONFIGURE_DEPENDS "${CENGINE_GAMEPLAY_PATH}/Scripts/*.c")
set(CENGINE_SCRIPT_DECLS "")
set(CENGINE_SCRIPT_LIST "")
foreach(script ${CENGINE_SCRIPTS})
    get_filename_component(name "${script}" NAME_WE)
    string(APPEND CENGINE_SCRIPT_DECLS "extern const ScriptDesc Script_${name};\n")
    string(APPEND CENGINE_SCRIPT_LIST "    &Script_${name},\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/ScriptRegistry.gen.c" CONTENT
"// written by CMakeLists.txt from @CENGINE_GAMEPLAY_RELATIVE@/Scripts
#include \"Include/Script.h\"
@CENGINE_SCRIPT_DECLS@
const ScriptDesc* const gScriptRegistry[] = {
@CENGINE_SCRIPT_LIST@    NULL
};
" @ONLY)
list(APPEND CENGINE_GAMEPLAY_SOURCES "${CMAKE_BINARY_DIR}/ScriptRegistry.gen.c")

if(NOT CENGINE_HOT_RELOAD)
    target_sources(${EXECUTABLE_NAME} PRIVATE ${CENGINE_GAMEPLAY_SOURCES})
endif()

set_property(TARGET ${EXECUTABLE_NAME} PROPERTY CXX_STANDARD 17)
set_property(TARGET ${EXECUTABLE_NAME} PROPERTY CXX_STANDARD_REQUIRED ON)

# if(WIN32)
#     target_compile_definitions(${EXECUTABLE_NAME} PRIVATE SDL_GPU_D3D12=1)
#     
#     set(SDL_GPU_DXGI ON CACHE BOOL "" FORCE)
#     set(SDL_GPU_D3D12 ON CACHE BOOL "" FORCE)
#     
#     target_link_libraries(${EXECUTABLE_NAME} PUBLIC d3d12 dxgi dxguid)
# endif()

# ---------------------------------------------------------------------------------------------
# Web: SDL GPU WebGPU backend (experimental, SDL main). needs asyncify for device creation and
# pthreads for the job system, so the page must be served with COOP/COEP headers (Web/serve.py)
if(EMSCRIPTEN)
    set(SDL_WEBGPU ON CACHE BOOL "" FORCE)
    set(SDL_WEBGPU_EMSCRIPTEN ON CACHE BOOL "" FORCE)
    set(SDL_PTHREADS ON CACHE BOOL "" FORCE)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -pthread")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -pthread")
    set(CMAKE_EXECUTABLE_SUFFIX ".html")
    set(CENGINE_WEB_THREADS 16 CACHE STRING "pthread pool size of the web build")
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE IS_WEB=1 AX_WEB_THREADS=${CENGINE_WEB_THREADS})

    # Web/assets.txt: one path per line, relative to the repo root, mounted at the same path in MEMFS.
    # Web/BuildWeb.py points CENGINE_WEB_ASSET_ROOT at a staged copy with half size textures
    set(CENGINE_WEB_ASSET_ROOT "${CMAKE_SOURCE_DIR}" CACHE PATH "folder the Web/assets.txt paths are packed from")
    set(CENGINE_WEB_PRELOAD "")
    file(STRINGS "${CMAKE_SOURCE_DIR}/Web/assets.txt" CENGINE_WEB_ASSETS)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/Web/assets.txt") # re-read on edit
    foreach(asset ${CENGINE_WEB_ASSETS})
        string(STRIP "${asset}" asset)
        if(asset STREQUAL "" OR asset MATCHES "^#" OR asset MATCHES "^stream ")
            continue() # "stream" entries are packed after the build (Web/BuildWeb.py) and fetched after startup
        endif()
        if(NOT EXISTS "${CENGINE_WEB_ASSET_ROOT}/${asset}")
            message(WARNING "Web/assets.txt entry is missing, not packed: ${asset}") # CI: baked assets are not in git
            continue()
        endif()
        # SHELL: keeps each flag with its path, cmake de-duplicates repeated bare "--preload-file" options
        list(APPEND CENGINE_WEB_PRELOAD "SHELL:--preload-file \"${CENGINE_WEB_ASSET_ROOT}/${asset}@/${asset}\"")
    endforeach()

    target_link_options(${EXECUTABLE_NAME} PRIVATE
        -pthread
        -sPTHREAD_POOL_SIZE=${CENGINE_WEB_THREADS}
        -sASYNCIFY=1
        -sASYNCIFY_STACK_SIZE=65536
        -sALLOW_MEMORY_GROWTH=1
        -sINITIAL_MEMORY=512MB
        -sMAXIMUM_MEMORY=4GB
        -sSTACK_SIZE=8MB
        -sDEFAULT_PTHREAD_STACK_SIZE=2MB
        -sENVIRONMENT=web,worker
        -sEXIT_RUNTIME=0
        --use-port=emdawnwebgpu
        --profiling-funcs # function names in browser stack traces
        -sFORCE_FILESYSTEM=1 # the streamed data package (CEngine.stream.js) adds files after startup
        -sEXPORTED_RUNTIME_METHODS=FS_createPath,FS_createDataFile,FS_createPreloadedFile,addRunDependency,removeRunDependency
        --shell-file "${CMAKE_SOURCE_DIR}/Web/shell.html"
        ${CENGINE_WEB_PRELOAD})
    set_property(TARGET ${EXECUTABLE_NAME} APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_SOURCE_DIR}/Web/shell.html" "${CMAKE_SOURCE_DIR}/Web/assets.txt")
endif()

# Configure SDL by calling its CMake file.
# we use EXCLUDE_FROM_ALL so that its install targets and configs don't
# pollute upwards into our configuration.
add_subdirectory(Extern/SDL3 EXCLUDE_FROM_ALL)

target_include_directories(${EXECUTABLE_NAME} PRIVATE
    Extern/basis_universal
    Extern/basis_universal/encoder
    Extern/basis_universal/transcoder
)

if(EMSCRIPTEN)
    # wasm simd128, emscripten maps SSE up to 4.2 onto it. no f16c on wasm so the AVX2 paths stay off
    target_compile_options(${EXECUTABLE_NAME} PRIVATE -msimd128 -msse4.2 -pthread
        -Wno-incompatible-pointer-types -Wno-int-conversion -Wno-incompatible-function-pointer-types)
elseif(ANDROID)
    # arm64-v8a only: NEON is baseline, no x86 flags. build with -DANDROID_ABI=arm64-v8a
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE AX_ENABLE_LOGGING=1) # AX_WARN/AX_ERROR to logcat (tag SDL/APP)
    target_compile_options(${EXECUTABLE_NAME} PRIVATE -march=armv8-a+fp16
        -Wno-incompatible-pointer-types -Wno-int-conversion -Wno-incompatible-function-pointer-types)
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(${EXECUTABLE_NAME} PRIVATE -mavx2 -mf16c -mfma)
elseif(MSVC)
    target_compile_options(${EXECUTABLE_NAME} PRIVATE /arch:AVX2)
    # calling a function that has no declaration: only a warning here, an error for clang (web, android)
    target_compile_options(${EXECUTABLE_NAME} PRIVATE $<$<COMPILE_LANGUAGE:C>:/we4013>)
    # symbols for profilers, optimization stays on. /OPT is restated because /DEBUG turns it off.
    # /Z7 keeps them in the .obj (the linker still writes the pdb): compiler caches (sccache in CI) can't store /Zi
    target_compile_options(${EXECUTABLE_NAME} PRIVATE $<$<CONFIG:Release>:/Z7>)
    target_link_options(${EXECUTABLE_NAME} PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm" AND NOT ANDROID AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64")
    target_compile_options(${EXECUTABLE_NAME} PRIVATE -mfpu=neon)
endif()

#target_link_options(${EXECUTABLE_NAME} PRIVATE $<$<CONFIG:Release>:/fsanitize=address>)

target_compile_definitions(${EXECUTABLE_NAME} PRIVATE
    BASISU_NO_ITERATOR_DEBUG_LEVEL
)
if(CENGINE_BAKE_ASSETS)
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE BAKE_ASSETS=1)
endif()

if(MSVC)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -nostdlib")
    list(REMOVE_ITEM CMAKE_CXX_IMPLICIT_LINK_LIBRARIES stdc++)
    # Prevent CMake from implicitly adding standard library link arguments
    set_target_properties(${EXECUTABLE_NAME} PROPERTIES 
        LINK_DEPENDS_NO_SHARED TRUE
    )
endif()

# Link SDL to our executable. This also makes its include directory available to us. 
if(WIN32)
    target_link_libraries(${EXECUTABLE_NAME} PUBLIC Dbghelp dwmapi) # crash handler stack walk
endif()

if(ANDROID)
    target_link_libraries(${EXECUTABLE_NAME} PUBLIC log android vulkan)
endif()

if(WIN32)
    target_link_libraries(${EXECUTABLE_NAME} PUBLIC ws2_32) # Source/Network
endif()
cengine_add_sha256(${EXECUTABLE_NAME})

target_link_libraries(${EXECUTABLE_NAME} PUBLIC SDL3::SDL3) # If using satelite libraries, SDL must be the last item in the list.

# the engine and Gameplay.dll have to share one set of physics worlds
if(CENGINE_HOT_RELOAD)
    set(CENGINE_SHARED_LIBS_BEFORE ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS ON)
    add_subdirectory(Extern/box3d)
    set(BUILD_SHARED_LIBS ${CENGINE_SHARED_LIBS_BEFORE})
else()
    add_subdirectory(Extern/box3d)
endif()

# "C:/Program Files/LLVM/lib/libomp.lib"
target_link_libraries(${EXECUTABLE_NAME} PRIVATE box3d::box3d)

# ---------------------------------------------------------------------------------------------
# Audio
# wav/ogg/mp3 -> qoa conversion (stb_vorbis, dr_mp3) unless CENGINE_BAKE_ASSETS: then only .qoa files load
# CENGINE_STEAM_AUDIO: HRTF, physics driven occlusion and real time reflections. the sdk is downloaded
#   once into Extern/steamaudio (gitignored). Windows: python Build/BuildPhonon.py swaps the 53 MB prebuilt
#   phonon.dll for a 7 MB source build. off: built-in panning/ITD/head shadow spatializer, no deps
if(EMSCRIPTEN OR ANDROID OR IOS)
    set(CENGINE_STEAM_AUDIO_DEFAULT OFF)
else()
    set(CENGINE_STEAM_AUDIO_DEFAULT ON)
endif()
option(CENGINE_STEAM_AUDIO "Use Steam Audio for 3D sound (downloads the SDK)" ${CENGINE_STEAM_AUDIO_DEFAULT})

if(NOT CENGINE_BAKE_ASSETS)
    target_sources(${EXECUTABLE_NAME} PRIVATE Source/Audio/AudioVorbis.c)
endif()

if(CENGINE_STEAM_AUDIO)
    set(STEAMAUDIO_VERSION "4.8.1")
    set(STEAMAUDIO_DIR "${CMAKE_SOURCE_DIR}/Extern/steamaudio")
    if(WIN32)
        set(STEAMAUDIO_PLATFORM "windows-x64")
        set(STEAMAUDIO_LINK "${STEAMAUDIO_DIR}/lib/windows-x64/phonon.lib")
        set(STEAMAUDIO_RUNTIME "${STEAMAUDIO_DIR}/lib/windows-x64/phonon.dll")
    elseif(APPLE)
        set(STEAMAUDIO_PLATFORM "osx")
        set(STEAMAUDIO_LINK "${STEAMAUDIO_DIR}/lib/osx/libphonon.dylib")
        set(STEAMAUDIO_RUNTIME "${STEAMAUDIO_LINK}")
    else()
        set(STEAMAUDIO_PLATFORM "linux-x64")
        set(STEAMAUDIO_LINK "${STEAMAUDIO_DIR}/lib/linux-x64/libphonon.so")
        set(STEAMAUDIO_RUNTIME "${STEAMAUDIO_LINK}")
    endif()

    if(NOT EXISTS "${STEAMAUDIO_DIR}/include/phonon.h" OR NOT EXISTS "${STEAMAUDIO_LINK}")
        set(STEAMAUDIO_ZIP "${CMAKE_BINARY_DIR}/steamaudio_${STEAMAUDIO_VERSION}.zip")
        if(NOT EXISTS "${STEAMAUDIO_ZIP}")
            message(STATUS "Downloading Steam Audio ${STEAMAUDIO_VERSION} (~180 MB, once)")
            file(DOWNLOAD "https://github.com/ValveSoftware/steam-audio/releases/download/v${STEAMAUDIO_VERSION}/steamaudio_${STEAMAUDIO_VERSION}.zip"
                 "${STEAMAUDIO_ZIP}" SHOW_PROGRESS STATUS STEAMAUDIO_STATUS)
            list(GET STEAMAUDIO_STATUS 0 STEAMAUDIO_CODE)
            if(NOT STEAMAUDIO_CODE EQUAL 0)
                file(REMOVE "${STEAMAUDIO_ZIP}")
                message(FATAL_ERROR "Steam Audio download failed: ${STEAMAUDIO_STATUS}. Configure with -DCENGINE_STEAM_AUDIO=OFF to build without it")
            endif()
        endif()
        set(STEAMAUDIO_TMP "${CMAKE_BINARY_DIR}/steamaudio_extract")
        file(REMOVE_RECURSE "${STEAMAUDIO_TMP}")
        file(ARCHIVE_EXTRACT INPUT "${STEAMAUDIO_ZIP}" DESTINATION "${STEAMAUDIO_TMP}"
             PATTERNS "steamaudio/include/*" "steamaudio/lib/${STEAMAUDIO_PLATFORM}/*")
        file(COPY "${STEAMAUDIO_TMP}/steamaudio/include" DESTINATION "${STEAMAUDIO_DIR}")
        file(COPY "${STEAMAUDIO_TMP}/steamaudio/lib/${STEAMAUDIO_PLATFORM}" DESTINATION "${STEAMAUDIO_DIR}/lib")
        file(REMOVE_RECURSE "${STEAMAUDIO_TMP}")
    endif()

    target_sources(${EXECUTABLE_NAME} PRIVATE Source/Audio/AudioSteam.c)
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE AX_STEAM_AUDIO=1)
    target_link_libraries(${EXECUTABLE_NAME} PRIVATE "${STEAMAUDIO_LINK}")
    add_custom_command(TARGET ${EXECUTABLE_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${STEAMAUDIO_RUNTIME}" "$<TARGET_FILE_DIR:${EXECUTABLE_NAME}>")
endif()
message(STATUS "CEngine audio: steam audio ${CENGINE_STEAM_AUDIO}, prebaked assets only ${CENGINE_BAKE_ASSETS}")

# the engine loads one shader pack at startup, Shaders/shaders[.mobile].<format>.pack (Source/Rendering/ShaderPack.c).
# CENGINE_MOBILE: define IS_MOBILE in C/C++ and compile the mobile pack before every build.
# off: cmake leaves the packs as they are (Build/Compile.py compiles the desktop one)
if(ANDROID OR IOS)
    set(CENGINE_MOBILE_DEFAULT ON)
else()
    set(CENGINE_MOBILE_DEFAULT OFF)
endif()
option(CENGINE_MOBILE "Compile the cheaper mobile shader variants" ${CENGINE_MOBILE_DEFAULT})

if(EMSCRIPTEN)
    set(CENGINE_SHADER_FORMAT wgsl)
elseif(APPLE)
    set(CENGINE_SHADER_FORMAT msl)
else()
    set(CENGINE_SHADER_FORMAT spv)
endif()
set(CENGINE_SHADER_PACK "Shaders/shaders.${CENGINE_SHADER_FORMAT}.pack")

if(CENGINE_MOBILE)
    set(CENGINE_SHADER_PACK "Shaders/shaders.mobile.${CENGINE_SHADER_FORMAT}.pack")
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE IS_MOBILE=1)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_custom_target(MobileShaders
        COMMAND ${Python3_EXECUTABLE} Shaders/CompileShaders.py --mobile --format ${CENGINE_SHADER_FORMAT}
        BYPRODUCTS "${CMAKE_SOURCE_DIR}/${CENGINE_SHADER_PACK}"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Compiling mobile shaders"
        VERBATIM)
    add_dependencies(${EXECUTABLE_NAME} MobileShaders)
endif()

if(EMSCRIPTEN)
    # only the pack of this build is downloaded, a changed pack relinks without compiling C
    target_link_options(${EXECUTABLE_NAME} PRIVATE
        "SHELL:--preload-file \"${CMAKE_SOURCE_DIR}/${CENGINE_SHADER_PACK}@/${CENGINE_SHADER_PACK}\"")
    set_property(TARGET ${EXECUTABLE_NAME} APPEND PROPERTY LINK_DEPENDS "${CMAKE_SOURCE_DIR}/${CENGINE_SHADER_PACK}")
endif()

if(CENGINE_HOT_RELOAD)
    # the dll imports the engine functions from the executable, engine data needs AX_ENGINE_DATA
    set_target_properties(${EXECUTABLE_NAME} PROPERTIES ENABLE_EXPORTS ON WINDOWS_EXPORT_ALL_SYMBOLS ON)
    target_compile_definitions(${EXECUTABLE_NAME} PRIVATE AX_HOT_RELOAD=1 CENGINE_BUILD_DIR="${CMAKE_BINARY_DIR}"
        CENGINE_GAMEPLAY_DIR="${CENGINE_GAMEPLAY_RELATIVE}")

    add_library(Gameplay SHARED ${CENGINE_GAMEPLAY_SOURCES})
    target_compile_definitions(Gameplay PRIVATE AX_SCRIPT_MODULE=1
        $<TARGET_PROPERTY:${EXECUTABLE_NAME},COMPILE_DEFINITIONS>)
    target_compile_options(Gameplay PRIVATE $<TARGET_PROPERTY:${EXECUTABLE_NAME},COMPILE_OPTIONS>)
    if(MSVC)
        target_link_options(Gameplay PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
    endif()
    target_link_libraries(Gameplay PRIVATE ${EXECUTABLE_NAME} SDL3::SDL3 box3d::box3d)
    # a plain build makes both, the script compile of the running engine builds only Gameplay
    add_custom_target(GameplayModule ALL DEPENDS Gameplay)
endif()

set_property(TARGET ${EXECUTABLE_NAME} PROPERTY VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
# on Visual Studio, set our app as the default project
set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT "${EXECUTABLE_NAME}")

# cmake -S . -B Build/Clang -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
# cmake --build Build/Clang --parallel

# cmake -S . -B Build/GCC -G Ninja -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -DCMAKE_BUILD_TYPE=Release
# cmake --build Build/GCC --parallel

# web: python Web/BuildWeb.py --serve   (see Web/HowToBuildWeb.md, it configures Build/Web with emcmake)

# tests only:
# cmake -S . -B Build/Tests -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_BUILD_TYPE=Debug -DCENGINE_TESTS=ON
# cmake --build Build/Tests --parallel