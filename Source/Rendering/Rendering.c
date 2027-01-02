#include "Include/Profiler.h"
#include "Include/Rendering.h"
#include "RenderingInternal.h"
#include "Include/Slug.h"
#include "Include/ShaderPack.h"
#include "Include/MeshCapture.h"
#include "Include/UIRenderer.h"

// Tiled Forward+ opaque path. Set to 0 to fall back to the deferred renderer (the two
// paths both leave the lit HDR image in tex_color, so everything downstream is shared).
#include "Include/Platform.h"
#include "Include/Animation.h"
#include "Include/Memory.h"
#include "Include/Scene.h"
#include "Include/Terrain.h"

#define RESIZE_RELEASE_DELAY 4u
// geometry ranges loaders queued for upload, flushed once the gpu buffers exist.
// element units, bundles can land anywhere in the mega buffers now
#define GEOMETRY_DIRTY_MAX 32u

typedef struct FrameTextureSet_
{
    SDL_GPUTexture* tex_depth;
    SDL_GPUTexture* tex_hiz_depth;
    SDL_GPUTexture* tex_color;
    SDL_GPUTexture* tex_color_msaa;
    SDL_GPUTexture* tex_depth_msaa;
    SDL_GPUTexture* tex_post;
    SDL_GPUTexture* tex_hiz;
    SDL_GPUTexture* tex_dof_far;
    SDL_GPUTexture* tex_dof_near;
    SDL_GPUTexture* tex_scene;
    SDL_GPUTexture* tex_hbao;
    SDL_GPUTexture* tex_hbao_blur;
    SDL_GPUTexture* tex_hbao_normal;
    SDL_GPUTexture* tex_gtao_depth;
    SDL_GPUTexture* tex_contact_shadow;
    SDL_GPUTexture* tex_ssr;
    SDL_GPUTexture* tex_bloom_downsample[BLOOM_MAX_MIPS];
    SDL_GPUTexture* tex_bloom_upsample[BLOOM_MAX_MIPS];
    SDL_GPUTexture* tex_mlaa_edge_mask;
    SDL_GPUTexture* tex_mlaa_edge_count;
    SDL_GPUTexture* tex_mlaa_output;
    u64 releaseFrame;
} FrameTextureSet;

WindowState    g_WindowState = {0}; // initialized so it is exported to Gameplay.dll
RenderState    g_RenderState;
SDL_GPUDevice* g_GPUDevice = NULL;
LightGPU       g_RenderLights[MAX_LIGHT_COUNT];

// Light visibility readback (see RenderingInternal.h). Default to all-visible so
// shadows behave normally until the first cull result has been read back.
u32                    g_LightVisiblePrev[MAX_LIGHT_COUNT];
bool                   g_LightVisibilityGate = false;
static SDL_GPUTransferBuffer* g_LightVisTransfer = NULL;
static SDL_GPUFence*          g_LightVisFence    = NULL;
static bool                   g_LightVisPending  = false;
static bool                   g_LightVisHasData  = false;

RenderSettings g_RenderSettings;
RenderSettings* Renderer_Settings(void) { return &g_RenderSettings; }

static u64 g_RenderFrameIndex;
static SDL_GPUTexture* g_RenderFinalTexture;

static RenderLightDebugInfo g_LightDebugInfo;
static FrameTextureSet g_ResizeReleaseQueue[RESIZE_RELEASE_DELAY];

extern void UIRenderCallback(void); // Editor.c
extern ShadowCascadeData CascadedShadowmaps(SDL_GPUCommandBuffer* cmd);

OutlineTarget g_OutlineTargets[MAX_OUTLINE_TARGETS];
u32           g_NumOutlineTargets;
LineVertex   g_GizmoVertices[MAX_GIZMO_VERTICES];
u32           g_NumGizmoVertices;

typedef struct GeometryDirtyRange_ { u32 begin, end; } GeometryDirtyRange;
static GeometryDirtyRange g_GeometryDirty[GeometryBuffer_Count][GEOMETRY_DIRTY_MAX];
static u32 g_NumGeometryDirty[GeometryBuffer_Count];
// Editor mesh import bakes on a worker thread and queues its uploads from there, so the queue is
// shared with the main thread's per-frame drain. The critical sections are tiny (push a range /
// snapshot+clear the queue), so a spinlock is enough.
static SDL_SpinLock g_GeometryUploadLock;

RenderSettings RenderSettingsDefaults()
{ 
    return (RenderSettings){
        .enableOcclusion             = true,
        .enableAO                    = true,
        .enableContactShadows        = true,
        .enableSSR                   = !IsMobilePlatform(),
        .enableMLAA                  = true,
        .enableBloom                 = true,
        .enableAutoExposure          = true,
        .enableDOF                   = !IsMobilePlatform(),
        .dofAutoFocus                = true,
        .autoExposureKey             = 0.18f,
        .autoExposureSpeed           = 1.5f,
        .autoExposureMin             = 0.1f,
        .autoExposureMax             = 8.0f,
        .vsyncMode                   = VSync_Half,
        .shadowMapSize               = SHADOW_MAP_SIZE,
        .msaaSamples                = 1u, // msaa shades hidden foliage, MLAA smooths the edges instead
        .showMLAAEdges               = false,
        .enableLocalLights           = true,
        .enableLightFrustumCulling   = true,
        .enableLightOcclusionCulling = true,
        .showLightRects              = false,
        .hbaoRadius                  = 4.0f,
        .hbaoBias                    = 0.333f,
        .hbaoIntensity               = 1.5f,
        .hbaoPower                   = 2.0f,
        .aoMethod                    = AOMethod_HBAO,
        .gtaoQuality                 = GTAOQuality_High,
        .gtaoRadius                  = 0.5f, // XeGTAO defaults
        .gtaoFalloff                 = 0.615f,
        .gtaoPower                   = 2.2f,
        .gtaoDenoiseBlurBeta         = 1.2f,
        .gtaoDenoisePasses           = 3.0f,
        .SSSBilinearThreshold        = 0.08f,
        .SSSThickness                = 0.005f,
        .SSSIntensity                = 0.25f,
        .SSSContrast                 = 4.0f,
        .ssrMaxDistance              = 30.0f,
        .ssrThickness                = 0.1f,
        .ssrIntensity                = 0.5f,
        .skyDiffuseIntensity         = 0.25f, // ~ the old flat 0.10 * albedo ambient under a clear noon sky
        .skySpecularIntensity        = 1.0f,
        .enableTerrainProbes         = !IsMobilePlatform(),
        .enableSkyLighting           = !IsMobilePlatform(),
        .enableNightAmbient          = true,
        .nightAmbientIntensity       = 0.1f,
        .terrainProbeSpacing         = 24.0f,
        .enableDistantShadows        = !IsMobilePlatform(),
        .distantShadowDistance       = 600.0f,
        .mlaaThreshold               = 0.08f,
        .bloomThreshold              = 0.9f,
        .bloomKnee                   = 0.5f,
        .bloomClamp                  = 64.0f,
        .bloomIntensity              = 0.2f,
        .dofFocusDistance            = 10.0f,
        .dofFocalLength              = 30.0f,
        .dofFStop                    = 6.4f,
        .dofMaxRadius                = 2.0f,
        .dofFocusSpeed               = 4.0f,
        .dofQuality                  = 1u,
        .exposure                    = 1.0f,
        .gamma                       = 2.333333f,
        .enableChromaticAberration   = !IsMobilePlatform(),
        .chromaticAberration         = 4.0f,
        .godRayIntensity             = 2.5f,
        .godRaySamples               = 64.0f,
        .enableHeightFog             = true,
        .enableVolumetricFog         = !IsMobilePlatform(),
        .enableSoftParticles         = !IsMobilePlatform(),
        .fogColor                    = { 0.68f, 0.73f, 0.80f },
        .fogDensity                  = 0.05f,
        .fogHeight                   = -15.0f,
        .fogFalloff                  = 0.20f,
        .fogSunScatter               = 0.6f,
        .volumetricAnisotropy        = 0.6f,
        .volumetricSunScale          = 3.5f,
        .volumetricLightScale        = 1.0f,
        .volumetricNoiseAmount       = 0.5f,
        .volumetricNoiseSize         = 8.0f,
        .volumetricNoiseSpeed        = 0.8f,
        .hbaoDirections              = 8.0f,
        .lodDistanceModifier         = 1.0f,
        .terrainLodDistance          = 1.8f,
        .terrainParallaxDepth        = 0.12f,
        .windStrength                = 0.2f,
        .renderScale                 = 1.0f,
        .enableTimeOfDay             = true,
        .timeOfDay                   = 10.0f,
        .dayLengthSeconds            = 940.0f,
        .sunYaw                      = 116.565f,
        .sunPitch                    = 43.435f,
        .enableWeather               = true,
        .weatherSeconds              = 120.0f,
        .cloudCoverage               = 0.4f,
        .fogginess                   = 0.5f,
        .shadowMaxDistance           = SHADOW_MAX_DISTANCE,
        .enableLongShadows           = true,
        .shadowCameraDistance        = SHADOW_CAMERA_DISTANCE,
        .shadowCasterDepthMargin     = SHADOW_CASTER_DEPTH_MARGIN,
        .shadowCascadeOverlap        = 0.0f,
        .shadowSplitNearDistance     = SHADOW_SPLIT_NEAR_DISTANCE,
        .shadowPSSMLambda            = SHADOW_PSSM_LAMBDA,
        .maxVisiblePointShadows      = 8.0f,
        .maxVisibleSpotShadows       = 8.0f,
        .grassDensity                = 1.0f,
        .grassDistance               = TERRAIN_GRASS_MAX_DISTANCE,
        .particleDistance            = 1.0f,
        .enableFoliageShadowClip     = !IsMobilePlatform(), // the defaults are High
        .terrainDrawDistance         = TERRAIN_DRAW_DISTANCE_DEFAULT,
        .caveDrawDistance            = 192.0f
    };
}

