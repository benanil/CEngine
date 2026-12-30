#ifndef _GRAPHICS_
#define _GRAPHICS_

#include "Include/Graphics.h"
#include "Include/ShaderPack.h"
#include "Include/Rendering.h"
#include "Include/FileSystem.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "Include/Memory.h"
#include "Include/BasisBinding.h"
#include "Include/Random.h"
#include "Include/DDSTexture.h"

void ReflectionProbes_CreateDevice(void);  // ReflectionProbes.c
void ReflectionProbes_DestroyDevice(void);

#if !defined(PLATFORM_MACOSX)
#include "Extern/SDL3/src/video/khronos/vulkan/vulkan.h"
#endif

#include "Extern/sinfl.h"
#include "Extern/ufbx.h"
#include "Extern/tlsf.h"
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_atomic.h>

#define STBI_NO_BMP
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_GIF
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM 

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_IMPLEMENTATION

#define STBI_MALLOC(size)           ( AllocTLSF(size) )
#define STBI_FREE(ptr)              ( DeAllocTLSF(ptr) )
#define STBI_REALLOC(ptr, size)     ( ReAllocTLSF(ptr, size) )

#define STBIR_MALLOC(size, c)       ( AllocTLSF(size) )
#define STBIR_FREE(ptr, c)          ( (void)(c), DeAllocTLSF(ptr) )

#if !defined(PLATFORM_MACOSX)
#define VULKAN_MAKE_API_VERSION(variant, major, minor, patch) \
    ((((uint32_t)(variant)) << 29U) | (((uint32_t)(major)) << 22U) | (((uint32_t)(minor)) << 12U) | ((uint32_t)(patch)))
#endif

#include "Extern/stb/stb_image.h"
#include "Extern/stb/stb_image_resize2.h"


f32 g_UIDpiScale = 1.0f;
f32 g_UIUserScale = 1.0f;

void GraphicsLogTexture(const SDL_GPUTextureCreateInfo* info, const char* label)
{
#ifdef __ANDROID__
    static u64 total = 0u;
    u64 bytes = SDL_CalculateGPUTextureFormatSize(info->format, info->width, info->height, info->layer_count_or_depth);
    total += bytes;
    if (bytes >= (4u << 20)) AX_LOG("gpu texture %s %ux%ux%u fmt %d mips %u: %llu MB (total %llu MB)", label, info->width, info->height, info->layer_count_or_depth, (int)info->format, info->num_levels, bytes >> 20, total >> 20);
#else
    (void)info; (void)label;
#endif
}

void GraphicsUpdateUIScale(void)
{
    f32 scale = g_SDLWindow ? SDL_GetWindowDisplayScale(g_SDLWindow) : 1.0f;
    if (!(scale >= 1.0f)) scale = 1.0f; // 0 on failure
    g_UIDpiScale = Clampf32(Minf32(scale, 4.0f) * g_UIUserScale, 0.5f, 4.0f);
}

Graphics gGFX = {0};

extern void Quit(int rc);

/*//////////////////////////////////////////////////////////////////////////*/
/*                              Geometry Heaps                               */
/*//////////////////////////////////////////////////////////////////////////*/

// tlsf instances managing the cpu mega buffers directly, the headers live
// inside the buffers between bundle ranges
static tlsf_t g_GeometryTLSF[GeometryBuffer_Count];
static pool_t g_GeometryPool[GeometryBuffer_Count]; // the buffer itself, not next to the tlsf control
// editor mesh import allocates/shrinks geometry ranges from a worker thread, so serialize
// heap mutations against main-thread bundle add/remove. one lock per kind (each kind owns
// an independent tlsf_t) so terrain build-job workers don't serialize behind unrelated heaps
static SDL_SpinLock g_GeometryHeapLock[GeometryBuffer_Count];

static char* GeometryHeapBase(GeometryBufferKind kind)
{
    switch (kind)
    {
        case GeometryBuffer_SkinnedVertex: return (char*)gGFX.SkinnedVertexBuffer;
        case GeometryBuffer_SurfaceVertex: return (char*)gGFX.SurfaceVertexBuffer;
        case GeometryBuffer_TerrainVert:   return (char*)gGFX.TerrainVertexBuffer;
        case GeometryBuffer_TerrainIndex:  return (char*)gGFX.TerrainIndexBuffer;
        default:                           return (char*)gGFX.IndexBuffer;
    }
}

static u32 GeometryHeapStride(GeometryBufferKind kind)
{
    switch (kind)
    {
        case GeometryBuffer_SkinnedVertex: return sizeof(ASkinedVertex);
        case GeometryBuffer_SurfaceVertex: return sizeof(AVertex);
        case GeometryBuffer_TerrainVert:   return sizeof(tVertex);
        case GeometryBuffer_TerrainIndex:  return sizeof(u16);
        default:                           return sizeof(u32);
    }
}

static void InitGeometryHeaps(void)
{
    const size_t poolBytes[GeometryBuffer_Count] = {
        sizeof(ASkinedVertex) * MAX_SKINNED_SOURCE_VERTEX,
        sizeof(AVertex)       * MAX_SURFACE_VERTEX,
        sizeof(u32)           * MAX_INDEX,
        sizeof(tVertex)       * T_MAX_VERTICES,
        sizeof(u16)           * T_MAX_INDICES
    };

    for (u32 kind = 0; kind < GeometryBuffer_Count; kind++)
    {
        void* control = AllocTLSF(tlsf_size());
        tlsf_t tlsf = control ? tlsf_create(control) : NULL;
        pool_t pool = tlsf ? tlsf_add_pool(tlsf, GeometryHeapBase((GeometryBufferKind)kind), poolBytes[kind]) : NULL;
        if (!pool)
        {
            AX_ERROR("geometry heap init failed kind=%d", kind);
            if (!tlsf) DeAllocTLSF(control);
            continue;
        }
        g_GeometryTLSF[kind] = tlsf;
        g_GeometryPool[kind] = pool;
    }
}

static void GeometryUsageWalker(void* ptr, size_t size, int used, void* user)
{
    (void)ptr;
    if (used) *(u64*)user += size;
}

void GeometryHeapLogUsage(const char* when)
{
    static const char* const kNames[GeometryBuffer_Count] = { "skinned", "surface", "index", "terrain vert", "terrain index" };
    const size_t poolBytes[GeometryBuffer_Count] = {
        sizeof(ASkinedVertex) * MAX_SKINNED_SOURCE_VERTEX,
        sizeof(AVertex)       * MAX_SURFACE_VERTEX,
        sizeof(u32)           * MAX_INDEX,
        sizeof(tVertex)       * T_MAX_VERTICES,
        sizeof(u16)           * T_MAX_INDICES
    };
    for (u32 kind = 0; kind < GeometryBuffer_Count; kind++)
    {
        if (!g_GeometryTLSF[kind]) continue;
        u64 used = 0;
        SDL_LockSpinlock(&g_GeometryHeapLock[kind]);
        tlsf_walk_pool(g_GeometryPool[kind], GeometryUsageWalker, &used);
        SDL_UnlockSpinlock(&g_GeometryHeapLock[kind]);
        AX_LOG("geometry %s: %s used %llu of %llu MB", when, kNames[kind], used >> 20, (u64)poolBytes[kind] >> 20);
    }
}

