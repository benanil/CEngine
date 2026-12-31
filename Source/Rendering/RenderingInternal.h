#ifndef CP_RENDERING_INTERNAL
#define CP_RENDERING_INTERNAL

#include "Include/Rendering.h"
#include "Include/Graphics.h"
#include "Include/Platform.h"
#include "Include/Camera.h"
#include "Include/RenderSet.h"
#include "Include/Scene.h"
#include "WeatherManager.h"

typedef struct ShadowCascadeData_
{
    mat4x4 lightViewProj[SHADOW_MATRIX_COUNT]; // the cascades, then the distant map (zero when off)
    float  splitDistances[SHADOW_CASCADE_COUNT];
} ShadowCascadeData;

typedef struct ShadowData_
{
    mat4x4 lightViewProj[POINT_SHADOW_LAYER_COUNT];
    u32 lightIndices[POINT_SHADOW_MAX_LIGHTS];
    u32 count;
} ShadowData;

typedef enum DepthPassFlags_
{
    DepthPassFlag_None             = 0,
    DepthPassFlag_ShadowCascades   = 1u << 0,
    DepthPassFlag_PointShadowSides = 1u << 1,
    DepthPassFlag_SpotShadowSides  = 1u << 2,
    DepthPassFlag_AlphaClip        = 1u << 3,
    DepthPassFlag_EnableLOD        = 1u << 4,
    DepthPassFlag_Late             = 1u << 5, // two phase occlusion: draw the late (disoccluded) draw buffers
    DepthPassFlag_AnyShadow        = DepthPassFlag_ShadowCascades | DepthPassFlag_PointShadowSides | DepthPassFlag_SpotShadowSides,
} DepthPassFlags;

typedef struct DepthPassContext_
{
    const SDL_GPUColorTargetInfo* colorTarget;
    const SDL_GPUDepthStencilTargetInfo* depthTarget;
    const SDL_GPUViewport* viewport;
    const SDL_Rect* scissor;
    SDL_GPUGraphicsPipeline* skinnedPipeline;
    SDL_GPUGraphicsPipeline* surfacePipeline;
    mat4x4 viewProj;
    SDL_GPUBuffer* shadowMatrixBuffer;
    u32 cascadeIndex;
    DepthPassFlags flags;
} DepthPassContext;

typedef enum CullDrawFlags_
{
    CullDrawFlag_None                = 0u,
    CullDrawFlag_EnableHiZ           = 1u << 0u,
    CullDrawFlag_VisibilityOutput    = 1u << 1u,
    CullDrawFlag_ResetVisibility     = 1u << 2u,
    CullDrawFlag_CullSphere          = 1u << 3u,
    CullDrawFlag_Shadow              = 1u << 4u,
    // writes to transparent buffers in gpu
    CullDrawFlag_Transparent         = 1u << 5u,
    // will not draw transparent objects
    CullDrawFlag_ExcludeTransparent  = 1u << 6u, // not used in gpu
    CullDrawFlag_OccludedOutput      = 1u << 7u  // two phase occlusion: early cull lists the Hi-Z rejected entities
} CullDrawFlags;

typedef struct ScenePassContext_
{
    SDL_GPUColorTargetInfo* colorTargets;
    u32 numColorTargets;
    SDL_GPUDepthStencilTargetInfo* depthTarget;
    ShadowCascadeData shadowCascades;
    Scene* scene;
    mat4x4 viewProj;
} ScenePassContext;

extern Scene* g_ExtraScenes[MAX_EXTRA_SCENES]; // RendererAddExtraScene
extern u32    g_NumExtraScenes;

extern LightGPU       g_RenderLights[MAX_LIGHT_COUNT];
extern ShadowData pointShadows;
extern ShadowData spotShadows;

// Per-light visibility read back from the previous frame's light cull
// (1 = light passed frustum + occlusion culling). When g_LightVisibilityGate is
// true, shadow slot assignment skips lights whose entry is 0 so occluded lights
// don't render shadow maps. One frame of latency by design (no GPU stall).
extern u32  g_LightVisiblePrev[MAX_LIGHT_COUNT];
extern bool g_LightVisibilityGate;