// performance presets, artistic settings (sun, exposure, gamma) stay untouched.
// the lod modifier scales the projected screen size, higher keeps detailed lods longer
void ApplyQualityPreset(u32 quality)
{
    RenderSettings* settings = &g_RenderSettings;
    settings->enableOcclusion           = true;
    settings->enableLightFrustumCulling = true;
    settings->enableLightOcclusionCulling = true;
    settings->renderScale = quality == 0 ? 0.75f : 1.0f;
    settings->enableSoftParticles = quality != 0 && !IsMobilePlatform();
    settings->enableVolumetricFog = quality != 0 && !IsMobilePlatform();
    static const u32 shadowMapSizes[] = { SHADOW_MAP_SIZE, SHADOW_MAP_SIZE, SHADOW_MAP_SIZE, SHADOW_MAP_SIZE_ULTRA };
    settings->shadowMapSize = shadowMapSizes[Minu32(quality, 3u)];
    settings->enableFoliageShadowClip = quality >= 2u && !IsMobilePlatform();
    settings->particleDistance = quality >= 3u ? 2.5f : 1.0f;
#if defined(IS_MOBILE)
    static const f32 drawDistances[] = { TERRAIN_DRAW_DISTANCE_DEFAULT, 170.0f, 200.0f, TERRAIN_DRAW_DISTANCE_MAX };
#elif defined(IS_WEB)
    static const f32 drawDistances[] = { 200.0f, TERRAIN_DRAW_DISTANCE_DEFAULT, TERRAIN_DRAW_DISTANCE_MAX, TERRAIN_DRAW_DISTANCE_MAX };
#else
    static const f32 drawDistances[] = { 400.0f, 600.0f, TERRAIN_DRAW_DISTANCE_DEFAULT, 1200.0f };
#endif
    settings->terrainDrawDistance = drawDistances[Minu32(quality, 3u)];
    settings->caveDrawDistance = 48.0f * (f32)(1u << Minu32(quality, 3u)); // doubles every step from Low
    switch (quality)
    {
        case 0: // Low
            settings->dofQuality            = 0u;
            settings->enableAO              = false;
            settings->enableContactShadows  = false;
            settings->enableSSR             = false;
            settings->enableDistantShadows  = false;
            settings->enableMLAA            = false;
            settings->enableBloom           = false;
            settings->enableDOF             = false;
            settings->msaaSamples           = 1u;
            settings->enableLocalLights     = false;
            settings->lodDistanceModifier   = 3.0f;
            settings->terrainLodDistance    = 3.5f;
            settings->godRaySamples         = 0.0f;
            settings->hbaoDirections        = 4.0f;
            settings->gtaoQuality           = GTAOQuality_Medium;
            settings->shadowMaxDistance     = SHADOW_MAX_DISTANCE * 0.35f;
            settings->enableLongShadows     = false;
            settings->grassDensity          = 0.35f;
            settings->grassDistance         = 60.0f;
            settings->maxVisiblePointShadows = 0.0f;
            settings->maxVisibleSpotShadows  = 0.0f;
            break;
        case 1: // Medium
            settings->dofQuality            = 0u;
            settings->enableAO              = true;
            settings->enableContactShadows  = true;
            settings->enableDistantShadows  = !IsMobilePlatform();
            settings->enableSSR             = false;
            settings->enableMLAA            = true;
            settings->enableBloom           = true;
            settings->enableLocalLights     = true;
            settings->enableDOF             = false;
            settings->msaaSamples           = 2u;
            settings->lodDistanceModifier   = 2.0f;
            settings->terrainLodDistance    = 3.0f;
            settings->godRaySamples         = 32.0f;
            settings->hbaoDirections        = 4.0f;
            settings->gtaoQuality           = GTAOQuality_Medium;
            settings->shadowMaxDistance     = SHADOW_MAX_DISTANCE * 0.6f;
            settings->enableLongShadows     = false;
            settings->grassDensity          = 0.65f;
            settings->grassDistance         = 100.0f;
            settings->maxVisiblePointShadows = 4.0f;
            settings->maxVisibleSpotShadows  = 4.0f;
            break;
        case 2: // High, matches the startup defaults
            settings->dofQuality            = 1u;
            settings->enableAO              = true;
            settings->enableContactShadows  = true;
            settings->enableDistantShadows  = !IsMobilePlatform();
            settings->enableSSR             = !IsMobilePlatform();
            settings->enableMLAA            = true;
            settings->enableBloom           = true;
            settings->enableLocalLights     = true;
            settings->enableDOF             = true;
            settings->msaaSamples           = 0u;
            settings->lodDistanceModifier   = 1.0f;
            settings->terrainLodDistance    = 2.0f;
            settings->godRaySamples         = 48.0f;
            settings->hbaoDirections        = 8.0f;
            settings->gtaoQuality           = GTAOQuality_High;
            settings->shadowMaxDistance     = SHADOW_MAX_DISTANCE;
            settings->enableLongShadows     = true;
            settings->grassDensity          = 1.0f;
            settings->grassDistance         = TERRAIN_GRASS_MAX_DISTANCE;
            settings->maxVisiblePointShadows = 8.0f;
            settings->maxVisibleSpotShadows  = 8.0f;
            break;
        case 3: // Ultra
            settings->dofQuality            = 1u;
            settings->enableDOF             = true;
            settings->enableAO              = true;
            settings->enableContactShadows  = true;
            settings->enableDistantShadows  = !IsMobilePlatform();
            settings->enableSSR             = !IsMobilePlatform();
            settings->enableMLAA            = true;
            settings->enableBloom           = true;
            settings->msaaSamples           = 2u;
            settings->enableLocalLights     = true;
            settings->lodDistanceModifier   = 0.2f;
            settings->terrainLodDistance    = 1.5f;
            settings->godRaySamples         = 64.0f;
            settings->hbaoDirections        = 12.0f;
            settings->gtaoQuality           = GTAOQuality_Ultra;
            settings->shadowMaxDistance     = SHADOW_MAX_DISTANCE;
            settings->enableLongShadows     = true;
            settings->grassDensity          = 1.0f;
            settings->grassDistance         = TERRAIN_GRASS_MAX_DISTANCE;
            settings->maxVisiblePointShadows = (f32)POINT_SHADOW_MAX_LIGHTS;
            settings->maxVisibleSpotShadows  = (f32)SPOT_SHADOW_MAX_LIGHTS;
            break;
    }
}

SDL_GPUTexture* RenderGetFinalTexture(void)
{
    return g_RenderFinalTexture;
}

static void ReleaseFrameTextureSet(FrameTextureSet* set)
{
    if (set->tex_depth)                    SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_depth);
    if (set->tex_hiz_depth)                SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_hiz_depth);
    if (set->tex_color)                    SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_color);
    if (set->tex_color_msaa)               SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_color_msaa);
    if (set->tex_depth_msaa)               SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_depth_msaa);
    if (set->tex_post)                     SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_post);
    if (set->tex_hiz)                      SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_hiz);
    if (set->tex_dof_far)                  SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_dof_far);
    if (set->tex_dof_near)                 SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_dof_near);
    if (set->tex_scene)                    SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_scene);
    if (set->tex_hbao)                     SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_hbao);
    if (set->tex_hbao_blur)                SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_hbao_blur);
    if (set->tex_hbao_normal)              SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_hbao_normal);
    if (set->tex_gtao_depth)               SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_gtao_depth);
    if (set->tex_contact_shadow)           SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_contact_shadow);
    if (set->tex_ssr)                      SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_ssr);
    for (u32 i = 0; i < BLOOM_MAX_MIPS; i++)
    {
        if (set->tex_bloom_downsample[i]) SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_bloom_downsample[i]);
        if (set->tex_bloom_upsample[i])   SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_bloom_upsample[i]);
    }
    if (set->tex_mlaa_edge_mask)           SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_mlaa_edge_mask);
    if (set->tex_mlaa_edge_count)          SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_mlaa_edge_count);
    if (set->tex_mlaa_output)              SDL_ReleaseGPUTexture(g_GPUDevice, set->tex_mlaa_output);
    *set = (FrameTextureSet){0};
}

static void QueueWindowFrameTexturesForRelease(WindowState* winstate)
{
    FrameTextureSet old = {
        .tex_depth                    = winstate->tex_depth,
        .tex_hiz_depth                = winstate->tex_hiz_depth,
        .tex_color                    = winstate->tex_color,
        .tex_color_msaa               = winstate->tex_color_msaa,
        .tex_depth_msaa               = winstate->tex_depth_msaa,
        .tex_post                     = winstate->tex_post,
        .tex_hiz                      = winstate->tex_hiz,
        .tex_dof_far                  = winstate->tex_dof_far,
        .tex_dof_near                 = winstate->tex_dof_near,
        .tex_scene                    = winstate->tex_scene,
        .tex_hbao                     = winstate->tex_hbao,
        .tex_hbao_blur                = winstate->tex_hbao_blur,
        .tex_hbao_normal              = winstate->tex_hbao_normal,
        .tex_gtao_depth               = winstate->tex_gtao_depth,
        .tex_contact_shadow           = winstate->tex_contact_shadow,
        .tex_ssr                      = winstate->tex_ssr,
        .tex_mlaa_edge_mask           = winstate->tex_mlaa_edge_mask,
        .tex_mlaa_edge_count          = winstate->tex_mlaa_edge_count,
        .tex_mlaa_output              = winstate->tex_mlaa_output,
        .releaseFrame                 = g_RenderFrameIndex + RESIZE_RELEASE_DELAY
    };
    for (u32 i = 0; i < BLOOM_MAX_MIPS; i++)
    {
        old.tex_bloom_downsample[i] = winstate->tex_bloom_downsample[i];
        old.tex_bloom_upsample[i] = winstate->tex_bloom_upsample[i];
        winstate->tex_bloom_downsample[i] = NULL;
        winstate->tex_bloom_upsample[i] = NULL;
    }
    winstate->tex_gtao_depth = NULL;
    winstate->tex_depth = winstate->tex_hiz_depth = winstate->tex_color = winstate->tex_color_msaa
                        = winstate->tex_depth_msaa = winstate->tex_post = winstate->tex_hiz = winstate->tex_hbao 
                        = winstate->tex_hbao_blur = winstate->tex_hbao_normal = winstate->tex_bloom_ping = winstate->tex_dof_far = winstate->tex_dof_near = winstate->tex_scene
                        = winstate->tex_contact_shadow = winstate->tex_ssr = winstate->tex_bloom_pong = winstate->tex_mlaa_edge_mask 
                        = winstate->tex_mlaa_edge_count = winstate->tex_mlaa_output = NULL;
    
    u32 slot = (u32)(g_RenderFrameIndex % RESIZE_RELEASE_DELAY);
    ReleaseFrameTextureSet(&g_ResizeReleaseQueue[slot]);
    g_ResizeReleaseQueue[slot] = old;
}

void RendererSetGizmoLines(const LineVertex* vertices, u32 count)
{
    count = Minu32(count, MAX_GIZMO_VERTICES);
    if (count > 0 && vertices)
        MemCopy(g_GizmoVertices, vertices, count * sizeof(LineVertex));
    g_NumGizmoVertices = vertices ? count : 0;
}

// per-chunk vertex ranges resident in the terrain geometry heap, converted to indirect
// draw commands so the depth and forward passes each render every chunk with a single
// SDL_DrawGPUPrimitivesIndirect (no per-frame vertex copy either, the heap's GPU mirror
// is flushed by UploadDirtyGeometry)
TerrainChunkDraw g_TerrainChunkDraws[MAX_TERRAIN_CHUNK_DRAWS];
u32              g_NumTerrainChunkDraws;
u32              g_NumTerrainShadowDraws;
u32              g_NumTerrainCascadeDraws[SHADOW_MATRIX_COUNT]; // commands of each culled list
static bool      gTerrainDrawsDirty;
f32              g_TerrainBrushPosRadius[4]; // xyz brush position, w radius (<= 0 inactive)