static void DestroyGeometryHeaps(void)
{
    for (u32 kind = 0; kind < GeometryBuffer_Count; kind++)
    {
        if (g_GeometryTLSF[kind]) DeAllocTLSF(g_GeometryTLSF[kind]);
        g_GeometryTLSF[kind] = NULL;
    }
}

u32 GeometryHeapAlloc(GeometryBufferKind kind, u32 count, void** raw)
{
    *raw = NULL;
    if (kind < 0 || kind >= GeometryBuffer_Count) return GEOMETRY_ALLOC_FAIL;
    if (count == 0 || !g_GeometryTLSF[kind]) return GEOMETRY_ALLOC_FAIL;

    static const u32 maxCount[GeometryBuffer_Count] = {
        (u32)MAX_SKINNED_SOURCE_VERTEX,
        (u32)MAX_SURFACE_VERTEX,
        (u32)MAX_INDEX,
        T_MAX_VERTICES, T_MAX_INDICES,
    };
    if (count > maxCount[kind])
    {
        AX_WARN("geometry allocation count too large kind=%d count=%d max=%d", kind, count, maxCount[kind]);
        return GEOMETRY_ALLOC_FAIL;
    }

    // power-of-two strides align the block to the stride itself: the returned pointer
    // stays valid for SIMD-typed elements and lands exactly on an element boundary of the mega
    // buffer, so raw == base + index * stride and both access conventions agree.
    // non-power-of-two strides can't be aligned by tlsf; over allocate by stride-1 so
    // the data start (index * stride) can be rounded up past the block start instead
    size_t stride = GeometryHeapStride(kind);
    size_t align = tlsf_align_size();
    size_t bytes = (size_t)count * stride;
    if ((stride & (stride - 1u)) == 0u)
        align = stride > align ? stride : align;
    else
        bytes += stride - 1u;
    SDL_LockSpinlock(&g_GeometryHeapLock[kind]);
    void* ptr = tlsf_memalign(g_GeometryTLSF[kind], align, bytes);
    SDL_UnlockSpinlock(&g_GeometryHeapLock[kind]);
    if (!ptr) return GEOMETRY_ALLOC_FAIL;

    size_t rawOffset = (size_t)((char*)ptr - GeometryHeapBase(kind));
    *raw = ptr;
    return (u32)((rawOffset + stride - 1u) / stride);
}

void GeometryHeapShrink(GeometryBufferKind kind, void* raw, u32 offset, u32 newCount)
{
    if (!raw || newCount == 0 || !g_GeometryTLSF[kind]) return;
    size_t stride = GeometryHeapStride(kind);
    size_t dataEnd = ((size_t)offset + newCount) * stride;
    size_t newBytes = dataEnd - (size_t)((char*)raw - GeometryHeapBase(kind));
    SDL_LockSpinlock(&g_GeometryHeapLock[kind]);
    void* ptr = tlsf_realloc(g_GeometryTLSF[kind], raw, newBytes);
    SDL_UnlockSpinlock(&g_GeometryHeapLock[kind]);
    ASSERT(ptr == raw); // shrink trims in place, never moves
    (void)ptr;
}

void GeometryHeapFree(GeometryBufferKind kind, void* raw)
{
    if (!raw || !g_GeometryTLSF[kind]) return;
    SDL_LockSpinlock(&g_GeometryHeapLock[kind]);
    tlsf_free(g_GeometryTLSF[kind], raw);
    SDL_UnlockSpinlock(&g_GeometryHeapLock[kind]);
}

// samples must be 1, 2, 4, or 8
static SDL_GPUSampleCount SampleCountFromValue(u32 samples)
{
    return (SDL_GPUSampleCount)TrailingZeroCount32(samples);
}

static u32 SampleCountValue(SDL_GPUSampleCount sampleCount)
{
    return 1u << (u32)sampleCount;
}

SDL_GPUTextureFormat g_ShadowDepthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;

void GPUSubmitUpload(SDL_GPUCommandBuffer* cmd)
{
#ifdef IS_WEB
    // webgpu keeps submits in order and the released transfer buffers alive. a fence wait here is a round trip
    // through the browser's event loop: milliseconds per upload, and a whole second each while the tab is hidden
    if (!SDL_SubmitGPUCommandBuffer(cmd)) AX_WARN("upload submit failed: %s", SDL_GetError());
#else
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) { AX_WARN("upload submit failed: %s", SDL_GetError()); return; }
    SDL_WaitForGPUFences(g_GPUDevice, true, &fence, 1);
    SDL_ReleaseGPUFence(g_GPUDevice, fence);
#endif
}

bool GraphicsApplyMSAASettings(void)
{
    u32 requested = g_RenderSettings.msaaSamples;
    if      (requested >= 8u) requested = 8u;
    else if (requested >= 4u) requested = 4u;
    else if (requested >= 2u) requested = 2u;
    else requested = 1u;

    SDL_GPUSampleCount selected = SDL_GPU_SAMPLECOUNT_1;
    for (u32 i = requested; i > 0u; i >>= 1)
    {
        SDL_GPUSampleCount candidate = SampleCountFromValue(i);

        if (candidate == SDL_GPU_SAMPLECOUNT_1 ||
            (SDL_GPUTextureSupportsSampleCount(g_GPUDevice, TEX_FMT_HALF4, candidate) &&
             SDL_GPUTextureSupportsSampleCount(g_GPUDevice, TEX_FMT_D32_FLT, candidate)))
        {
            selected = candidate;
            break;  
        }
    }

    u32 selectedSamples = SampleCountValue(selected);
    if (selectedSamples != requested)
        AX_WARN("Requested MSAA %ux unsupported, using %ux", requested, selectedSamples);
    g_RenderSettings.msaaSamples = selectedSamples;

    if (g_RenderState.sceneSampleCount == selected) return false;
    g_RenderState.sceneSampleCount = selected;
    return true;
}

u32 GraphicsGetActiveMSAASamples(void)
{
    return SampleCountValue(g_RenderState.sceneSampleCount);
}

void GraphicsApplyVSync(void)
{
    static u32 applied = VSync_Count; // none yet
    u32 requested = g_RenderSettings.vsyncMode;
    if (requested == applied) return;
    applied = requested;

    // half rate presents with vsync too, GraphicsPaceFrame drops every second refresh
    SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
    if (requested == VSync_Off)
    {
        if (SDL_WindowSupportsGPUPresentMode(g_GPUDevice, g_SDLWindow, SDL_GPU_PRESENTMODE_IMMEDIATE))
            mode = SDL_GPU_PRESENTMODE_IMMEDIATE;
        else if (SDL_WindowSupportsGPUPresentMode(g_GPUDevice, g_SDLWindow, SDL_GPU_PRESENTMODE_MAILBOX))
            mode = SDL_GPU_PRESENTMODE_MAILBOX;
        else
            AX_WARN("vsync cannot be turned off on this window");
    }

    if (!SDL_SetGPUSwapchainParameters(g_GPUDevice, g_SDLWindow, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode))
        AX_WARN("failed to set present mode: %s", SDL_GetError());
}