typedef enum ComputePipeline_
{
    Compute_Anim,
    Compute_CullDrawArgs,
    Compute_BuildLightGrid,
    Compute_ReconstructNormal,
    Compute_HiZBuild,
    Compute_HiZDownscaleSPD,
    Compute_Tonemap,
    Compute_PostSPD,
    Compute_DOFGather,
    Compute_BloomUpsample,
    Compute_SkyComposite,
    Compute_SkyPanorama,
    Compute_GodRay,
    Compute_FroxelInject,
    Compute_FroxelIntegrate,
    Compute_AutoExposureAdapt,
    Compute_HBAO,
    Compute_HBAOBlur,
    Compute_GTAOPrefilter,
    Compute_GTAOMain,
    Compute_GTAODenoise,
    Compute_ContactShadows,
    Compute_SSR,
    Compute_SkyEnvironment,
    Compute_SkyIrradiance,
    Compute_ReflectionProbeFilter,
    Compute_EnvironmentPrefilter,
    Compute_MLAAEdgeMask,
    Compute_MLAALineLength,
    Compute_MLAABlend,
    Compute_Count
} ComputePipeline;

// the graphics pipelines that are not part of g_RenderState
typedef enum GraphicsPipeline_
{
    Pipeline_Outline,
    Pipeline_GizmoLine,
    Pipeline_TerrainTriangle,
    Pipeline_TerrainTriangleWire, // NULL when line fill is unsupported
    Pipeline_TerrainTriangleDepth,
    Pipeline_TerrainTriangleShadow,
    Pipeline_TerrainMap, // world map tiles, TerrainMap.c
    Pipeline_Count
} GraphicsPipeline;

extern SDL_GPUComputePipeline*  g_Compute[Compute_Count];
extern SDL_GPUGraphicsPipeline* g_Pipelines[Pipeline_Count];
extern LineVertex g_GizmoVertices[MAX_GIZMO_VERTICES];
extern u32        g_NumGizmoVertices;
extern u32        g_NumTerrainShadowDraws; // visible + off screen shadow casters
extern f32        g_TerrainBrushPosRadius[4];

extern OutlineTarget g_OutlineTargets[MAX_OUTLINE_TARGETS];
extern u32           g_NumOutlineTargets;

void InitRenderPipelines(void);
void DestroyRenderPipelines(void);

ShadowCascadeData GetShadowCascades(void);
// per vertex lighting of grass and particles, vertex uniform slot 1. matches Shaders/VertexLighting.hlsl
#define VERTEX_LIGHT_COUNT 16u
typedef struct VertexLighting_
{
    f32 sunDirection[4];
    f32 sunColor[4];
    f32 skyLight[4]; // x sky diffuse scale
    f32 ambientFill[4]; // rgb flat fill, w 1 = sky lighting (VertexLighting.hlsl uAmbientFill)
    u32 lightCount[4];
    u32 lightIndices[VERTEX_LIGHT_COUNT];
} VertexLighting;
// sun or moon plus the local lights closest to the camera
void GetVertexLighting(VertexLighting* out);
// sky image based lighting is on: the setting, never on mobile builds (the shaders compile it out)
bool SkyLightingActive(void);
// uAmbientFill of the forward and vertex shaders. flatColor * the day ambient is the whole diffuse ambient
// while sky lighting is off (the look before it), the night fill comes on top. boost scales both
void GetAmbientFill(f32 out[4], const f32 flatColor[3], f32 boost);
void DispatchCullDrawArgsCompute(SDL_GPUCommandBuffer* cmd, RenderSet* renderSet,
                                 RenderSetBuffers* buffers,
                                 DrawBuffers*      drawBuffers,
                                 FrustumPlanes     frustumPlanes,
                                 mat4x4            viewProj,
                                 CullDrawFlags     flags,
                                 u32               instanceMultiplier,
                                 const f32         cullSphere[4]);