// the terrain vertex shader reads its chunk from SV_InstanceID (no DrawIndex on any backend): every chunk draw
// is one instance whose first_instance is the draw index (SDL requires drawIndirectFirstInstance on Vulkan)
#define TERRAIN_FIRST_INSTANCE(drawIndex) (drawIndex)

void RendererSetTerrainChunkDraws(const TerrainChunkDraw* draws, u32 visibleCount, u32 count)
{
    count = draws ? Minu32(count, MAX_TERRAIN_CHUNK_DRAWS) : 0;
    if (count > 0)
        MemCopy(g_TerrainChunkDraws, draws, count * sizeof(TerrainChunkDraw));
    g_NumTerrainShadowDraws = count;
    g_NumTerrainChunkDraws = Minu32(visibleCount, count);
    gTerrainDrawsDirty = true;
}

void UploadTerrainChunkDraws(void)
{
    const TerrainChunkDraw* draws = g_TerrainChunkDraws;
    u32 count = g_NumTerrainShadowDraws;
    if (!gTerrainDrawsDirty || count == 0 || !g_RenderState.terrainDrawArgsBuffer)
        return;
    gTerrainDrawsDirty = false;

    // the draw index rides in first_instance, see TERRAIN_FIRST_INSTANCE and TerrainChunk.hlsl
    static SDL_GPUIndexedIndirectDrawCommand commands[MAX_TERRAIN_CHUNK_DRAWS];
    static u32 chunkLocations[MAX_TERRAIN_CHUNK_DRAWS * 2u];
    for (u32 i = 0; i < count; i++)
    {
        commands[i] = (SDL_GPUIndexedIndirectDrawCommand){ draws[i].indexCount, 1u, draws[i].firstIndex, draws[i].baseVertex, TERRAIN_FIRST_INSTANCE(i) };
        chunkLocations[i * 2u + 0u] = draws[i].chunkXY;
        chunkLocations[i * 2u + 1u] = draws[i].chunkZ;
    }
    UpdateGPUBufferCycle(g_RenderState.terrainDrawArgsBuffer, commands,
                         count * sizeof(SDL_GPUIndexedIndirectDrawCommand), 0, true);
    if (g_RenderState.terrainChunkLocationBuffer)
        UpdateGPUBufferCycle(g_RenderState.terrainChunkLocationBuffer, chunkLocations, count * sizeof(u32) * 2u, 0, true);
}

// writes one draw list per cascade with the chunks inside of it, a long view distance has tens of thousands that are
// not. the draw index stays that of the full list, so every list shares the chunk location buffer.
// the lists start g_NumTerrainShadowDraws commands apart, g_NumTerrainCascadeDraws[cascade] are used
void RendererCullTerrainShadowDraws(const mat4x4 cascadeViewProj[SHADOW_MATRIX_COUNT], const bool updateCascades[SHADOW_MATRIX_COUNT])
{
    u32 count = g_NumTerrainShadowDraws;
    if (count == 0 || !g_RenderState.terrainShadowArgsBuffer)
        return;

    static SDL_GPUIndexedIndirectDrawCommand commands[MAX_TERRAIN_CHUNK_DRAWS * SHADOW_MATRIX_COUNT];
    for (u32 cascade = 0; cascade < SHADOW_MATRIX_COUNT; cascade++)
    {
        if (!updateCascades[cascade]) continue; // not drawn this frame

        FrustumPlanes frustum = CreateFrustumPlanes(cascadeViewProj[cascade]);
        SDL_GPUIndexedIndirectDrawCommand* list = commands + cascade * count;
        u32 numVisible = 0;
        for (u32 i = 0; i < count; i++)
        {
            const TerrainChunkDraw* draw = &g_TerrainChunkDraws[i];
            v128f chunkMin = VecSetR((f32)(s16)(draw->chunkXY & 0xFFFFu) * (f32)T_CHUNK_CELLS,
                                     (f32)(s16)(draw->chunkXY >> 16)     * (f32)T_CHUNK_CELLS,
                                     (f32)(s16)(draw->chunkZ & 0xFFFFu)  * (f32)T_CHUNK_CELLS, 0.0f);
            v128f chunkMax = VecAdd(chunkMin, VecSet1((f32)T_CHUNK_CELLS));
            if (!CheckAABBCulled(chunkMin, chunkMax, frustum.planes)) continue;
            list[numVisible++] = (SDL_GPUIndexedIndirectDrawCommand){ draw->shadowIndexCount, 1u, draw->shadowFirstIndex, draw->baseVertex, TERRAIN_FIRST_INSTANCE(i) };
        }
        g_NumTerrainCascadeDraws[cascade] = numVisible;
    }
    UpdateGPUBufferCycle(g_RenderState.terrainShadowArgsBuffer, commands,
                         count * SHADOW_MATRIX_COUNT * sizeof(SDL_GPUIndexedIndirectDrawCommand), 0, true);
}

void RendererSetTerrainBrush(float3 position, f32 radius)
{
    g_TerrainBrushPosRadius[0] = position.x;
    g_TerrainBrushPosRadius[1] = position.y;
    g_TerrainBrushPosRadius[2] = position.z;
    g_TerrainBrushPosRadius[3] = radius;
}

void RendererSetOutlineTargets(const OutlineTarget* targets, u32 count)
{
    count = Minu32(count, MAX_OUTLINE_TARGETS);
    if (count > 0 && targets)
        MemCopy(g_OutlineTargets, targets, count * sizeof(OutlineTarget));
    g_NumOutlineTargets = targets ? count : 0;
}

void RendererClearOutlineTarget(void)
{
    g_NumOutlineTargets = 0;
}

void RendererSetLights(const LightGPU* lights, u32 count)
{
    if (!lights && count > 0u)
    {
        AX_WARN("RendererSetLights called with null lights");
        count = 0u;
    }
    count = Minu32(count, MAX_LIGHT_COUNT);
    if (count > 0u) MemCopy(g_RenderLights, lights, sizeof(LightGPU) * count);
    g_RenderState.numLights = count;
    g_LightDebugInfo.totalLights = count;
    g_LightDebugInfo.maxLights = MAX_LIGHT_COUNT;
}

u32 RendererGetLightCount(void)
{
    return g_RenderState.numLights;
}

RenderLightDebugInfo RendererGetLightDebugInfo(void)
{
    g_LightDebugInfo.totalLights = g_RenderState.numLights;
    if (!g_RenderSettings.enableLocalLights || g_RenderState.numLights == 0u)
        g_LightDebugInfo.submittedLights = 0u;
    g_LightDebugInfo.maxLights = MAX_LIGHT_COUNT;
    return g_LightDebugInfo;
}

void CreateDrawBuffers(DrawBuffers* draw, u32 maxEntities, u32 maxGroups, bool occlusionLists)
{
    draw->sparseIndices = CreateBuffer(NULL, maxEntities * MESH_LOD_COUNT * sizeof(u32), BReadRasterBit |  BWriteComputeBit, "CPDrawSparseIndices");
    draw->args          = CreateBuffer(NULL, maxGroups * MESH_LOD_COUNT * sizeof(SDL_GPUIndexedIndirectDrawCommand), BIndirectBit | BWriteComputeBit, "CPDrawArgs");
    draw->occludedList  = NULL;
    draw->lateArgs      = NULL;
    draw->occludedDispatch = NULL;
    if (!occlusionLists) return;
    // 4 word header (late cull dispatch args + count) then the entities, see CullDrawArgsCompute.hlsl
    draw->occludedList  = CreateBuffer(NULL, (maxEntities + 4u) * sizeof(u32), BWriteComputeBit, "CPOccludedList");
    draw->occludedDispatch = CreateBuffer(NULL, sizeof(u32) * 4u, BIndirectBit, "CPOccludedDispatch");
}

void CreateRenderSetBuffers(RenderSetBuffers* buffers, u32 maxEntities, u32 maxGroups, bool lateDraws)
{
    size_t groupBytes  = maxGroups * sizeof(PrimitiveGroupGPU);
    size_t groupLODBytes = maxGroups * sizeof(PrimitiveGroupLOD);
    size_t entityBytes = maxEntities * sizeof(Entity);
    
    CreateDrawBuffers(&buffers->draw, maxEntities, maxGroups, lateDraws);
    MemsetZero(&buffers->drawLate, sizeof(buffers->drawLate));
    if (lateDraws)
    {
        CreateDrawBuffers(&buffers->drawLate, maxEntities, maxGroups, false);
        buffers->draw.lateArgs = buffers->drawLate.args;
    }
    buffers->primitiveGroup    = CreateBuffer(NULL, groupBytes, BReadCompute, "CPPrimitiveGroups");
    buffers->primitiveGroupLOD = CreateBuffer(NULL, groupLODBytes, BReadCompute, "CPPrimitiveGroupLODs");
    buffers->entity            = CreateBuffer(NULL, entityBytes, BReadRasterBit | BReadCompute, "CPEntities");
    buffers->visibleCount      = CreateBuffer(NULL, sizeof(u32), BWriteComputeBit, "CPVisibleCount");
    buffers->dispatchArgs      = CreateBuffer(NULL, sizeof(u32) * 6, BIndirectBit | BWriteComputeBit, "CPDispatchArgs");
}

// re-uploads the render set data that only changes when entities or bundles are added/removed
static void UploadRenderSetStatics(const RenderSet* set, RenderSetBuffers* buffers)
{
    if (set->numGroups == 0) return;
    ArenaMark mark = ArenaSave(&GlobalArena);
    PrimitiveGroupGPU* gpuGroups = (PrimitiveGroupGPU*)ArenaAllocAlign(&GlobalArena, set->numGroups * sizeof(PrimitiveGroupGPU), 16u);
    PrimitiveGroupLOD* lodGroups = (PrimitiveGroupLOD*)ArenaAllocAlign(&GlobalArena, set->numGroups * sizeof(PrimitiveGroupLOD), 16u);
    if (!gpuGroups || !lodGroups) { ArenaRestore(&GlobalArena, mark); return;} 
    MemsetZero(gpuGroups, set->numGroups * sizeof(PrimitiveGroupGPU));
    MemsetZero(lodGroups, set->numGroups * sizeof(PrimitiveGroupLOD));

    for (u32 i = 0; i < set->numGroups; i++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[i];
        v128u aabbMinEntity   = VecBitcastU32(group->aabbMin);
        v128u aabbMaxMaterial = VecBitcastU32(group->aabbMax);
        VeciSetW(aabbMinEntity  , group->entityOffset);
        VeciSetW(aabbMaxMaterial, (u32)group->materialIndex | ((u32)group->numEntities << 16u));
        VecStoreI(gpuGroups[i].aabbMinEntity  , aabbMinEntity);
        VecStoreI(gpuGroups[i].aabbMaxMaterial, aabbMaxMaterial);
    }
    
    for (u32 i = 0; i < set->numGroups; i++)
    {
        const PrimitiveGroup* group = &set->primitiveGroups[i];
        VecStoreI(lodGroups[i].lodIndexOffset , VeciLoad(group->lodIndexOffset));
        VecStoreI(lodGroups[i].lodNumIndices  , VeciLoad(group->lodNumIndices));
        VecStoreI(lodGroups[i].lodVertexOffset, VeciLoad(group->lodVertexOffset));
        VecStoreI(lodGroups[i].lodNumVertices , VeciLoad(group->lodNumVertices));
    }

    // cycle: runs every frame while physics bodies or debris move, must not wait on the gpu
    UpdateGPUBufferCycle(buffers->primitiveGroup, gpuGroups, set->numGroups * sizeof(PrimitiveGroupGPU), 0, true);
    UpdateGPUBufferCycle(buffers->primitiveGroupLOD, lodGroups, set->numGroups * sizeof(PrimitiveGroupLOD), 0, true);
    ArenaRestore(&GlobalArena, mark);
}