// the gpu api has no swap interval, so half rate is a timer: one frame every two refreshes
void GraphicsPaceFrame(void)
{
    static u64 nextFrame = 0; // nanoseconds
#ifdef __EMSCRIPTEN__
    return; // requestAnimationFrame paces the browser, a sleep here would block the page
#endif
    if (g_RenderSettings.vsyncMode != VSync_Half) return;

    f64 refreshRate = 60.0;
    const SDL_DisplayMode* display = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_SDLWindow));
    if (display && display->refresh_rate_numerator > 0 && display->refresh_rate_denominator > 0)
        refreshRate = (f64)display->refresh_rate_numerator / (f64)display->refresh_rate_denominator;
    else if (display && display->refresh_rate > 0.0f)
        refreshRate = (f64)display->refresh_rate;

    nextFrame += (u64)(2.0e9 / refreshRate);
    u64 now = SDL_GetTicksNS();
    if (nextFrame > now) SDL_DelayPrecise(nextFrame - now);
    else nextFrame = now; // the frame was late, count from here
}

void GraphicsInit(bool msaa, SDL_Window* window, s32 width, s32 height)
{
    // validation layers cost cpu time on every call, debug builds only
#ifdef NDEBUG
    const bool gpuDebug = false;
#else
    const bool gpuDebug = true;
#endif

#if defined(PLATFORM_MACOSX)
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetHint(SDL_HINT_GPU_DRIVER, "metal");
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, gpuDebug);
    SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "metal");
#elif defined(__EMSCRIPTEN__)
    // experimental SDL WebGPU backend, wgsl only. validation messages go to the browser console
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetHint(SDL_HINT_GPU_DRIVER, "webgpu");
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, gpuDebug);
    SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "webgpu");
#else
    VkPhysicalDeviceFeatures vk10_features = { .shaderInt16 = VK_TRUE };

    VkPhysicalDeviceVulkan12Features vk12_features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = NULL,
        .shaderFloat16 = VK_TRUE,
        .shaderSubgroupExtendedTypes = VK_TRUE, // WaveReadLaneAt on fp16 (SPD)
    };

    VkPhysicalDeviceVulkan11Features vk11_features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &vk12_features,
        .storageBuffer16BitAccess = VK_TRUE,
        .uniformAndStorageBuffer16BitAccess = VK_TRUE,
        .shaderDrawParameters = VK_TRUE,
    };

    SDL_GPUVulkanOptions options = {
        .vulkan_api_version = VULKAN_MAKE_API_VERSION(0, 1, 2, 0),
        .feature_list = &vk11_features,
        .vulkan_10_physical_device_features = &vk10_features,
    };

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetHint(SDL_HINT_GPU_DRIVER, "vulkan");
    SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &options);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, gpuDebug);
#ifdef __ANDROID__
    // Mali reports shaderClipDistance = 0, SDL rejects the device when it is requested. the point shadow shaders
    // interpolate the clip distances and discard in the fragment shader on IS_MOBILE (same path as web)
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
#endif
    SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan");