// two phase occlusion, second half: re-tests the entities the early cull of earlyDraw rejected by the Hi-Z
// (CullDrawFlag_OccludedOutput) against the current Hi-Z, the visible ones go to lateDraw
void DispatchCullDrawArgsLate(SDL_GPUCommandBuffer* cmd, RenderSet* renderSet,
                              RenderSetBuffers* buffers,
                              DrawBuffers*      earlyDraw,
                              DrawBuffers*      lateDraw,
                              FrustumPlanes     frustumPlanes,
                              mat4x4            viewProj,
                              CullDrawFlags     flags);

// true while this frame's camera passes also draw the late draw buffers (set in Render)
extern bool g_LateDrawsActive;

void DispatchHiZBuildCompute(SDL_GPUCommandBuffer* cmd);
void DispatchAOCompute(SDL_GPUCommandBuffer* cmd, bool enabled, u32 width, u32 height);
void DispatchContactShadowsCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height);
// half res reflections into tex_ssr from last frame's tex_scene. run after the normal reconstruct, before the forward pass
void DispatchSSRCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height);
// sky image based lighting: g_RenderState.skyEnvironment (+ blur mips) and skyIrradiance from this frame's sky.
// run before the forward pass, which reads both for the ambient
void DispatchSkyEnvironmentCompute(SDL_GPUCommandBuffer* cmd);
// GGX prefilter (Hammersley importance samples) of g_RenderState.envFilterSource into every mip of
// environment's layer, and its cosine convolution into irradiance's layer. the sky and the probes
// write their unfiltered equirect + box mips into envFilterSource first.
void FilterEnvironment(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* environment, SDL_GPUTexture* irradiance, u32 layer);

// ReflectionProbes.c. true while a probe face renders: the forward pass binds neutral screen space
// textures, flags the shaders (no light clusters, SSR or probes) and skips grass and particles
extern bool g_ReflectionProbeCapture;
// the forward shaders' probe_params uniform (b1, space3)
typedef struct ReflectionProbeUniform_
{
    f32 count[4]; // x layers in use, y first terrain probe, z and w camera distance where the terrain probes fade to the sky
    f32 fade[MAX_REFLECTION_PROBES]; // float4[4] in the shaders. 0 while the layer holds no finished capture
    ReflectionProbeGPU probes[MAX_REFLECTION_PROBES]; // index = texture layer
} ReflectionProbeUniform;
void GetReflectionProbeUniform(ReflectionProbeUniform* out);
// WeatherManager.c, wet_params of Wetness.hlsl (b2 of the forward shaders, b1 of the terrain)
typedef struct WetUniform_
{
    f32 wet[4];                        // x how wet, y and z the middle of the grid
    f32 cover[WET_CELLS * WET_CELLS];  // height below which a cell is under cover
} WetUniform;
// dry in a probe or map capture, those are kept longer than the rain lasts
const WetUniform* GetWetUniform(void);
// TerrainMap.c. true while a world map tile renders (g_ReflectionProbeCapture is set too): no shadow maps or skinned
// objects, a fixed noon sun and flat ambient so tiles look the same at any time of day, everything in lod 0
extern bool g_MapCapture;
// draws the requested tile, after the shadow maps and before the main camera's cull
void TerrainMap_Render(void);
void TerrainMap_RenderGrass(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass); // inside its forward pass
extern TerrainChunkDraw g_TerrainChunkDraws[];
extern u32              g_NumTerrainChunkDraws;
extern u32              g_NumTerrainCascadeDraws[SHADOW_MATRIX_COUNT];
// renders one cube face of the next out of date probe, after the shadow maps and the sky environment
// and before the main camera's cull (it reuses the draw buffers)
void RenderReflectionProbeCaptures(SDL_GPUCommandBuffer** cmdInOut, ShadowCascadeData shadowCascades);
void ReflectionProbes_CreateDevice(void);
void ReflectionProbes_DestroyDevice(void);
void DispatchReconstructNormalCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj, u32 width, u32 height);
void DispatchBuildLightGridCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, u32 numLights);
// updates g_RenderState.exposureBuffer: exposure from last frame's PostSPD luminance sums, dof focus and CoC
// scale/bias for this frame. run after the Hi-Z depth is built and before DispatchPostSPDCompute
void DispatchAutoExposureAdaptCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height);
// one SPD pass over tex_scene: bloom downsample chain, luminance sums, dof half res prefilter
void DispatchPostSPDCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height);
void DispatchBloomUpsampleCompute(SDL_GPUCommandBuffer* cmd);
// dof half res gather into the far layer (see tex_dof_far) / tex_dof_near (tile maxima come from PostSPD), composited by the tonemap
void DispatchDOFCompute(SDL_GPUCommandBuffer* cmd);
// shades the sky and particle coverage into tex_scene, run before bloom and auto exposure
void DispatchSkyCompositeCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height);
// half res god ray march into tex_hbao (the AO scratch, free by then), false when skipped (the tonemap then adds nothing)
bool DispatchGodRaysCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj);
// froxel volumetric fog: inject (density, shadowed sun and local light scattering, temporal blend) then integrate.
// run after the shadows and the light buffer are up to date. false when skipped, the tonemap then uses the analytic fog
bool DispatchVolumetricFogCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj);
void DispatchTonemapCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, mat4x4 viewProj, u32 tilesX, bool tileHeatEnabled, bool godRaysReady, bool volumetricReady);
bool DispatchMLAACompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height); // false: off, keep tex_post
void DispatchAnimationCompute(SDL_GPUCommandBuffer* cmd, RenderSet* renderSet, RenderSetBuffers* buffers, AnimationSystem* anims);