void Rendering_QueueGeometryUpload(GeometryBufferKind kind, u32 begin, u32 end)
{
    if (end <= begin || kind < 0 || kind >= GeometryBuffer_Count) return;
    SDL_LockSpinlock(&g_GeometryUploadLock);
    u32* num = &g_NumGeometryDirty[kind];
    if (*num == GEOMETRY_DIRTY_MAX)
    {
        // full, widen the last range instead of dropping the upload
        GeometryDirtyRange* last = &g_GeometryDirty[kind][GEOMETRY_DIRTY_MAX - 1u];
        last->begin = Minu32(last->begin, begin);
        last->end   = Maxu32(last->end, end);
    }
    else
    {
        g_GeometryDirty[kind][(*num)++] = (GeometryDirtyRange){ begin, end };
    }
    SDL_UnlockSpinlock(&g_GeometryUploadLock);
}

// records the queued geometry ranges into one copy pass of cmd, called every frame and on init.
// never waits: submission order keeps draws of earlier frames ahead of the overwrite
static void UploadDirtyGeometry(SDL_GPUCommandBuffer* cmd)
{
    if (!g_RenderState.indexBuffer) return;

    SDL_GPUBuffer* gpuBuffers[GeometryBuffer_Count] = {
        g_RenderState.skinned.vertexBuffer, g_RenderState.surface.vertexBuffer, g_RenderState.indexBuffer,
        g_RenderState.terrainVertexBuffer, g_RenderState.terrainIndexBuffer
    };
    const u8* sources[GeometryBuffer_Count] = {
        (const u8*)gGFX.SkinnedVertexBuffer, (const u8*)gGFX.SurfaceVertexBuffer, (const u8*)gGFX.IndexBuffer,
        (const u8*)gGFX.TerrainVertexBuffer, (const u8*)gGFX.TerrainIndexBuffer
    };
    const size_t strides[GeometryBuffer_Count] = {
        sizeof(ASkinedVertex), sizeof(AVertex), sizeof(u32),
        sizeof(tVertex), sizeof(u16)
    };

    // Snapshot and clear the queue under the lock, then do the (slower) GPU copies without holding
    // it, so a baking worker thread never spins waiting on a transfer. The source ranges are stable
    // once queued: the worker writes all geometry before it calls Rendering_QueueGeometryUpload.
    GeometryDirtyRange ranges[GeometryBuffer_Count][GEOMETRY_DIRTY_MAX];
    u32 counts[GeometryBuffer_Count];
    SDL_LockSpinlock(&g_GeometryUploadLock);
    for (u32 kind = 0; kind < GeometryBuffer_Count; kind++)
    {
        counts[kind] = g_NumGeometryDirty[kind];
        MemCopy(ranges[kind], g_GeometryDirty[kind], counts[kind] * sizeof(GeometryDirtyRange));
        g_NumGeometryDirty[kind] = 0;
    }
    SDL_UnlockSpinlock(&g_GeometryUploadLock);

    SDL_GPUBufferRegion regions[GeometryBuffer_Count * GEOMETRY_DIRTY_MAX];
    const u8* regionSources[GeometryBuffer_Count * GEOMETRY_DIRTY_MAX];
    u32 numRegions = 0u, totalBytes = 0u;
    for (u32 kind = 0; kind < GeometryBuffer_Count; kind++)
    {
        if (!gpuBuffers[kind]) continue;
        for (u32 i = 0; i < counts[kind]; i++)
        {
            GeometryDirtyRange range = ranges[kind][i];
            u32 offset = (u32)((size_t)range.begin * strides[kind]);
            u32 size   = (u32)((size_t)(range.end - range.begin) * strides[kind]);
            regions[numRegions] = (SDL_GPUBufferRegion){ .buffer = gpuBuffers[kind], .offset = offset, .size = size };
            regionSources[numRegions++] = sources[kind] + offset;
            totalBytes += size;
        }
    }
    if (numRegions == 0u) return;

    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size  = totalBytes
    });
    if (!transfer) { AX_WARN("geometry transfer buffer: %s", SDL_GetError()); return; }

    u8* mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, transfer, false);
    if (!mapped)
    {
        AX_WARN("geometry transfer map: %s", SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer);
        return;
    }
    for (u32 i = 0, at = 0; i < numRegions; at += regions[i].size, i++)
        MemCopy(mapped + at, regionSources[i], regions[i].size);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer);

    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmd);
    for (u32 i = 0, at = 0; i < numRegions; at += regions[i].size, i++)
        SDL_UploadToGPUBuffer(copyPass, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = transfer, .offset = at },
                              &regions[i], false);
    SDL_EndGPUCopyPass(copyPass);
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer); // SDL defers the teardown until the gpu is done
}

void InitBuffers(void)
{
    g_RenderState.skinned.vertexBuffer     = CreateBuffer(NULL, MAX_SKINNED_SOURCE_VERTEX * sizeof(ASkinedVertex), BVertexBit | BReadCompute, "CPSkinnedVertexBuffer");
    g_RenderState.surface.vertexBuffer     = CreateBuffer(NULL, MAX_VERTEX * sizeof(AVertex), BVertexBit, "CPSurfaceVertexBuffer");
    g_RenderState.indexBuffer              = CreateBuffer(NULL, MAX_INDEX  * sizeof(int)    , SDL_GPU_BUFFERUSAGE_INDEX, "CPIndexBuffer");
    g_RenderState.lineBuffer               = CreateBuffer(NULL, sizeof(LineVertex) * MAX_LINE_COUNT   , BVertexBit     | BWriteComputeBit, "CPLineVertexBuffer");
    g_RenderState.lineDrawArgsBuffer       = CreateBuffer(NULL, sizeof(u32) * 8                        , BIndirectBit   | BWriteComputeBit, "CPLinedrawArgsBuffer");
    g_RenderState.gizmoLineBuffer          = CreateBuffer(NULL, sizeof(LineVertex) * MAX_GIZMO_VERTICES, BVertexBit                      , "CPGizmoLineBuffer");
    g_RenderState.terrainVertexBuffer      = CreateBuffer(NULL, sizeof(tVertex) * T_MAX_VERTICES    , BVertexBit, "CPTerrainChunkVertexBuffer");
    g_RenderState.terrainIndexBuffer       = CreateBuffer(NULL, sizeof(u16) * T_MAX_INDICES, SDL_GPU_BUFFERUSAGE_INDEX, "CPTerrainChunkIndexBuffer");
    g_RenderState.terrainDrawArgsBuffer    = CreateBuffer(NULL, sizeof(SDL_GPUIndexedIndirectDrawCommand) * MAX_TERRAIN_CHUNK_DRAWS, BIndirectBit, "CPTerrainDrawArgsBuffer");
    g_RenderState.terrainShadowArgsBuffer  = CreateBuffer(NULL, sizeof(SDL_GPUIndexedIndirectDrawCommand) * MAX_TERRAIN_CHUNK_DRAWS * SHADOW_MATRIX_COUNT, BIndirectBit, "CPTerrainShadowArgsBuffer");
    g_RenderState.terrainChunkLocationBuffer = CreateBuffer(NULL, sizeof(u32) * 2u * MAX_TERRAIN_CHUNK_DRAWS, BReadRasterBit, "CPTerrainChunkLocationBuffer");
    g_RenderState.lightBuffer              = CreateBuffer(NULL, sizeof(LightGPU) * MAX_LIGHT_COUNT     , BReadRasterBit | BReadCompute    , "CPLightBuffer");
    for (u32 i = 0; i < 2u; i++) // 64 bytes holds an occludedList header and one IndexedDrawCommand
        g_RenderState.cullDummyBuffers[i] = CreateBuffer(NULL, 64u, BWriteComputeBit, "CPCullDummy");
    g_RenderState.lightVisibilityBuffer    = CreateBuffer(NULL, sizeof(u32) * MAX_LIGHT_COUNT          , BWriteComputeBit, "CPLightVisibilityBuffer");
    // clustered light lists (BuildLightGridCompute): lightGrid holds a {offset,count} per cluster, lightIndex
    // MAX_LIGHTS_PER_CLUSTER slots per cluster. read by the forward shaders and the froxel fog
    g_RenderState.lightGridBuffer      = CreateBuffer(NULL, sizeof(u32) * 2u * LIGHT_CLUSTER_COUNT                , BReadRasterBit | BReadCompute | BWriteComputeBit, "CPLightGridBuffer");
    g_RenderState.lightIndexBuffer     = CreateBuffer(NULL, sizeof(u32) * LIGHT_CLUSTER_COUNT * MAX_LIGHTS_PER_CLUSTER, BReadRasterBit | BReadCompute | BWriteComputeBit, "CPLightIndexBuffer");
    f32 initialExposureState[4] = { 1.0f, 10.0f, 0.0f, 0.0f }; // exposure, dof focus distance, dof coc scale, dof coc bias
    g_RenderState.exposureBuffer       = CreateBuffer(initialExposureState, sizeof(initialExposureState), BReadCompute | BWriteComputeBit, "CPAutoExposureBuffer");

    g_LightVisTransfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
        .size  = sizeof(u32) * MAX_LIGHT_COUNT
    });
    for (u32 i = 0; i < MAX_LIGHT_COUNT; i++)
        g_LightVisiblePrev[i] = 1u;

    SDL_GPUCommandBuffer* geometryCmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (geometryCmd)
    {
        UploadDirtyGeometry(geometryCmd);
        SDL_SubmitGPUCommandBuffer(geometryCmd);
    }
    g_LightDebugInfo.maxLights = MAX_LIGHT_COUNT;
    UIInit();
}

static void UploadLightBuffer(void)
{
    if (!g_RenderState.lightBuffer || g_RenderState.numLights == 0u)
    {
        g_LightDebugInfo.submittedLights = 0u;
        return;
    }
    UpdateGPUBufferCycle(g_RenderState.lightBuffer, g_RenderLights, sizeof(LightGPU) * g_RenderState.numLights, 0, true);
    g_LightDebugInfo.submittedLights = g_RenderState.numLights;
}