#endif
    g_GPUDevice = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);

    CHECK_CREATE(g_GPUDevice, "GPU device");
    ShaderPackInit();
    if (!SDL_SetGPUAllowedFramesInFlight(g_GPUDevice, 3u))
    {
        AX_WARN("Failed to set GPU frames in flight: %s", SDL_GetError());
    }
    SDL_ClaimWindowForGPUDevice(g_GPUDevice, g_SDLWindow);
    if (SDL_GPUTextureSupportsFormat(g_GPUDevice, SDL_GPU_TEXTUREFORMAT_D16_UNORM, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        g_ShadowDepthFormat = SDL_GPU_TEXTUREFORMAT_D16_UNORM;
    
    if (!msaa) g_RenderSettings.msaaSamples = 1u;
    GraphicsApplyMSAASettings();
    CreateWindowBuffers();
    WindowState* winstate = &g_WindowState;
    GraphicsApplyShadowMapSize();
    winstate->tex_point_shadow_depth = CreateTexture2D(POINT_SHADOW_ATLAS_WIDTH, POINT_SHADOW_SIZE, g_ShadowDepthFormat, TEX_DEPTH_STENCIL, TEX_SMP_CNT1, 1, "Point Shadow Depth Texture");
    winstate->tex_spot_shadow_depth  = CreateTexture2D(SPOT_SHADOW_SIZE , SPOT_SHADOW_SIZE , g_ShadowDepthFormat, TEX_DEPTH_STENCIL, TEX_SMP_CNT1, 1, "Spot Shadow Depth Texture");
    winstate->tex_point_shadow_color = CreateTexture2DArray(POINT_SHADOW_ATLAS_WIDTH, POINT_SHADOW_SIZE, POINT_SHADOW_MAX_LIGHTS, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, "Point Shadow Depth Texture");
    winstate->tex_spot_shadow_color  = CreateTexture2DArray(SPOT_SHADOW_SIZE , SPOT_SHADOW_SIZE , POINT_SHADOW_LAYER_COUNT, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, "Spot Shadow Depth Texture");
    winstate->window = window;
    wGetWindowSize((s32*)&winstate->prev_width, (s32*)&winstate->prev_height);
    GraphicsApplyVSync();

    g_RenderState.skyNoise3D = CreateNoise3DTexture(64u);
#ifdef IS_MOBILE
    // no sky lighting on mobile: 1x1 stand ins fill the shaders' declared slots, never written or sampled
    g_RenderState.skyEnvironment = CreateTexture2D(1u, 1u, TEX_FMT_HALF4, TEX_SAMPLER, TEX_SMP_CNT1, 1u, "Sky Environment");
    g_RenderState.skyIrradiance  = CreateTexture2D(1u, 1u, TEX_FMT_HALF4, TEX_SAMPLER, TEX_SMP_CNT1, 1u, "Sky Irradiance");
#else
    g_RenderState.skyEnvironment = CreateTexture2D(SKY_ENV_WIDTH, SKY_ENV_HEIGHT, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE,
                                                   TEX_SMP_CNT1, SKY_ENV_MIP_COUNT, "Sky Environment");
    g_RenderState.skyIrradiance  = CreateTexture2D(SKY_IRRADIANCE_WIDTH, SKY_IRRADIANCE_HEIGHT, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE,
                                                   TEX_SMP_CNT1, 1u, "Sky Irradiance");
    g_RenderState.envFilterSource = CreateTexture2D(SKY_ENV_WIDTH, SKY_ENV_HEIGHT, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE,
                                                    TEX_SMP_CNT1, SKY_ENV_MIP_COUNT, "Environment Filter Source");
#endif
    ReflectionProbes_CreateDevice();
#ifdef IS_MOBILE
    g_RenderState.skyPanorama = CreateTexture2D(SKY_PANORAMA_WIDTH, SKY_PANORAMA_HEIGHT, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE,
                                                SDL_GPU_SAMPLECOUNT_1, 1u, "Sky Panorama");
#endif
    // fixed size froxel grid, independent of the render resolution so it survives resizes
    winstate->tex_froxel_scatter[0] = CreateTexture3D(FROXEL_X, FROXEL_Y, FROXEL_Z, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, "Froxel Scatter Texture 0");
    winstate->tex_froxel_scatter[1] = CreateTexture3D(FROXEL_X, FROXEL_Y, FROXEL_Z, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, "Froxel Scatter Texture 1");
    winstate->tex_froxel_integrated = CreateTexture3D(FROXEL_X, FROXEL_Y, FROXEL_Z, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, "Froxel Integrated Texture");
    winstate->froxel_history_valid  = false;
    // 64-byte base alignment keeps every power-of-two element stride aligned in the
    // heaps above, so heap pointers are directly usable for SIMD-typed elements
    gGFX.SkinnedVertexBuffer = OSAllocAligned(sizeof(ASkinedVertex) * MAX_SKINNED_SOURCE_VERTEX, 64);
    gGFX.SurfaceVertexBuffer = OSAllocAligned(sizeof(AVertex) * MAX_SURFACE_VERTEX, 64);
    gGFX.TerrainVertexBuffer = OSAllocAligned(sizeof(tVertex) * T_MAX_VERTICES, 64);
    gGFX.TerrainIndexBuffer  = OSAllocAligned(sizeof(u16) * T_MAX_INDICES, 64);
    gGFX.IndexBuffer         = OSAllocAligned(sizeof(u32) * MAX_INDEX + 16, 4); // 16->give little bit of space for memcpy
    if (!gGFX.SkinnedVertexBuffer || !gGFX.SurfaceVertexBuffer || !gGFX.TerrainVertexBuffer 
        || !gGFX.TerrainIndexBuffer || !gGFX.IndexBuffer)
        AX_ERROR("graphics shared memory allocation failed");
    
    InitGeometryHeaps();
}

static u32 g_SceneViewWidth, g_SceneViewHeight; // 0 = scene renders fullscreen

void SetSceneViewSize(u32 width, u32 height)
{
    g_SceneViewWidth = width;
    g_SceneViewHeight = height;
}

bool GetSceneViewSize(u32* w, u32* h)
{
    if (g_SceneViewWidth == 0u || g_SceneViewHeight == 0u) return false;
    *w = g_SceneViewWidth;
    *h = g_SceneViewHeight;
    return true;
}

void GetRenderResolution(u32 windowW, u32 windowH, u32* outW, u32* outH)
{
    GetSceneViewSize(&windowW, &windowH);
    f32 scale = g_RenderSettings.renderScale;
    if (scale <= 0.0f) scale = 1.0f; // unset settings render at native resolution
    scale = Clampf32(scale, 0.25f, 2.0f);
    *outW = Maxu32((u32)((f32)windowW * scale + 0.5f), 1u);
    *outH = Maxu32((u32)((f32)windowH * scale + 0.5f), 1u);
}

static u32 GetMipCount(u32 width, u32 height);
static u32 GetBloomMipSize(u32 size, u32 mip);

void CreateWindowBuffers()
{
    WindowState* winstate = &g_WindowState;
    int windowW, windowH;
    /* create a depth texture for the window */
    SDL_GetWindowSizeInPixels(g_SDLWindow, (int*)&windowW, (int*)&windowH);
    u32 width, height;
    GetRenderResolution((u32)windowW, (u32)windowH, &width, &height);
    winstate->render_width  = width;
    winstate->render_height = height;
    u32 hbaoWidth  = Maxu32(width / 2u, 1u);
    u32 hbaoHeight = Maxu32(height / 2u, 1u);
    u32 bloomWidth  = Maxu32(width / 2u, 1u);
    u32 bloomHeight = Maxu32(height / 2u, 1u);
    u32 bloomMipCount = Minu32(GetMipCount(bloomWidth, bloomHeight), BLOOM_MAX_MIPS);
    SDL_GPUSampleCount sceneSampleCount = g_RenderState.sceneSampleCount ? g_RenderState.sceneSampleCount : SDL_GPU_SAMPLECOUNT_1;
    bool msaa = sceneSampleCount != SDL_GPU_SAMPLECOUNT_1;
    winstate->tex_color           = CreateSceneColorTexture(width, height, SDL_GPU_SAMPLECOUNT_1);
    winstate->tex_color_msaa      = msaa ? CreateSceneColorTexture(width, height, sceneSampleCount) : NULL;
    winstate->tex_depth_msaa      = msaa ? CreateTexture2D(width, height, TEX_FMT_D32_FLT, TEX_DEPTH_STENCIL, sceneSampleCount, 1, "MSAA Depth Texture") : NULL;
    winstate->tex_depth           = CreateTexture2D(width, height, TEX_FMT_D32_FLT, TEX_DEPTH_STENCIL | TEX_SAMPLER, TEX_SMP_CNT1, 1, "Depth Texture");
    winstate->tex_post            = CreateTexture2D(width, height, TEX_FMT_8UNORM4, TEX_SAMPLER | TEX_COLOR_TARGET | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "Post Process Texture");
    winstate->tex_hbao            = CreateTexture2D(hbaoWidth, hbaoHeight, TEX_FMT_STORAGE_8UNORM1, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "HBAO Texture");
    winstate->tex_hbao_blur       = CreateTexture2D(hbaoWidth, hbaoHeight, TEX_FMT_STORAGE_8UNORM1, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "HBAO Texture");
    winstate->tex_hbao_normal     = CreateTexture2D(hbaoWidth, hbaoHeight, TEX_FMT_8UNORM4, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "HBAO Normal Texture");
    winstate->tex_contact_shadow  = CreateTexture2D(hbaoWidth, hbaoHeight, TEX_FMT_STORAGE_8UNORM1, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "Contact Shadow Texture");
    if (!winstate->tex_ssr_off)
    {
        winstate->tex_ssr_off = CreateTexture2D(1u, 1u, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COLOR_TARGET, TEX_SMP_CNT1, 1, "SSR Off Texture");
        winstate->ssr_off_cleared = false;
    }
    for (u32 mip = 0; mip < bloomMipCount; mip++)
    {
        u32 mipWidth = GetBloomMipSize(bloomWidth, mip);
        u32 mipHeight = GetBloomMipSize(bloomHeight, mip);
        winstate->tex_bloom_downsample[mip] = CreateTexture2D(mipWidth, mipHeight, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "Bloom Downsample Texture");
        if (mip + 1u < bloomMipCount)
            winstate->tex_bloom_upsample[mip] = CreateTexture2D(mipWidth, mipHeight, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "Bloom Upsample Texture");
    }
    winstate->tex_bloom_ping      = winstate->tex_bloom_downsample[0];
    winstate->tex_bloom_pong      = (bloomMipCount > 1u) ? winstate->tex_bloom_upsample[0] : winstate->tex_bloom_downsample[0];
    if (!winstate->buf_bloom_spd_counter)
    {
        // AMD FFX SPD self-resets this to 0 at the end of every dispatch, so it only needs zeroing once, here.
        u32 zero = 0u;
        winstate->buf_bloom_spd_counter = CreateBuffer(&zero, sizeof(u32), BWriteComputeBit, "CPBloomSPDCounter");
    }
    for (u32 i = 0; i < 8u; i++)
    {
        if (!winstate->tex_bloom_spd_dummy[i])
            winstate->tex_bloom_spd_dummy[i] = CreateTexture2D(1u, 1u, TEX_FMT_HALF4, TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "Bloom SPD Dummy Texture");
    }
    winstate->tex_hiz_depth = CreateHiZDepthTexture(width, height);
    winstate->tex_hiz       = CreateHiZTexture(width, height, &winstate->hiz_mip_count);
    winstate->hiz_width     = width;
    winstate->hiz_height    = height;
    winstate->hiz_valid     = false;
    if (!winstate->buf_hiz_spd_counter)
    {
        // AMD FFX SPD self-resets this to 0 at the end of every dispatch, so it only needs zeroing once, here.
        u32 zero = 0u;
        winstate->buf_hiz_spd_counter = CreateBuffer(&zero, sizeof(u32), BWriteComputeBit, "CPHiZSPDCounter");
    }
    for (u32 i = 0; i < 8u; i++)
    {
        if (!winstate->tex_hiz_spd_dummy[i])
            winstate->tex_hiz_spd_dummy[i] = CreateTexture2D(1u, 1u, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE, SDL_GPU_SAMPLECOUNT_1, 1, "Hi-Z SPD Dummy Texture");
    }
    winstate->tex_scene  = CreateTexture2D(width, height, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, TEX_SMP_CNT1, 1, "Scene HDR Texture");
    winstate->ssr_history_valid = false; // the new tex_scene is empty until the sky composite fills it
    if (!winstate->buf_lum_partial)
    {
        // persistent across resizes, the adapt pass reads last frame's sums so start from zeros
        static f32 zeros[POST_SPD_MAX_GROUPS];
        winstate->buf_lum_partial = CreateBuffer(zeros, sizeof(zeros), BWriteComputeBit | BReadCompute, "CPLumPartialBuffer");
    }
    // depth of field, half res layers + 8x8 tile maxima (persistent buffer, sized for the largest render)
    winstate->dof_tiles_x  = (bloomWidth  + 7u) / 8u;
    winstate->dof_tiles_y  = (bloomHeight + 7u) / 8u;
#ifdef IS_WEB
    if (!winstate->buf_spd_mip5)
        winstate->buf_spd_mip5 = CreateBuffer(NULL, 64u * 64u * sizeof(u32) * 2u, BWriteComputeBit | BReadCompute, "SPDMip5Buffer");
#endif
    if (!winstate->buf_dof_tile)
        winstate->buf_dof_tile = CreateBuffer(NULL, sizeof(f32) * DOF_MAX_TILES, BWriteComputeBit | BReadCompute, "CPDOFTileBuffer");
    winstate->bloom_width   = bloomWidth;
    winstate->bloom_height  = bloomHeight;
    winstate->bloom_mip_count = bloomMipCount;
}

SDL_GPUBuffer* CreateBuffer(
    const void*          buffer,       // may be NULL
    size_t               bufferSize,
    SDL_GPUBufferUsageFlags bufferUsage,
    const char*          debugName)
{
    // Create the GPU buffer (no initial data)
    SDL_GPUBufferCreateInfo buffer_desc = {
        .usage = bufferUsage,
        .size  = bufferSize,
        .props = SDL_CreateProperties()
    };
    SDL_SetStringProperty(buffer_desc.props, SDL_PROP_GPU_BUFFER_CREATE_NAME_STRING, debugName);
    SDL_GPUBuffer* gpu_buffer = SDL_CreateGPUBuffer(g_GPUDevice, &buffer_desc);
    CHECK_CREATE(gpu_buffer, debugName);
#ifdef __ANDROID__
    static u64 totalBufferBytes = 0u;
    totalBufferBytes += bufferSize;
    if (bufferSize >= (8u << 20)) AX_LOG("gpu buffer %s: %llu MB (total %llu MB)", debugName, (u64)bufferSize >> 20, totalBufferBytes >> 20);
#endif
    SDL_DestroyProperties(buffer_desc.props);

    // If no initial data was provided, we're done
    if (buffer == NULL) 
        return gpu_buffer;

    // --- Upload initial data using a transfer buffer ---
    SDL_GPUTransferBufferCreateInfo transfer_desc = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size  = bufferSize,
        .props = SDL_CreateProperties()
    };
    SDL_SetStringProperty(transfer_desc.props, SDL_PROP_GPU_TRANSFERBUFFER_CREATE_NAME_STRING, "Upload Transfer");
    SDL_GPUTransferBuffer* upload_buf = SDL_CreateGPUTransferBuffer(g_GPUDevice, &transfer_desc);
    CHECK_CREATE(upload_buf, "Transfer buffer");
    SDL_DestroyProperties(transfer_desc.props);
    if (!upload_buf)
        return gpu_buffer;

    // Map and copy data
    void* map = SDL_MapGPUTransferBuffer(g_GPUDevice, upload_buf, false);
    if (!map)
    {
        AX_WARN("mapping the transfer buffer of %s failed: %s", debugName, SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(g_GPUDevice, upload_buf);
        return gpu_buffer;
    }
    MemCopy(map, buffer, bufferSize);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, upload_buf);

    // Copy to GPU buffer
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTransferBufferLocation src_location = { .transfer_buffer = upload_buf, .offset = 0 };
    SDL_GPUBufferRegion dst_region = { .buffer = gpu_buffer, .offset = 0, .size  = bufferSize };
    SDL_UploadToGPUBuffer(copy_pass, &src_location, &dst_region, false);
    SDL_EndGPUCopyPass(copy_pass);
    GPUSubmitUpload(cmd);

    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, upload_buf);
    return gpu_buffer;
}