// compute particles, implemented in Particles.c. public emit api is Include/Particles.h
void Particles_CreatePipelines(void);
void Particles_DestroyPipelines(void);
void Particles_DestroyBuffers(void);
// spawn queued emits, integrate and compact the live list. call before the forward pass.
// useDepth: collide against tex_hiz_depth and tex_hbao_normal, so run it after the prepass and the normal reconstruct
void Particles_Update(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj, bool useDepth);
// draws inside the forward pass, after the opaque and transparent geometry
void Particles_Render(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass);
// outside a pass, before the tonemap: where glowing particles cover the screen, half size
void Particles_RenderCover(SDL_GPUCommandBuffer* cmd, u32 width, u32 height);
SDL_GPUTexture* Particles_CoverTexture(void);

f32 GetSkyOpenness(void); // 1 in the open, lower with the camera under the ground (WeatherManager.c)
void RenderDepth(SDL_GPUCommandBuffer* cmd, const DepthPassContext* ctx);

void RenderSceneForward(SDL_GPUCommandBuffer** cmdInOut, const ScenePassContext* ctx, u32 width, u32 height, u32 tilesX, u32 tileSize);
void RenderShadows(SDL_GPUCommandBuffer* cmd);
void RenderLines(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj);
void RenderOutline(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, const SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj);
void RenderGizmo(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, mat4x4 viewProj);
void RenderTerrain(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, mat4x4 viewProj,
                   u32 width, u32 height, u32 tilesX, u32 tileSize);
void RenderTerrainTrianglesDepth(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* pipeline,
                                 mat4x4 viewProj, SDL_GPUBuffer* drawArgs, u32 drawArgsOffset, u32 drawCount);

SDL_GPUDepthStencilTargetInfo MakeDepthTarget(SDL_GPUTexture* texture, SDL_GPULoadOp loadOp);
void UploadShadowCascadeBuffer(const ShadowCascadeData* cascades);
// the draw list of RendererSetTerrainChunkDraws for the passes recorded after this. Render calls it once a frame
void UploadTerrainChunkDraws(void);
void RendererCullTerrainShadowDraws(const mat4x4 cascadeViewProj[SHADOW_MATRIX_COUNT], const bool updateCascades[SHADOW_MATRIX_COUNT]);
void UpdateLightShadows(void);
void CullScene(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags);
// the surface sets of the extra scenes, CullScene leaves them out. cullSphere may be NULL
void CullExtraScenes(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags,
                     u32 instanceMultiplier, const f32 cullSphere[4]);

#endif