static void ReleaseQueuedResizeTextures(bool force)
{
    for (u32 i = 0; i < RESIZE_RELEASE_DELAY; i++)
    {
        FrameTextureSet* set = &g_ResizeReleaseQueue[i];
        if (!set->releaseFrame) continue;
        if (force || g_RenderFrameIndex >= set->releaseFrame) ReleaseFrameTextureSet(set);
    }
}

static void ResizeWindowFrameTextures(WindowState* winstate, u32 width, u32 height)
{
    QueueWindowFrameTexturesForRelease(winstate);
    CreateWindowBuffers();
    Camera_RecalculateProjection(&g_Camera, (s32)width, (s32)height);
}

static SDL_GPUColorTargetInfo MakeMainColorTarget(WindowState* winstate)
{
    SDL_GPUColorTargetInfo target;
    SDL_zero(target);
    target.load_op  = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.clear_color.a = 0.0f; // alpha is particle coverage over the sky, see TonemapCompute.hlsl
    target.texture  = winstate->tex_color;
    if (g_RenderState.sceneSampleCount != SDL_GPU_SAMPLECOUNT_1 && winstate->tex_color_msaa)
    {
        target.texture = winstate->tex_color_msaa;
        target.store_op = SDL_GPU_STOREOP_RESOLVE;
        target.resolve_texture = winstate->tex_color;
    }
    return target;
}

static SDL_GPUColorTargetInfo MakeLoadedSceneColorTarget(WindowState* winstate) {
    SDL_GPUColorTargetInfo target;
    SDL_zero(target);
    target.load_op  = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.texture  = winstate->tex_color;
    target.cycle    = false;
    return target;
}

static SDL_GPUColorTargetInfo MakeLoadedTextureTarget(SDL_GPUTexture* texture) {
    SDL_GPUColorTargetInfo target;
    SDL_zero(target);
    target.load_op  = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.texture  = texture;
    target.cycle    = false;
    return target;
}

SDL_GPUDepthStencilTargetInfo MakeDepthTarget(SDL_GPUTexture* texture, SDL_GPULoadOp loadOp) {
    SDL_GPUDepthStencilTargetInfo target;
    SDL_zero(target);
    target.clear_depth      = 1.0f; // standard-Z default (shadow maps); camera overrides to 0 (reversed-Z)
    target.load_op          = loadOp;
    target.store_op         = SDL_GPU_STOREOP_STORE;
    target.stencil_load_op  = SDL_GPU_LOADOP_DONT_CARE;
    target.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    target.texture          = texture;
    return target;
}

static SDL_GPUDepthStencilTargetInfo MakeForwardDepthTarget(WindowState* winstate) {
    if (g_RenderState.sceneSampleCount != SDL_GPU_SAMPLECOUNT_1 && winstate->tex_depth_msaa) {
        SDL_GPUDepthStencilTargetInfo target = MakeDepthTarget(winstate->tex_depth_msaa, SDL_GPU_LOADOP_CLEAR);
        target.store_op = SDL_GPU_STOREOP_DONT_CARE;
        target.clear_depth = 0.0f; // reversed-Z camera depth: far plane = 0
        return target;
    }
    return MakeDepthTarget(winstate->tex_depth, SDL_GPU_LOADOP_LOAD);
}

static void ApplyRuntimeGraphicsSettings(WindowState* winstate) {
    GraphicsApplyVSync();
    const bool shadersReloaded = ShaderPackUpdate();
    const bool msaaChanged = GraphicsApplyMSAASettings();
    GraphicsApplyShadowMapSize();
    if (!msaaChanged && !shadersReloaded) return;

    SDL_WaitForGPUIdle(g_GPUDevice);
    DestroyRenderPipelines();
    InitRenderPipelines();
    if (shadersReloaded)
    {
        TextureSystem_DestroyDevice();
        TextureSystem_InitDevice();
        TerrainGrass_ReloadShaders();
        UIReloadShaders();
        MeshCapture_ReloadShaders();
    }
    if (!msaaChanged) return;
    ReleaseQueuedResizeTextures(true);
    QueueWindowFrameTexturesForRelease(winstate);
    CreateWindowBuffers();
}

static SDL_GPUColorTargetInfo MakeHiZDepthTarget(WindowState* winstate) {
    SDL_GPUColorTargetInfo target;
    SDL_zero(target);
    target.load_op  = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.clear_color.r = 0.0f; // reversed-Z: empty/far depth = 0 (sky, HBAO and light-grid read this)
    target.texture = winstate->tex_hiz_depth;
    return target;
}

static void UploadRenderSetEntities(RenderSet* set, RenderSetBuffers* buffers) {
    if (set->numEntities == 0) return;
    UpdateGPUBufferCycle(buffers->entity, set->entities, set->numEntities * sizeof(Entity), 0ull, true);
}

bool g_LateDrawsActive;

Scene* g_ExtraScenes[MAX_EXTRA_SCENES];
u32    g_NumExtraScenes;

void RendererAddExtraScene(Scene* scene)
{
    for (u32 i = 0; i < g_NumExtraScenes; i++)
        if (g_ExtraScenes[i] == scene) return;
    if (g_NumExtraScenes == MAX_EXTRA_SCENES) { AX_WARN("too many extra scenes, max %u", MAX_EXTRA_SCENES); return; }
    g_ExtraScenes[g_NumExtraScenes++] = scene;
}

void RendererRemoveExtraScene(const Scene* scene)
{
    u32 kept = 0;
    for (u32 i = 0; i < g_NumExtraScenes; i++)
        if (g_ExtraScenes[i] != scene) g_ExtraScenes[kept++] = g_ExtraScenes[i];
    g_NumExtraScenes = kept;
}

// two phase occlusion, second half of CullScene: re-tests what the early camera cull's Hi-Z (last frame's) rejected
static void CullSceneLate(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags)
{
    // opaque surfaces only: skinned and transparent objects rarely hide behind them, they keep the one
    // frame Hi-Z latency
    Scene* scene = GetActiveScene();
    DispatchCullDrawArgsLate(cmd, &scene->surfaceSet, &scene->surfaceBuffers, &scene->surfaceBuffers.draw, &scene->surfaceBuffers.drawLate, planes, viewProj, flags);
    for (u32 i = 0; i < g_NumExtraScenes; i++)
    {
        Scene* extra = g_ExtraScenes[i];
        if (extra->surfaceSet.numGroups == 0u) continue;
        DispatchCullDrawArgsLate(cmd, &extra->surfaceSet, &extra->surfaceBuffers, &extra->surfaceBuffers.draw,
                                 &extra->surfaceBuffers.drawLate, planes, viewProj, flags);
    }
}

static SDL_GPUColorTargetInfo MakeHiZDepthLoadTarget(WindowState* winstate) {
    SDL_GPUColorTargetInfo target = MakeHiZDepthTarget(winstate);
    target.load_op = SDL_GPU_LOADOP_LOAD;
    return target;
}

void CullScene(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags)
{
    Scene* scene = GetActiveScene();
    CullDrawFlags noLate = flags & ~CullDrawFlag_OccludedOutput; // see CullSceneLate
    DispatchCullDrawArgsCompute(cmd, &scene->skinnedSet, &scene->skinnedBuffers, &scene->skinnedBuffers.draw, planes, viewProj, noLate, 1u, NULL);
    if ((flags & CullDrawFlag_ExcludeTransparent) == 0) 
        DispatchCullDrawArgsCompute(cmd, &scene->surfaceSet, &scene->surfaceBuffers, &scene->transparentDrawBuffers, planes, viewProj, noLate | CullDrawFlag_Transparent, 1u, NULL);
    DispatchCullDrawArgsCompute(cmd, &scene->surfaceSet, &scene->surfaceBuffers, &scene->surfaceBuffers.draw, planes, viewProj, flags, 1u, NULL);
}

void CullExtraScenes(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags,
                     u32 instanceMultiplier, const f32 cullSphere[4])
{
    for (u32 i = 0; i < g_NumExtraScenes; i++)
    {
        Scene* extra = g_ExtraScenes[i];
        if (extra->surfaceSet.numGroups == 0u) continue;
        DispatchCullDrawArgsCompute(cmd, &extra->surfaceSet, &extra->surfaceBuffers, &extra->surfaceBuffers.draw,
                                    planes, viewProj, flags, instanceMultiplier, cullSphere);
    }
}

static void GatherSkinnedAnimationVisibility(SDL_GPUCommandBuffer* cmd, RenderSet* skinnedSet, RenderSetBuffers* skinnedBuffers,
                                             FrustumPlanes cameraFrustum, mat4x4 cameraViewProj, bool enableHiZ,
                                             const ShadowData* pointShadows, const ShadowData* spotShadows)
{

    u32 flags = CullDrawFlag_VisibilityOutput | CullDrawFlag_ResetVisibility;
    if (enableHiZ) flags |= CullDrawFlag_EnableHiZ; // only test occlusion when the Hi-Z (matrix+depth) pair is valid
    DispatchCullDrawArgsCompute(cmd, skinnedSet, skinnedBuffers, &skinnedBuffers->draw, cameraFrustum, cameraViewProj, flags, 1u, NULL);

    ShadowCascadeData cascades = GetShadowCascades();
    for (u32 cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++)
    {
        mat4x4 shadowViewProj = cascades.lightViewProj[cascade];
        FrustumPlanes shadowFrustum = CreateFrustumPlanes(shadowViewProj);
        DispatchCullDrawArgsCompute(cmd, skinnedSet, skinnedBuffers, &skinnedBuffers->draw, shadowFrustum, shadowViewProj,
                                      CullDrawFlag_VisibilityOutput | CullDrawFlag_Shadow, 1u, NULL);
    }

    for (u32 shadow = 0; shadow < pointShadows->count; shadow++)
    {
        LightGPU* light = &g_RenderLights[pointShadows->lightIndices[shadow]];
        u32 baseLayer = light->shadowIndex * POINT_SHADOW_FACE_COUNT;
        DispatchCullDrawArgsCompute(cmd, skinnedSet, skinnedBuffers, &skinnedBuffers->draw, (FrustumPlanes){0}, pointShadows->lightViewProj[baseLayer],
                                      CullDrawFlag_VisibilityOutput | CullDrawFlag_CullSphere,  1u, light->positionRadius);
    }

    for (u32 shadow = 0; shadow < spotShadows->count; shadow++)
    {
        LightGPU* light = &g_RenderLights[spotShadows->lightIndices[shadow]];
        mat4x4 shadowViewProj = spotShadows->lightViewProj[light->shadowIndex];
        DispatchCullDrawArgsCompute(cmd, skinnedSet, skinnedBuffers, &skinnedBuffers->draw, CreateFrustumPlanes(shadowViewProj), shadowViewProj,
                                    CullDrawFlag_VisibilityOutput, 1u, NULL);
    }
}