#define UPLOAD_STAGING_SIZE (4u << 20) // larger updates or what does not fit any more submit on their own

static struct
{
    SDL_GPUTransferBuffer* staging;
    SDL_GPUCommandBuffer*  cmd;  // NULL while nothing is recorded
    SDL_GPUCopyPass*       pass;
    u32  used;
    bool active;
} gUploads;

void GPUBeginUploads(void)
{
#ifndef IS_WEB
    gUploads.active = true;
    gUploads.used   = 0u;
#endif
}

void GPUFlushUploads(void)
{
    if (!gUploads.cmd) return;
    SDL_EndGPUCopyPass(gUploads.pass);
    if (!SDL_SubmitGPUCommandBuffer(gUploads.cmd)) AX_WARN("upload submit failed: %s", SDL_GetError());
    gUploads.cmd  = NULL;
    gUploads.pass = NULL;
}

void GPUEndUploads(void)
{
    GPUFlushUploads();
    gUploads.active = false;
}

// false: the caller uploads on its own
static bool BatchUpload(SDL_GPUBuffer* buffer, const void* data, u32 size, u32 offset)
{
    if (!gUploads.active || size > UPLOAD_STAGING_SIZE - gUploads.used) return false;
    if (!gUploads.staging)
        gUploads.staging = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = UPLOAD_STAGING_SIZE });
    if (!gUploads.staging) { AX_WARN("upload staging buffer: %s", SDL_GetError()); return false; }

    // the first map of a frame takes a copy the gpu is done with, later ones append behind the recorded uploads
    u8* mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, gUploads.staging, gUploads.used == 0u);
    if (!mapped) { AX_WARN("upload staging map: %s", SDL_GetError()); return false; }
    MemCopy(mapped + gUploads.used, data, size);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, gUploads.staging);

    if (!gUploads.cmd)
    {
        gUploads.cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
        if (!gUploads.cmd) { AX_WARN("upload command buffer: %s", SDL_GetError()); return false; }
        gUploads.pass = SDL_BeginGPUCopyPass(gUploads.cmd);
    }
    // recorded now, not at the flush: cycling decides which copy of the buffer the passes after this call bind
    SDL_UploadToGPUBuffer(gUploads.pass, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = gUploads.staging, .offset = gUploads.used },
                          &(SDL_GPUBufferRegion){ .buffer = buffer, .offset = offset, .size = size }, true);
    gUploads.used = Minu32((gUploads.used + size + 255u) & ~255u, UPLOAD_STAGING_SIZE);
    return true;
}

void UpdateGPUBufferCycle(SDL_GPUBuffer* buffer, const void* data, size_t bufferSize, size_t offset, bool cycle)
{
    if (cycle && bufferSize <= UPLOAD_STAGING_SIZE && BatchUpload(buffer, data, (u32)bufferSize, (u32)offset)) return;

    SDL_GPUTransferBufferCreateInfo transferBufferCreateInfo;
    transferBufferCreateInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    transferBufferCreateInfo.size  = bufferSize;
    transferBufferCreateInfo.props = 0;
    
    SDL_GPUTransferBuffer* dataTransferBuffer;
    Uint8* dataTransferPtr;
    SDL_GPUCommandBuffer* uploadCmdBuf = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!uploadCmdBuf) { AX_LOG("AcquireGPUCommandBuffer: %s", SDL_GetError()); return; }

    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(uploadCmdBuf);
    if (!copyPass) { AX_LOG("BeginGPUCopyPass: %s", SDL_GetError()); SDL_CancelGPUCommandBuffer(uploadCmdBuf); return; }

    dataTransferBuffer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &transferBufferCreateInfo);
    if (!dataTransferBuffer) { AX_LOG("dataTransferBuffer: %s", SDL_GetError()); SDL_CancelGPUCommandBuffer(uploadCmdBuf); return; }

    dataTransferPtr = (Uint8*)SDL_MapGPUTransferBuffer(g_GPUDevice, dataTransferBuffer, true);
    if (!dataTransferPtr) { AX_LOG("dataTransferPtr: %s", SDL_GetError()); SDL_CancelGPUCommandBuffer(uploadCmdBuf); return; }

    MemCopy(dataTransferPtr, data, bufferSize);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, dataTransferBuffer);

    SDL_UploadToGPUBuffer(copyPass,
                          &(SDL_GPUTransferBufferLocation) { .transfer_buffer = dataTransferBuffer, .offset = 0},
                          &(SDL_GPUBufferRegion) { .buffer = buffer,  .offset = offset,  .size = bufferSize },
                          cycle);

    SDL_EndGPUCopyPass(copyPass);
    if (cycle)
    {
        // cycle=true gets a fresh internal buffer generation, so no race with GPU reads
        // on the old one - no fence wait needed. SDL_ReleaseGPUTransferBuffer defers
        // actual teardown until safe (SDL_gpu.h), so it's fine to release right away.
        SDL_SubmitGPUCommandBuffer(uploadCmdBuf);
    }
    else
    {
        // same buffer generation, in place: waits (not on web) so a GPU read in flight can't race it
        GPUSubmitUpload(uploadCmdBuf);
    }
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, dataTransferBuffer);
}

void UpdateGPUBuffer(SDL_GPUBuffer* buffer, const void* data, size_t bufferSize, size_t offset)
{
    UpdateGPUBufferCycle(buffer, data, bufferSize, offset, false);
}

static u32 GetMipCount(u32 width, u32 height)
{
    u32 levels = 1;
    u32 size = width > height ? width : height;
    while (size > 16) {
        size >>= 1u;
        levels++;
    }
    return levels;
}

static u32 GetBloomMipSize(u32 size, u32 mip)
{
    return Maxu32(size >> mip, 1u);
}

void UpdateOptionalTexture(SDL_GPUTexture** texture, bool needed, u32 width, u32 height, SDL_GPUTextureFormat format,
                           SDL_GPUTextureUsageFlags usage, u32 mipLevels, const char* label)
{
    if (needed && !*texture)
        *texture = CreateTexture2D(width, height, format, usage, TEX_SMP_CNT1, mipLevels, label);
    else if (!needed && *texture)
    {
        SDL_ReleaseGPUTexture(g_GPUDevice, *texture);
        *texture = NULL;
    }
}

SDL_GPUTexture* CreateTexture2D(u32 width, u32 height, SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage,
                                SDL_GPUSampleCount sampleCount, u32 mipLevels, const char* label)
{
    SDL_GPUTextureCreateInfo createinfo = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = format, .usage = usage, .width = width, .height = height,
        .layer_count_or_depth = 1,
        .num_levels   = mipLevels,
        .sample_count = sampleCount,
        .props = 0
    };

    SDL_GPUTexture* result = SDL_CreateGPUTexture(g_GPUDevice, &createinfo);
    CHECK_CREATE(result, label)
    GraphicsLogTexture(&createinfo, label);
    return result;
}

SDL_GPUTexture* CreateTexture2DArray(u32 width, u32 height, u32 layers, SDL_GPUTextureFormat format,
                                     SDL_GPUTextureUsageFlags usage, const char* label)
{
    SDL_GPUTextureCreateInfo createinfo = {
        .type = SDL_GPU_TEXTURETYPE_2D_ARRAY,
        .format = format, .usage = usage, .width = width, .height = height,
        .layer_count_or_depth = layers,
        .num_levels = 1,
        .sample_count = TEX_SMP_CNT1,
        .props = 0
    };

    SDL_GPUTexture* result = SDL_CreateGPUTexture(g_GPUDevice, &createinfo);
    CHECK_CREATE(result, label)
    GraphicsLogTexture(&createinfo, label);
    return result;
}

SDL_GPUTexture* CreateTexture3D(u32 width, u32 height, u32 depth, SDL_GPUTextureFormat format,
                                SDL_GPUTextureUsageFlags usage, const char* label)
{
    SDL_GPUTextureCreateInfo createinfo = {
        .type = SDL_GPU_TEXTURETYPE_3D,
        .format = format, .usage = usage, .width = width, .height = height,
        .layer_count_or_depth = depth,
        .num_levels = 1,
        .sample_count = TEX_SMP_CNT1,
        .props = 0
    };

    SDL_GPUTexture* result = SDL_CreateGPUTexture(g_GPUDevice, &createinfo);
    CHECK_CREATE(result, label)
    GraphicsLogTexture(&createinfo, label);
    return result;
}

SDL_GPUTexture* CreateNoise3DTexture(u32 size)
{
    SDL_GPUTextureCreateInfo createinfo = {
        .type = SDL_GPU_TEXTURETYPE_2D_ARRAY,
        .format = SDL_GPU_TEXTUREFORMAT_R8_UNORM,
        .usage = TEX_SAMPLER,
        .width = size,
        .height = size,
        .layer_count_or_depth = size,
        .num_levels = 1,
        .sample_count = TEX_SMP_CNT1,
        .props = 0
    };

    SDL_GPUTexture* texture = SDL_CreateGPUTexture(g_GPUDevice, &createinfo);
    CHECK_CREATE(texture, "Sky 3D Noise Texture");

    u32 voxelCount = size * size * size;
    u64* data = (u64*)ArenaPushGlobal(voxelCount);
    for (u32 z = 0; z < size * size * (size / sizeof(u64)); z++)
        data[z] = MurmurHash(z);

    SDL_GPUTransferBuffer* transferBuffer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size = voxelCount
    });
    CHECK_CREATE(transferBuffer, "Sky 3D Noise Transfer Buffer");
    u8* mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, transferBuffer, false);
    MemCopy(mapped, data, voxelCount);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, transferBuffer);
    ArenaPopGlobal(voxelCount);

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmd);
    for (u32 layer = 0; layer < size; layer++)
    {
        SDL_UploadToGPUTexture(copyPass,
            &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transferBuffer, .offset = layer * size * size, .pixels_per_row = size, .rows_per_layer = size },
            &(SDL_GPUTextureRegion){ .texture = texture, .mip_level = 0, .layer = layer, .x = 0, .y = 0, .z = 0, .w = size, .h = size, .d = 1 },
            false);
    }
    SDL_EndGPUCopyPass(copyPass);
    GPUSubmitUpload(cmd);
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transferBuffer);
    return texture;
}