// uploads the animation instances, culls the skinned entities and runs the animation compute into the bone buffer
static SDL_GPUCommandBuffer* RecordAnimations(Scene* scene)
{
    if (!scene || !scene->animSystem.boneBuffer) return NULL;
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!cmd)
    {
        AX_WARN("animation: no command buffer: %s", SDL_GetError());
        return NULL;
    }
    AnimationSystem_FlushInstances(&scene->animSystem);
    f32 sphere[4];
    MemCopy(sphere, &g_Camera.position, sizeof(float3));
    sphere[3] = 300.0f; // skinned objects that are 300mt distance to camera is visible
    const u32 flags = CullDrawFlag_VisibilityOutput | CullDrawFlag_CullSphere | CullDrawFlag_ResetVisibility;
    DispatchCullDrawArgsCompute(cmd, &scene->skinnedSet, &scene->skinnedBuffers, &scene->skinnedBuffers.draw,
                                (FrustumPlanes){0}, M44Identity(), flags,  1u, sphere);

    DispatchAnimationCompute(cmd, &scene->skinnedSet, &scene->skinnedBuffers, &scene->animSystem);
    AnimationSystem_UploadBoneOverrides(&scene->animSystem, cmd);
    return cmd;
}

// uploads the instances and runs the animation compute, nothing is read back (AnimationPose_* poses on the cpu)
void RendererDispatchAnimations(Scene* scene)
{
    SDL_GPUCommandBuffer* cmd = RecordAnimations(scene);
    if (!cmd) return;
    u64 gpuBegin = ProfilerGpuBegin();
    SDL_SubmitGPUCommandBuffer(cmd);
    ProfilerGpuEnd(GpuZone_Animation, gpuBegin);
}

#ifdef IS_WEB
static SDL_GPUTexture* g_WebBackbuffer;
static u32 g_WebBackbufferW, g_WebBackbufferH;

// screen sized color target standing in for the swapchain texture during the frame
static SDL_GPUTexture* WebBackbuffer(u32* width, u32* height)
{
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_SDLWindow, &w, &h);
    *width = (u32)Maxs32(w, 1);
    *height = (u32)Maxs32(h, 1);
    if (g_WebBackbuffer && g_WebBackbufferW == *width && g_WebBackbufferH == *height)
        return g_WebBackbuffer;

    if (g_WebBackbuffer) SDL_ReleaseGPUTexture(g_GPUDevice, g_WebBackbuffer);
    SDL_GPUTextureFormat format = SDL_GetGPUSwapchainTextureFormat(g_GPUDevice, g_SDLWindow);
    g_WebBackbuffer  = CreateTexture2D(*width, *height, format, TEX_COLOR_TARGET | TEX_SAMPLER, TEX_SMP_CNT1, 1, "Web Backbuffer");
    g_WebBackbufferW = *width;
    g_WebBackbufferH = *height;
    return g_WebBackbuffer;
}

static void WebAcquireAndPresent(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* backbuffer, u32 width, u32 height)
{
    SDL_GPUTexture* swapchainTexture = NULL;
    Uint32 swapW = 0, swapH = 0;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g_SDLWindow, &swapchainTexture, &swapW, &swapH) || !swapchainTexture)
    {
        AX_WARN("Failed to acquire swapchain texture: %s", SDL_GetError());
        return; // the frame is submitted anyway, only this present is skipped
    }
    SDL_GPUBlitInfo blit = {0};
    blit.source.texture      = backbuffer;
    blit.source.w            = width;
    blit.source.h            = height;
    blit.destination.texture = swapchainTexture;
    blit.destination.w       = swapW;
    blit.destination.h       = swapH;
    blit.load_op             = SDL_GPU_LOADOP_DONT_CARE;
    blit.filter              = SDL_GPU_FILTER_NEAREST;
    SDL_BlitGPUTexture(cmd, &blit);
}
#endif

static void UploadSceneData(Scene* scene)
{
    if (scene->renderDataDirty || scene->skinnedSet.layoutDirty || scene->surfaceSet.layoutDirty)
    {
        UploadRenderSetStatics(&scene->skinnedSet, &scene->skinnedBuffers);
        UploadRenderSetStatics(&scene->surfaceSet, &scene->surfaceBuffers);
        scene->skinnedSet.layoutDirty = scene->surfaceSet.layoutDirty = 0;
        scene->renderDataDirty = 0;
    }
    UploadRenderSetEntities(&scene->skinnedSet, &scene->skinnedBuffers);
    UploadRenderSetEntities(&scene->surfaceSet, &scene->surfaceBuffers);

    // uploaded here so shadow and camera passes of this frame never cull a stale gpu copy with the
    // current entity counts. unlike the active scene only when something changed
    for (u32 i = 0; i < g_NumExtraScenes; i++)
    {
        Scene* extra = g_ExtraScenes[i];
        if (!extra->renderDataDirty && !extra->surfaceSet.layoutDirty) continue;
        UploadRenderSetStatics(&extra->surfaceSet, &extra->surfaceBuffers);
        UploadRenderSetEntities(&extra->surfaceSet, &extra->surfaceBuffers);
        extra->surfaceSet.layoutDirty = 0;
        extra->renderDataDirty = 0;
    }
}

// Consume the previous frame's light-visibility readback if the GPU has finished it (non-blocking: if not
// ready, keep last frame's data). This drives occlusion-based shadow culling without a pipeline stall.
static void PollLightVisibility(void)
{
    if (g_LightVisFence && SDL_QueryGPUFence(g_GPUDevice, g_LightVisFence))
    {
        void* mapped = SDL_MapGPUTransferBuffer(g_GPUDevice, g_LightVisTransfer, false);
        if (mapped)
        {
            MemCopy(g_LightVisiblePrev, mapped, sizeof(u32) * MAX_LIGHT_COUNT);
            SDL_UnmapGPUTransferBuffer(g_GPUDevice, g_LightVisTransfer);
            g_LightVisHasData = true;
        }
        SDL_ReleaseGPUFence(g_GPUDevice, g_LightVisFence);
        g_LightVisFence = NULL;
        g_LightVisPending = false;
    }
    g_LightVisibilityGate = g_LightVisHasData && g_RenderSettings.enableLocalLights &&
                            g_RenderSettings.enableOcclusion && g_RenderSettings.enableLightOcclusionCulling;
}

// early cull against last frame's Hi-Z and the depth prepass of what survived
static void RenderCullDepth(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, mat4x4 hiZViewProj, CullDrawFlags cullFlags,
                            const SDL_GPUColorTargetInfo* colorTarget, const SDL_GPUDepthStencilTargetInfo* depthTarget)
{
    SDL_PushGPUDebugGroup(cmd, "cull_depth");
    g_LateDrawsActive = false;
    CullScene(cmd, planes, hiZViewProj, cullFlags);
    CullExtraScenes(cmd, planes, hiZViewProj, cullFlags, 1u, NULL);

    RenderDepth(cmd, &(DepthPassContext){
        .colorTarget       = colorTarget,
        .depthTarget       = depthTarget,
        .skinnedPipeline   = g_RenderState.skinned.depthPipeline,
        .surfacePipeline   = g_RenderState.surface.depthPipeline,
        .viewProj          = viewProj,
        .cascadeIndex      = 0,
        .flags             = DepthPassFlag_AlphaClip | DepthPassFlag_EnableLOD
    });
    SDL_PopGPUDebugGroup(cmd);
}

// Hi-Z of this frame's early prepass: the late cull tests against it, the next frame's early cull reuses it
// (with this viewProj). Objects drawn late are missing from it, which only makes the next cull less strict.
static void RenderHiZLateCull(SDL_GPUCommandBuffer* cmd, bool enableHiZ, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags cullFlags,
                              const SDL_GPUDepthStencilTargetInfo* depthTarget)
{
    WindowState* winstate = &g_WindowState;
    SDL_PushGPUDebugGroup(cmd, "hiz");
    // the mip chain only feeds occlusion culling, the resolved depth the other passes read is already written
    if (g_RenderSettings.enableOcclusion) DispatchHiZBuildCompute(cmd);
    winstate->hiz_view_proj = viewProj;
    winstate->hiz_valid = true;
    if (enableHiZ)
    {
        SDL_PushGPUDebugGroup(cmd, "late_cull_depth");
        CullDrawFlags lateFlags = (cullFlags & ~CullDrawFlag_OccludedOutput) | CullDrawFlag_EnableHiZ;
        CullSceneLate(cmd, planes, viewProj, lateFlags);
        g_LateDrawsActive = true;
        SDL_GPUColorTargetInfo hiz_depth_load_target = MakeHiZDepthLoadTarget(winstate);
        RenderDepth(cmd, &(DepthPassContext){
            .colorTarget       = &hiz_depth_load_target,
            .depthTarget       = depthTarget,
            .skinnedPipeline   = g_RenderState.skinned.depthPipeline,
            .surfacePipeline   = g_RenderState.surface.depthPipeline,
            .viewProj          = viewProj,
            .cascadeIndex      = 0,
            .flags             = DepthPassFlag_AlphaClip | DepthPassFlag_EnableLOD | DepthPassFlag_Late
        });
        SDL_PopGPUDebugGroup(cmd);
    }
    SDL_PopGPUDebugGroup(cmd);
}

// AO + light clusters and the other passes that run off the prepass depth, before the forward shading
static void RenderScreenSpace(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj, u32 width, u32 height)
{
    SDL_PushGPUDebugGroup(cmd, "screen_space");
    Particles_Update(cmd, viewProj, true);
    DispatchAOCompute(cmd, g_RenderSettings.enableAO, width, height);
    DispatchContactShadowsCompute(cmd, g_RenderSettings.enableContactShadows, viewProj, width, height); // after AO, they share a target
    DispatchSSRCompute(cmd, g_RenderSettings.enableSSR, viewProj, width, height); // reads last frame's tex_scene
    // lights off: every cluster list stays empty
    DispatchBuildLightGridCompute(cmd, width, height, g_RenderSettings.enableLocalLights ? g_RenderState.numLights : 0u);
    SDL_PopGPUDebugGroup(cmd);
}

// Per-light visibility readback (one frame of latency) for shadow assignment.
// The forward light-grid pass fills lightVisibilityBuffer. Only issue when the
// previous readback has been consumed to avoid overwriting an in-flight transfer buffer.
static bool ReadbackLightVisibility(SDL_GPUCommandBuffer* cmd)
{
    if (!g_RenderSettings.enableLocalLights || g_LightVisPending ||
        g_RenderState.numLights == 0u || !g_RenderState.lightVisibilityBuffer)
        return false;
    SDL_PushGPUDebugGroup(cmd, "light_visibility");
    SDL_GPUCopyPass* copyPass = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUBuffer(copyPass,
        &(SDL_GPUBufferRegion){ .buffer = g_RenderState.lightVisibilityBuffer, .offset = 0, .size = sizeof(u32) * MAX_LIGHT_COUNT },
        &(SDL_GPUTransferBufferLocation){ .transfer_buffer = g_LightVisTransfer, .offset = 0 });
    SDL_EndGPUCopyPass(copyPass);
    SDL_PopGPUDebugGroup(cmd);
    return true;
}