SDL_GPUTexture* CreateSceneColorTexture(u32 drawablew, u32 drawableh, SDL_GPUSampleCount sampleCount)
{
    SDL_GPUTextureUsageFlags usage = TEX_COLOR_TARGET;
    if (sampleCount == TEX_SMP_CNT1) usage |= TEX_SAMPLER | TEX_COMP_WRITE;
    return CreateTexture2D(drawablew, drawableh, TEX_FMT_HALF4, usage, sampleCount, 1, "Scene Color Texture");
}

SDL_GPUTexture* CreateHiZDepthTexture(u32 drawablew, u32 drawableh)
{
    return CreateTexture2D(drawablew, drawableh, TEX_FMT_R32_FLT, TEX_COLOR_TARGET | TEX_SAMPLER, TEX_SMP_CNT1, 1, "Hi-Z Resolved Depth Texture");
}

SDL_GPUTexture* CreateHiZTexture(u32 drawablew, u32 drawableh, u32* mipCount)
{
    u32 levels = GetMipCount(drawablew, drawableh);
    if (mipCount) *mipCount = levels;
    return CreateTexture2D(drawablew, drawableh, SDL_GPU_TEXTUREFORMAT_R32_FLOAT,
        // sampled by the cull (several mips per dispatch), storage for the SPD build
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE,
        SDL_GPU_SAMPLECOUNT_1, levels, "Hi-Z Texture");
}

Texture Create64pxBitTexture(const u64 rows[64], u32 pixels[64 * 64], u32 color, const char* label)
{
    for (u32 y = 0; y < 64u; y++) {
        u64 row = rows[y];
        for (u32 x = 0; x < 64u; x++)
            pixels[y * 64u + x] = (row & (1ull << x)) ? color : 0x00FFFFFFu;
    }
    return rCreateTexture(64, 64, pixels, TEX_FMT_8UNORM4, TexFlags_None, TEX_SAMPLER, label);
}

Texture rImportTexture(const char* path, TexFlags flags, const char* label)
{
    int width, height, channels;
    unsigned char* image = NULL;
    Texture defTexture;
    defTexture.width  = 32;
    defTexture.height = 32;
    defTexture.handle = 0;
    defTexture.type = 0;
    defTexture.mipLevels = 1;

    if (!FileExist(path)) {
        AX_ERROR("image is not exist, using default texture! %s", path);
        return defTexture;
    }

    AFile asset = AFileOpen(path, AOpenFlag_ReadBinary);
    u64 size = AFileSize(asset);

    void* textureLoadBuffer = AllocTLSF(size);
    
    AFileRead(textureLoadBuffer, size, asset, 1);
    if (FileHasExtension(path, (int)StringLength(path), ".dds")) {
        DDSImage dds;
        if (!DDSLoadDecompressImage(path, &dds)) {
            AX_ERROR("dds image loading failed! %s", path);
            DeAllocTLSF(textureLoadBuffer);
            return defTexture;
        }
        
        width = dds.width, height = dds.height, channels = 4;
        image = dds.pixels;
    }
    else
    {
        image = stbi_load_from_memory(textureLoadBuffer, (int)size, &width, &height, &channels, 4);
    }
    DeAllocTLSF(textureLoadBuffer);

    AFileClose(asset);
    
    if (image == NULL) {
        AX_ERROR("image load failed! %s", path);
        return defTexture;
    }
    
    (void)channels;
    SDL_GPUTextureUsageFlags usage = TEX_SAMPLER;
    if (flags & TexFlags_MipMap) usage |= TEX_COLOR_TARGET;
    Texture texture = rCreateTexture(width, height, image, TEX_FMT_8UNORM4, flags, usage, label); 
    texture.type = 0;
    
    bool delBuff = (flags & TexFlags_DontDeleteCPUBuffer) == 0;
    if (delBuff)
    {
        stbi_image_free(image);
        texture.buffer = NULL;
    }
    return texture;
}

Texture LoadTextureArray(const char* const* paths, u32 count, s32 size, bool srgb,
                         const char* label, const char* errorLabel)
{
    Texture tex = rCreateTexture2DArray(size, size, count, NULL, TEX_FMT_8UNORM4,
                                        TexFlags_MipMap, TEX_SAMPLER | TEX_COLOR_TARGET, label);
    for (s32 layer = 0; layer < (s32)count; layer++)
    {
        int w, h, channels;
        u8* image = NULL; 
        if (FileHasExtension(paths[layer], (int)StringLength(paths[layer]), ".dds")) {
            DDSImage dds;
            if (!DDSLoadDecompressImage(paths[layer], &dds)) {
                AX_ERROR("dds image loading failed! %s", paths[layer]);
                return tex;
            }
            
            w = dds.width, h = dds.height, channels = 4;
            image = dds.pixels;
        }
        else {
            image = stbi_load(paths[layer], &w, &h, &channels, 4);
        }

        if (!image) {
            AX_ERROR("%s texture missing: %s", errorLabel, paths[layer]);
            continue;
        }
        u8* upload = image;
        u8* resized = NULL;
        if (w != size || h != size)
        {
            resized = (u8*)SDL_malloc((size_t)size * size * 4u);
            if (srgb) stbir_resize_uint8_srgb(image, w, h, 0, resized, size, size, 0, STBIR_RGBA);
            else      stbir_resize_uint8_linear(image, w, h, 0, resized, size, size, 0, STBIR_RGBA);
            upload = resized;
        }
        UploadTextureRegion(tex, (u32)layer, 0, 0, (u32)size, (u32)size, (u32)size, (u32)size, upload);
        if (resized) SDL_free(resized);
        stbi_image_free(image);
    }
    GenerateTextureMips(tex);
    return tex;
}