// outlines, gizmos and the text demo on top of the anti aliased image, returns the finished frame
static SDL_GPUTexture* RenderOverlays(SDL_GPUCommandBuffer* cmd, bool scene, mat4x4 viewProj, u32 width, u32 height,
                                      const SDL_GPUDepthStencilTargetInfo* depthTarget)
{
    WindowState* winstate = &g_WindowState;
    SDL_PushGPUDebugGroup(cmd, "overlays");
    SDL_GPUTexture* finalTexture = DispatchMLAACompute(cmd, width, height) ? winstate->tex_mlaa_output : winstate->tex_post;
    SDL_GPUColorTargetInfo target = MakeLoadedTextureTarget(finalTexture);
    if (scene)
        RenderOutline(cmd, &target, depthTarget, viewProj);
    RenderGizmo(cmd, &target, viewProj);
    RenderSlugDemo(cmd, &target, depthTarget, viewProj);
    SDL_PopGPUDebugGroup(cmd);
    return finalTexture;
}

// one frame of nothing but a title and a progress bar, for the steps of the startup that block the main loop
void Renderer_LoadingScreen(const char* status, f32 progress)
{
    SDL_PumpEvents(); // the window is not reported as hung and gets painted
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!cmd) { AX_WARN("loading screen: %s", SDL_GetError()); return; }
    SDL_GPUTexture* target = NULL;
    Uint32 width = 0u, height = 0u;
#ifdef IS_WEB
    target = WebBackbuffer(&width, &height);
#else
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g_SDLWindow, &target, &width, &height)) target = NULL;
#endif
    if (!target || !width || !height) { SDL_CancelGPUCommandBuffer(cmd); return; }

    // the ui lays out in units of the swapchain size divided by the display scale. laid out in pixels, on a scaled
    // display the screen was drawn larger than the window and jumped once the frames started
    g_WindowState.prev_width = width;
    g_WindowState.prev_height = height;
    UIBeginFrame();
    f32 uiWidth = UIScreenW(), uiHeight = UIScreenH();
    f32 scale = Clampf32(Minf32(uiWidth / 1280.0f, uiHeight / 720.0f), 0.6f, 1.75f);
    CLAY(CLAY_ID("StartupLoading"), {
        .layout = { .sizing = { CLAY_SIZING_FIXED(uiWidth), CLAY_SIZING_FIXED(uiHeight) }, .childGap = (u16)(14.0f * scale),
                    .childAlignment = { CLAY_ALIGN_X_CENTER, CLAY_ALIGN_Y_CENTER }, .layoutDirection = CLAY_TOP_TO_BOTTOM },
        .floating = { .attachTo = CLAY_ATTACH_TO_ROOT }
    }) {
        CLAY_TEXT(UIStr(status), CLAY_TEXT_CONFIG({ .fontSize = (u16)(22.0f * scale), .textColor = { 232, 224, 210, 255 } }));
        CLAY_AUTO_ID({ .layout = { .sizing = { CLAY_SIZING_FIXED(360.0f * scale), CLAY_SIZING_FIXED(8.0f * scale) } },
                       .backgroundColor = { 56, 50, 44, 255 } }) {
            CLAY_AUTO_ID({ .layout = { .sizing = { CLAY_SIZING_FIXED(360.0f * scale * Saturatef32(progress)), CLAY_SIZING_GROW(0) } },
                           .backgroundColor = { 214, 180, 122, 255 } }) {}
        }
    }
    SDL_GPUColorTargetInfo info = { .texture = target, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE,
                                    .clear_color = { 0.07f, 0.06f, 0.05f, 1.0f } };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &info, 1, NULL));
    info.load_op = SDL_GPU_LOADOP_LOAD;
    GPUBeginUploads();
    UIEndFrame(cmd, &info);
    GPUEndUploads(); // before cmd, which reads them
#ifdef IS_WEB
    WebAcquireAndPresent(cmd, target, width, height);
#endif
    SDL_SubmitGPUCommandBuffer(cmd);
}

void Render(void)
{
    g_RenderFrameIndex++;
    UpdateWeatherManager(GetDeltaTime());
    ReleaseQueuedResizeTextures(false);
    WindowState* winstate = &g_WindowState;
    ApplyRuntimeGraphicsSettings(winstate);

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!cmd) {
        AX_WARN("Failed to acquire command buffer :%s", SDL_GetError());
        Quit(2);
    }

    static int swapchainLogged = 0;
    SDL_GPUTexture* swapchainTexture;
    Uint32 screenW, screenH;
    // blocks while all frames in flight are queued, this is where vsync paces the loop
    ProfilerBegin(CpuZone_SwapchainWait);
#ifdef IS_WEB
    // the frame records into a backbuffer, WebAcquireAndPresent takes the canvas texture right before
    // submit: a transfer map in between yields to the browser, which expires the acquired canvas texture
    swapchainTexture = WebBackbuffer(&screenW, &screenH);
#else
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g_SDLWindow, &swapchainTexture, &screenW, &screenH)) {
        if (swapchainLogged++ < 4) AX_WARN("Failed to acquire swapchain texture: %s", SDL_GetError());
        SDL_CancelGPUCommandBuffer(cmd);
        return;
    }
#endif

    if (swapchainTexture == NULL || screenW == 0u || screenH == 0u) {
        if (swapchainLogged++ < 4) AX_WARN("Swapchain texture unavailable");
        SDL_CancelGPUCommandBuffer(cmd);
        return;
    }

    ProfilerEnd(CpuZone_SwapchainWait);

    // the camera projection and picking work in scene view coordinates while one is open
    u32 viewW = screenW, viewH = screenH;
    bool sceneViewActive = GetSceneViewSize(&viewW, &viewH);
    u32 renderW, renderH;
    GetRenderResolution(screenW, screenH, &renderW, &renderH);
    if (winstate->prev_width != screenW || winstate->prev_height != screenH ||
        winstate->render_width != renderW || winstate->render_height != renderH)
    {
        ResizeWindowFrameTextures(winstate, viewW, viewH);
        renderW = winstate->render_width;
        renderH = winstate->render_height;
        swapchainLogged = 0;
    }
    winstate->prev_width = screenW;
    winstate->prev_height = screenH;
    SDL_GPUColorTargetInfo        color_target      = MakeMainColorTarget(winstate);
    SDL_GPUColorTargetInfo        color_load_target = MakeLoadedSceneColorTarget(winstate);
    SDL_GPUDepthStencilTargetInfo depth_target      = MakeDepthTarget(winstate->tex_depth, SDL_GPU_LOADOP_CLEAR);
    depth_target.clear_depth = 0.0f; // reversed-Z camera depth: far plane = 0
    SDL_GPUDepthStencilTargetInfo main_depth_target = MakeDepthTarget(winstate->tex_depth, SDL_GPU_LOADOP_LOAD);
    SDL_GPUDepthStencilTargetInfo forward_depth_target = MakeForwardDepthTarget(winstate);
    SDL_GPUColorTargetInfo        hiz_depth_target  = MakeHiZDepthTarget(winstate);
    // a gpu capture submits the passes in pieces, so they cannot share the swapchain command buffer
    SDL_GPUCommandBuffer* passCmd = cmd;
    if (ProfilerGpuCapturing())
    {
        SDL_GPUCommandBuffer* captureCmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
        if (captureCmd) passCmd = captureCmd;
    }
    ProfilerBegin(CpuZone_RenderUpload);
    GPUBeginUploads();
    UploadTerrainChunkDraws();
    UploadDirtyGeometry(passCmd);
    
    mat4x4 viewProj = M44Multiply(g_Camera.view, g_Camera.projection);
    bool enableHiZ  = g_RenderSettings.enableOcclusion && winstate->hiz_valid;
    mat4x4 hiZViewProj = enableHiZ ? winstate->hiz_view_proj : viewProj;
    FrustumPlanes cameraFrustum = CreateFrustumPlanesRevZ(viewProj);
    g_Camera.frustumPlanes = cameraFrustum;
    bool submitLightVisReadback = false;
    u32 tonemapTilesX = 0u;
    bool tonemapTileHeat = false;
    Scene* scene = GetActiveScene();
    if (scene)
    {
        UploadSceneData(scene);
        PollLightVisibility();

        UpdateLightShadows();
        UploadLightBuffer();
        ProfilerEnd(CpuZone_RenderUpload);
        ProfilerBegin(CpuZone_RenderRecord);
        // AnimationSystem_FlushInstances(&scene->animSystem);
        // GatherSkinnedAnimationVisibility(passCmd, &scene->skinnedSet, &scene->skinnedBuffers,
        //                                  cameraFrustum, hiZViewProj, enableHiZ, &pointShadows, &spotShadows);
        // DispatchAnimationCompute(passCmd, &scene->skinnedSet, &scene->skinnedBuffers, &scene->animSystem);
        

        RenderShadows(passCmd);
        ProfilerGpuSplit(&passCmd, GpuZone_LocalShadows);
        ShadowCascadeData shadowCascades = CascadedShadowmaps(passCmd);
        ProfilerGpuSplit(&passCmd, GpuZone_CascadeShadows);
        // the forward ambient (and the probe captures) read this frame's sky
#ifndef IS_MOBILE
        if (SkyLightingActive())
        {
            DispatchSkyEnvironmentCompute(passCmd);
            ProfilerGpuSplit(&passCmd, GpuZone_Sky);
        // one face of an out of date probe, before the main cull: it reuses the scene's draw buffers
            ProfilerBegin(CpuZone_Probes);
            RenderReflectionProbeCaptures(&passCmd, shadowCascades);
            ProfilerEnd(CpuZone_Probes);
        }
#endif
        TerrainMap_Render(); // same place as the probes, the main cull rewrites the draw buffers after it
        // Only enable the Hi-Z occlusion test when the Hi-Z pair is valid: hiZViewProj is the
        // matrix the depth pyramid was rendered with (last frame). With occlusion off, hiZViewProj
        // falls back to the *current* viewProj, which would not match last frame's depth texture and
        // would produce flicker, so the flag must be gated on enableHiZ rather than hardcoded on.
        CullDrawFlags cullFlags = CullDrawFlag_None;
        // two phase occlusion: the early cull also lists what last frame's Hi-Z hid, the late cull below re-tests it
        if (enableHiZ) cullFlags |= CullDrawFlag_EnableHiZ | CullDrawFlag_OccludedOutput;
        RenderCullDepth(passCmd, cameraFrustum, viewProj, hiZViewProj, cullFlags, &hiz_depth_target, &depth_target);
        ProfilerGpuSplit(&passCmd, GpuZone_CullDepth);

        RenderHiZLateCull(passCmd, enableHiZ, cameraFrustum, viewProj, cullFlags, &main_depth_target);
        ProfilerGpuSplit(&passCmd, GpuZone_HiZ);

        // Clustered forward: AO + light clusters run off the prepass depth, then a single
        // forward opaque pass shades everything into tex_color. The fog reads the same clusters.
        tonemapTilesX = g_RenderSettings.enableLocalLights ? 1u : 0u; // the tonemap heat debug only checks for non zero
        tonemapTileHeat = g_RenderSettings.enableLocalLights;
        DispatchReconstructNormalCompute(passCmd, viewProj, renderW, renderH);
        ProfilerGpuSplit(&passCmd, GpuZone_Normals);
        RenderScreenSpace(passCmd, viewProj, renderW, renderH);
        ProfilerGpuSplit(&passCmd, GpuZone_ScreenSpace);
        RenderSceneForward(&passCmd, &(ScenePassContext){
            .colorTargets    = &color_target,
            .numColorTargets = 1u,
            .depthTarget     = &forward_depth_target,
            .shadowCascades  = shadowCascades,
            .viewProj        = viewProj
        }, renderW, renderH, 0u, 0u); // the forward shaders find their light cluster from uv and view depth
        ProfilerGpuSplit(&passCmd, GpuZone_Particles);
        SDL_GPUColorTargetInfo grass_depth_target = MakeHiZDepthLoadTarget(winstate);
        tRenderGrassDepth(passCmd, &grass_depth_target, &main_depth_target);
        submitLightVisReadback = ReadbackLightVisibility(passCmd);
    }

    if (!scene) Particles_Update(passCmd, viewProj, false);
    SDL_PushGPUDebugGroup(passCmd, "postfx");
#if CULL_DEBUG_AABBS
    RenderLines(passCmd, &color_load_target, &main_depth_target, viewProj);
#endif
    // froxel fog needs this frame's shadow maps and light buffer, both only exist with a scene
    bool volumetricFog = scene && DispatchVolumetricFogCompute(passCmd, viewProj);
    if (!scene) g_WindowState.froxel_history_valid = false;
    ProfilerGpuSplit(&passCmd, GpuZone_Fog);
    DispatchSkyCompositeCompute(passCmd, renderW, renderH); // before bloom and auto exposure so both see the sky
    Particles_RenderCover(passCmd, renderW, renderH); // for the tonemap
    // tex_scene now holds this frame, next frame's reflections reproject into it
    winstate->ssr_prev_view_proj = viewProj;
    winstate->ssr_history_valid  = true;
    ProfilerGpuSplit(&passCmd, GpuZone_Sky);
    DispatchAutoExposureAdaptCompute(passCmd, renderW, renderH);       // exposure from last frame's luminance, this frame's dof focus
    DispatchPostSPDCompute(passCmd, renderW, renderH);                 // one scene read: bloom mips, luminance sums, dof half res
    DispatchBloomUpsampleCompute(passCmd);
    DispatchDOFCompute(passCmd);                                       // after the upsample, the far layer reuses a bloom mip
    ProfilerGpuSplit(&passCmd, GpuZone_PostSPD);
    // the froxel fog already has shadowed sun shafts, the screen space god rays are its fallback
    bool godRays = !volumetricFog && DispatchGodRaysCompute(passCmd, viewProj);
    DispatchTonemapCompute(passCmd, renderW, renderH, viewProj, tonemapTilesX, tonemapTileHeat, godRays, volumetricFog);
    SDL_PopGPUDebugGroup(passCmd);
    ProfilerGpuSplit(&passCmd, GpuZone_PostFX);
    SDL_GPUTexture* finalTexture = RenderOverlays(passCmd, scene != NULL, viewProj, renderW, renderH, &main_depth_target);
    g_RenderFinalTexture = finalTexture;
    if (passCmd != cmd)
    {
        GPUFlushUploads();
        u64 gpuBegin = ProfilerGpuBegin();
        SDL_SubmitGPUCommandBuffer(passCmd);
        ProfilerGpuEnd(GpuZone_Overlays, gpuBegin);
    }

    if (sceneViewActive)
    {
        // the scene view window shows the texture, only clear the swapchain for the ui
        SDL_GPUColorTargetInfo clear_target;
        SDL_zero(clear_target);
        clear_target.load_op = SDL_GPU_LOADOP_CLEAR;
        clear_target.store_op = SDL_GPU_STOREOP_STORE;
        clear_target.clear_color = (SDL_FColor){ 0.07f, 0.07f, 0.08f, 1.0f };
        clear_target.texture = swapchainTexture;
        SDL_GPURenderPass* clearPass = SDL_BeginGPURenderPass(cmd, &clear_target, 1, NULL);
        SDL_EndGPURenderPass(clearPass);
    }
    else
    {
        // the scene upscales to the swapchain, the ui draws on top at native resolution
        SDL_GPUBlitInfo blit_info;
        SDL_zero(blit_info);
        blit_info.source.texture = finalTexture;
        blit_info.source.w = renderW;
        blit_info.source.h = renderH;
        blit_info.destination.texture = swapchainTexture;
        blit_info.destination.w = screenW;
        blit_info.destination.h = screenH;
        blit_info.load_op = SDL_GPU_LOADOP_DONT_CARE;
        blit_info.filter = SDL_GPU_FILTER_LINEAR;
        SDL_BlitGPUTexture(cmd, &blit_info);
    }

    SDL_GPUColorTargetInfo ui_target = MakeLoadedTextureTarget(swapchainTexture);
    UIEndFrame(cmd, &ui_target);
    GPUEndUploads(); // before cmd, which reads them
#ifdef IS_WEB
    WebAcquireAndPresent(cmd, swapchainTexture, screenW, screenH);
#endif

    ProfilerEnd(CpuZone_RenderRecord);

    ProfilerBegin(CpuZone_RenderSubmit);
    u64 blitBegin = ProfilerGpuBegin();
    if (submitLightVisReadback) {
        // Acquire a fence so next frame can tell when the visibility download has
        // landed before mapping the transfer buffer.
        g_LightVisFence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        g_LightVisPending = (g_LightVisFence != NULL);
    }
    else {
        SDL_SubmitGPUCommandBuffer(cmd);
    }
    ProfilerGpuEnd(GpuZone_BlitUI, blitBegin);
    ProfilerEnd(CpuZone_RenderSubmit);
}

void RendererInit(void)
{
    g_RenderSettings = RenderSettingsDefaults();
    InitRenderPipelines();
    SlugInitDemo();
}

void DestroyDrawBuffers(DrawBuffers* draw)
{
    if (draw->sparseIndices)   SDL_ReleaseGPUBuffer(g_GPUDevice, draw->sparseIndices);
    if (draw->args)            SDL_ReleaseGPUBuffer(g_GPUDevice, draw->args);
    if (draw->occludedList)    SDL_ReleaseGPUBuffer(g_GPUDevice, draw->occludedList);
    if (draw->occludedDispatch) SDL_ReleaseGPUBuffer(g_GPUDevice, draw->occludedDispatch);
}

void DestroyRenderSetBuffers(RenderSetBuffers* buffers)
{
    DestroyDrawBuffers(&buffers->draw);
    DestroyDrawBuffers(&buffers->drawLate);
    if (buffers->entity)               SDL_ReleaseGPUBuffer(g_GPUDevice, buffers->entity);
    if (buffers->primitiveGroup)       SDL_ReleaseGPUBuffer(g_GPUDevice, buffers->primitiveGroup);
    if (buffers->primitiveGroupLOD)    SDL_ReleaseGPUBuffer(g_GPUDevice, buffers->primitiveGroupLOD);
    if (buffers->visibleCount)         SDL_ReleaseGPUBuffer(g_GPUDevice, buffers->visibleCount);
    if (buffers->dispatchArgs)         SDL_ReleaseGPUBuffer(g_GPUDevice, buffers->dispatchArgs);
}

void DestroyPipeline(void)
{
    ReleaseQueuedResizeTextures(true);
    if (g_RenderState.skinned.vertexBuffer)     SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.skinned.vertexBuffer);
    if (g_RenderState.surface.vertexBuffer)     SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.surface.vertexBuffer);
    if (g_RenderState.indexBuffer)              SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.indexBuffer);
    if (g_RenderState.lineBuffer)               SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.lineBuffer);
    if (g_RenderState.lineDrawArgsBuffer)       SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.lineDrawArgsBuffer);
    if (g_RenderState.terrainVertexBuffer)      SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.terrainVertexBuffer);
    if (g_RenderState.terrainIndexBuffer)       SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.terrainIndexBuffer);
    if (g_RenderState.terrainDrawArgsBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.terrainDrawArgsBuffer);
    if (g_RenderState.terrainShadowArgsBuffer)  SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.terrainShadowArgsBuffer);
    if (g_RenderState.terrainChunkLocationBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.terrainChunkLocationBuffer);
    if (g_RenderState.lightBuffer)                SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.lightBuffer);
    if (g_RenderState.lightVisibilityBuffer)      SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.lightVisibilityBuffer);
    for (u32 i = 0; i < 2u; i++)
        if (g_RenderState.cullDummyBuffers[i]) SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.cullDummyBuffers[i]);
    if (g_RenderState.lightGridBuffer)            SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.lightGridBuffer);
    if (g_RenderState.lightIndexBuffer)           SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.lightIndexBuffer);
    if (g_RenderState.exposureBuffer)             SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.exposureBuffer);
    if (g_LightVisFence)                        SDL_ReleaseGPUFence(g_GPUDevice, g_LightVisFence);
    if (g_LightVisTransfer)                     SDL_ReleaseGPUTransferBuffer(g_GPUDevice, g_LightVisTransfer);
    Particles_DestroyBuffers();
    if (g_RenderState.uiShapeBuffer)            SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.uiShapeBuffer);
    if (g_RenderState.uiShapeDrawArgsBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, g_RenderState.uiShapeDrawArgsBuffer);
    if (g_RenderState.sampler)                  SDL_ReleaseGPUSampler(g_GPUDevice, g_RenderState.sampler);
    if (g_RenderState.hiZSampler)               SDL_ReleaseGPUSampler(g_GPUDevice, g_RenderState.hiZSampler);
    if (g_RenderState.linearClampSampler)       SDL_ReleaseGPUSampler(g_GPUDevice, g_RenderState.linearClampSampler);
    if (g_RenderState.linearMipClampSampler)    SDL_ReleaseGPUSampler(g_GPUDevice, g_RenderState.linearMipClampSampler);
    if (g_RenderState.skyEnvSampler)            SDL_ReleaseGPUSampler(g_GPUDevice, g_RenderState.skyEnvSampler);
    if (g_RenderState.shadowSampler)            SDL_ReleaseGPUSampler(g_GPUDevice, g_RenderState.shadowSampler);
    if (GetActiveScene()) Scene_Destroy(GetActiveScene());
    TextureSystem_DestroyDevice();
    UIDestroy();
    SlugDestroyDemo();
    DestroyRenderPipelines();
    SDL_zero(g_RenderState);
    for (u32 kind = 0; kind < GeometryBuffer_Count; kind++)
        g_NumGeometryDirty[kind] = 0;
    g_GPUDevice = NULL;
}

void Quit(s32 rc)
{
    tDestroy();
    DestroyPipeline();
    GraphicsDestroy();
    PlatformExit(rc);
}