static Texture rCreateTextureEx(
    int width, int height, int layers, const void* data,
    SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage,
    TexFlags flags, const char* label)
{
    bool isArray = layers > 1;

    u32 mipLevels = 1;
    if (flags & TexFlags_MipMap)
    {
        u32 maxDim = (u32)(width > height ? width : height);
        mipLevels = Log2u32(maxDim) + 1;
    }
    
    SDL_GPUTextureCreateInfo texDesc = {
        .type                 = isArray ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D,
        .format               = format,
        .width                = (u32)width,
        .height               = (u32)height,
        .layer_count_or_depth = (u32)layers,
        .num_levels           = mipLevels,
        .sample_count         = TEX_SMP_CNT1,
        .usage                = usage,
        .props                = SDL_CreateProperties()
    };

    if (label)
        SDL_SetStringProperty(texDesc.props, SDL_PROP_GPU_TEXTURE_CREATE_NAME_STRING, label);

    Texture res = {0};
    res.width  = width;
    res.height = height;
    res.format = format;
    res.buffer = (void*)data;
    res.mipLevels = mipLevels;
    res.handle = SDL_CreateGPUTexture(g_GPUDevice, &texDesc);
	res.numLayers = layers;
    SDL_DestroyProperties(texDesc.props);

    if (!res.handle)
    {
        AX_WARN("SDL_CreateGPUTexture failed!");
        return res;
    }

    if (data)
    {
        u32 blockSize  = SDL_GPUTextureFormatTexelBlockSize(format);
        u32 layerSize  = blockSize * (u32)width * (u32)height;
        u32 uploadSize = layerSize * (u32)layers;

        SDL_GPUTransferBufferCreateInfo transferDesc = {
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
            .size  = uploadSize
        };

        SDL_GPUTransferBuffer* transferBuffer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &transferDesc);

        Uint8* dst = (Uint8*)SDL_MapGPUTransferBuffer(g_GPUDevice, transferBuffer, false);

        MemCopy(dst, data, uploadSize);

        SDL_UnmapGPUTransferBuffer(g_GPUDevice, transferBuffer);

        SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
        SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmd);

        SDL_GPUTextureTransferInfo transferInfo = {
            .transfer_buffer = transferBuffer,
            .offset          = 0,
            .pixels_per_row  = (u32)width,
            .rows_per_layer  = (u32)height
        };

        SDL_GPUTextureRegion region = {
            .texture   = res.handle,
            .mip_level = 0,
            .layer     = 0,
            .x = 0, .y = 0, .z = 0,
            .w = (u32)width, .h = (u32)height,
            .d = isArray ? 1 : (u32)layers
        };

        if (isArray)
        {
            for (u32 layer = 0; layer < (u32)layers; layer++)
            {
                transferInfo.offset = layerSize * layer;
                region.layer = layer;
                region.d = 1;
                SDL_UploadToGPUTexture(copyPass, &transferInfo, &region, false);
            }
        }
        else
        {
            SDL_UploadToGPUTexture(copyPass, &transferInfo, &region, false);
        }

        SDL_EndGPUCopyPass(copyPass);

        GPUSubmitUpload(cmd);

        SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transferBuffer);
    }

    if (data && (flags & TexFlags_MipMap))
    {
        SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);

        SDL_GenerateMipmapsForGPUTexture(cmd, res.handle);

        GPUSubmitUpload(cmd);
    }

    return res;
}

Texture rCreateTexture(int width, int height, const void* data, SDL_GPUTextureFormat format,
                       TexFlags flags, SDL_GPUTextureUsageFlags usage, const char* label)
{
    return rCreateTextureEx(width, height, 1, data, format, usage, flags, label);
}

Texture rCreateTexture2DArray(int width, int height, int layers, const void* data, SDL_GPUTextureFormat format, 
                              TexFlags flags, SDL_GPUTextureUsageFlags usage, const char* label)
{
    return rCreateTextureEx(width, height, layers, data, format, usage, flags, label);
}

void UploadTextureRegion(Texture texture, u32 layer, u32 x, u32 y, u32 width, u32 height, u32 srcWidth, u32 srcHeight, const void* data)
{
    if (!texture.handle || !data || width == 0 || height == 0) return;

    u32 blockSize = SDL_GPUTextureFormatTexelBlockSize(texture.format);
    SDL_GPUTransferBufferCreateInfo transferDesc = {
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size  = (u32)(srcWidth * srcHeight * blockSize)
    };
    SDL_GPUTransferBuffer* transferBuffer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &transferDesc);
    Uint8* dst = (Uint8*)SDL_MapGPUTransferBuffer(g_GPUDevice, transferBuffer, false);
    MemCopy(dst, data, transferDesc.size);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, transferBuffer);

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo transferInfo = {
        .transfer_buffer = transferBuffer,
        .offset = 0,
        .pixels_per_row = srcWidth,
        .rows_per_layer = srcHeight
    };
    SDL_GPUTextureRegion region = {
        .texture = texture.handle,
        .mip_level = 0,
        .layer = layer,
        .x = x    , .y = y     , .z = 0,
        .w = width, .h = height, .d = 1
    };
    SDL_UploadToGPUTexture(copyPass, &transferInfo, &region, false);
    SDL_EndGPUCopyPass(copyPass);
    GPUSubmitUpload(cmd);
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transferBuffer);
}

void GenerateTextureMips(Texture texture)
{
    if (!texture.handle) return;
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GenerateMipmapsForGPUTexture(cmd, texture.handle);
    GPUSubmitUpload(cmd);
}

void ReleaseTexture(Texture* texture)
{
    SDL_ReleaseGPUTexture(g_GPUDevice, texture->handle);
    texture->handle = NULL;
    texture->width = texture->height = 0;
}

void rDeleteTexture(Texture texture)
{

}


void GraphicsDestroy()
{
    WindowState* winstate = &g_WindowState;
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_depth);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_hiz_depth);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_color);
    if (winstate->tex_color_msaa) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_color_msaa);
    if (winstate->tex_depth_msaa) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_depth_msaa);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_post);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_hiz);
    if (winstate->tex_dof_far)  SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_dof_far);
    if (winstate->tex_dof_near) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_dof_near);
    if (winstate->tex_scene)  SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_scene);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_hbao);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_hbao_blur);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_hbao_normal);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_contact_shadow);
    if (winstate->tex_gtao_depth) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_gtao_depth);
    if (winstate->tex_ssr) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_ssr);
    if (winstate->tex_ssr_off) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_ssr_off);
    for (u32 i = 0; i < BLOOM_MAX_MIPS; i++)
    {
        if (winstate->tex_bloom_downsample[i]) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_bloom_downsample[i]);
        if (winstate->tex_bloom_upsample[i])   SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_bloom_upsample[i]);
    }
    if (winstate->tex_mlaa_edge_mask) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_mlaa_edge_mask);
    if (winstate->tex_mlaa_edge_count) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_mlaa_edge_count);
    if (winstate->tex_mlaa_output) SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_mlaa_output);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_shadow_depth);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_shadow_color);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_point_shadow_depth);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_point_shadow_color);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_spot_shadow_depth);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_spot_shadow_color);
    SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.skyNoise3D);
    SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.skyEnvironment);
    SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.skyIrradiance);
    if (g_RenderState.envFilterSource) SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.envFilterSource);
    ReflectionProbes_DestroyDevice();
    if (g_RenderState.skyPanorama) SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.skyPanorama);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_froxel_scatter[0]);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_froxel_scatter[1]);
    SDL_ReleaseGPUTexture(g_GPUDevice, winstate->tex_froxel_integrated);
    SDL_ReleaseWindowFromGPUDevice(g_GPUDevice, g_SDLWindow);

    ShaderPackDestroy();
    if (gUploads.staging) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, gUploads.staging);
    gUploads.staging = NULL;
    SDL_DestroyGPUDevice(g_GPUDevice);
    DestroyGeometryHeaps();
    OSFreeAligned(gGFX.SkinnedVertexBuffer, sizeof(ASkinedVertex) * MAX_SKINNED_SOURCE_VERTEX);
    OSFreeAligned(gGFX.SurfaceVertexBuffer, sizeof(AVertex) * MAX_SURFACE_VERTEX);
    OSFreeAligned(gGFX.TerrainVertexBuffer, sizeof(tVertex) * T_MAX_VERTICES);
    OSFreeAligned(gGFX.TerrainIndexBuffer , sizeof(u16) * T_MAX_INDICES);
    OSFreeAligned(gGFX.IndexBuffer        , sizeof(u32) * MAX_INDEX + 16);
    gGFX.SkinnedVertexBuffer = NULL;
    gGFX.SurfaceVertexBuffer = NULL;
    gGFX.TerrainIndexBuffer = NULL;
    gGFX.TerrainVertexBuffer = NULL;
    gGFX.IndexBuffer = NULL;
}



#endif
