#ifndef CP_RENDERING_INTERNAL
#define CP_RENDERING_INTERNAL

#include "Include/Rendering.h"
#include "Include/Graphics.h"
#include "Include/Platform.h"
#include "Include/Camera.h"
#include "Include/RenderSet.h"
#include "Include/Scene.h"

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
    SDL_GPUColorTargetInfo* colorTarget;
    SDL_GPUDepthStencilTargetInfo* depthTarget;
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

extern WindowState    g_WindowState;
extern RenderState    g_RenderState;
extern SDL_GPUDevice* g_GPUDevice;
extern SDL_Window*    g_SDLWindow;
extern Camera         g_Camera;
extern Graphics       gGFX;
extern LightGPU       g_RenderLights[MAX_LIGHT_COUNT];
extern ShadowData pointShadows;
extern ShadowData spotShadows;

// Per-light visibility read back from the previous frame's light cull
// (1 = light passed frustum + occlusion culling). When g_LightVisibilityGate is
// true, shadow slot assignment skips lights whose entry is 0 so occluded lights
// don't render shadow maps. One frame of latency by design (no GPU stall).
extern u32  g_LightVisiblePrev[MAX_LIGHT_COUNT];
extern bool g_LightVisibilityGate;

extern SDL_GPUComputePipeline* g_AnimComputePipeline;
extern SDL_GPUComputePipeline* g_CullDrawArgsComputePipeline;
extern SDL_GPUComputePipeline* g_BuildLightGridComputePipeline;
extern SDL_GPUComputePipeline* g_ReconstructNormalComputePipeline;
extern SDL_GPUComputePipeline* g_TonemapComputePipeline;
extern SDL_GPUComputePipeline* g_PostSPDComputePipeline;
extern SDL_GPUComputePipeline* g_BloomUpsampleComputePipeline;
extern SDL_GPUComputePipeline* g_DOFGatherComputePipeline;
extern SDL_GPUComputePipeline* g_AutoExposureAdaptComputePipeline;
extern SDL_GPUComputePipeline* g_SkyCompositeComputePipeline;
extern SDL_GPUComputePipeline* g_SkyPanoramaComputePipeline;
extern SDL_GPUComputePipeline* g_GodRayComputePipeline;
extern SDL_GPUComputePipeline* g_FroxelInjectComputePipeline;
extern SDL_GPUComputePipeline* g_FroxelIntegrateComputePipeline;
extern SDL_GPUComputePipeline* g_HiZBuildComputePipeline;
extern SDL_GPUComputePipeline* g_HiZDownscaleSPDComputePipeline;
extern SDL_GPUComputePipeline* g_HBAOComputePipeline;
extern SDL_GPUComputePipeline* g_HBAOBlurComputePipeline;
extern SDL_GPUComputePipeline* g_ContactShadowsComputePipeline;
extern SDL_GPUComputePipeline* g_SSRComputePipeline;
extern SDL_GPUComputePipeline* g_SkyEnvironmentComputePipeline;
extern SDL_GPUComputePipeline* g_SkyIrradianceComputePipeline;
extern SDL_GPUComputePipeline* g_ReflectionProbeFilterComputePipeline;
extern SDL_GPUComputePipeline* g_EnvironmentPrefilterComputePipeline;
extern SDL_GPUComputePipeline* g_MLAAEdgeMaskComputePipeline;
extern SDL_GPUComputePipeline* g_MLAALineLengthComputePipeline;
extern SDL_GPUComputePipeline* g_MLAABlendComputePipeline;

extern SDL_GPUGraphicsPipeline* g_OutlinePipeline;
extern SDL_GPUGraphicsPipeline* g_GizmoLinePipeline;
extern SDL_GPUGraphicsPipeline* g_TerrainTrianglePipeline;
extern SDL_GPUGraphicsPipeline* g_TerrainTriangleWirePipeline; // NULL when line fill is unsupported
extern SDL_GPUGraphicsPipeline* g_TerrainTriangleDepthPipeline;
extern SDL_GPUGraphicsPipeline* g_TerrainTriangleShadowPipeline;
extern LineVertex g_GizmoVertices[MAX_GIZMO_VERTICES];
extern u32         g_NumGizmoVertices;
extern TerrainChunkDraw g_TerrainChunkDraws[MAX_TERRAIN_CHUNK_DRAWS];
extern u32              g_NumTerrainChunkDraws;  // camera visible, first in the draw list
extern u32              g_NumTerrainShadowDraws; // visible + off screen shadow casters
extern f32              g_TerrainBrushPosRadius[4];

extern OutlineTarget g_OutlineTargets[MAX_OUTLINE_TARGETS];
extern u32           g_NumOutlineTargets;

void InitRenderPipelines(void);
void DestroyRenderPipelines(void);

ShadowCascadeData GetShadowCascades(void);
// direction used for lighting and shadows, the sun by day and the moon by night. never drops far below the
// horizon so the shading does not invert
float3 GetRenderSunDirection(void);
// rgb scales the direct light (sun or moon, dimmed by the weather), w scales the ambient light
void GetRenderSunLight(f32 outColor[4]);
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
// 0 night, 1 day, continuous over twilight
f32 GetDayFactor(void);
// sky image based lighting is on: the setting, never on mobile builds (the shaders compile it out)
bool SkyLightingActive(void);
// uAmbientFill of the forward and vertex shaders. flatColor * the day ambient is the whole diffuse ambient
// while sky lighting is off (the look before it), the night fill comes on top. boost scales both
void GetAmbientFill(f32 out[4], const f32 flatColor[3], f32 boost);
// fog constants shared by the sky composite and tonemap passes. weather: x cloud coverage, y fogginess
void GetFogParams(f32 colorDensity[4], f32 params[4], f32 weather[4]);
// advances the weather cycle, call once per frame
void UpdateWeather(f32 deltaTime);
// true sun direction (toward the sun) for the sky, god rays and fog tint, goes below the horizon at night
float3 GetSkySunDirection(void);
// hour angle in radians, 0 sunrise, pi/2 noon, drives the galaxy rotation
f32 GetSkyHourAngle(void);
// advances g_RenderSettings.timeOfDay by the frame time, call once per frame
void UpdateTimeOfDay(f32 deltaTime);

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
void DispatchHBAOCompute(SDL_GPUCommandBuffer* cmd, bool enabled, u32 width, u32 height);
void DispatchContactShadowsCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height);
// half res reflections into tex_ssr from last frame's tex_scene. run after the normal reconstruct, before the forward pass
void DispatchSSRCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height);
// sky image based lighting: g_RenderState.skyEnvironment (+ blur mips) and skyIrradiance from this frame's sky.
// run before the forward pass, which reads both for the ambient
void DispatchSkyEnvironmentCompute(SDL_GPUCommandBuffer* cmd);
// GGX prefilter (Hammersley importance samples) of g_RenderState.envFilterSource into every mip of
// environment's layer, and its cosine convolution into irradiance's layer. the sky and the probes
// write their unfiltered equirect + box mips into envFilterSource first. cycle: only for textures
// whose other layers do not matter (the sky's)
void FilterEnvironment(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* environment, SDL_GPUTexture* irradiance, u32 layer, bool cycle);

// ReflectionProbes.c. true while a probe face renders: the forward pass binds neutral screen space
// textures, flags the shaders (no light clusters, SSR or probes) and skips grass and particles
extern bool g_ReflectionProbeCapture;
// the forward shaders' probe_params uniform (b1, space3)
typedef struct ReflectionProbeUniform_
{
    f32 count[4];
    ReflectionProbeGPU probes[MAX_REFLECTION_PROBES];
} ReflectionProbeUniform;
void GetReflectionProbeUniform(ReflectionProbeUniform* out);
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
// dof half res gather into tex_dof_far / tex_dof_near (tile maxima come from PostSPD), composited by the tonemap
void DispatchDOFCompute(SDL_GPUCommandBuffer* cmd);
// shades the sky and particle coverage into tex_scene, run before bloom and auto exposure
void DispatchSkyCompositeCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, mat4x4 viewProj);
// half res god ray march into tex_godray, false when skipped (the tonemap then adds nothing)
bool DispatchGodRaysCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj);
// froxel volumetric fog: inject (density, shadowed sun and local light scattering, temporal blend) then integrate.
// run after the shadows and the light buffer are up to date. false when skipped, the tonemap then uses the analytic fog
bool DispatchVolumetricFogCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj);
void DispatchTonemapCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, mat4x4 viewProj, u32 tilesX, bool tileHeatEnabled, bool godRaysReady, bool volumetricReady);
void DispatchMLAACompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, f32 threshold, bool showEdges);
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

void RenderDepth(SDL_GPUCommandBuffer* cmd, const DepthPassContext* ctx);

void RenderSceneForward(SDL_GPUCommandBuffer** cmdInOut, const ScenePassContext* ctx, u32 width, u32 height, u32 tilesX, u32 tileSize);
void RenderShadows(SDL_GPUCommandBuffer* cmd);
void RenderLines(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj);
void RenderOutline(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj);
void RenderGizmo(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, mat4x4 viewProj);
void RenderTerrain(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, mat4x4 viewProj,
                   u32 width, u32 height, u32 tilesX, u32 tileSize);
void RenderTerrainTrianglesDepth(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* pipeline,
                                 mat4x4 viewProj, SDL_GPUBuffer* drawArgs, u32 drawArgsOffset, u32 drawCount);

SDL_GPUDepthStencilTargetInfo MakeDepthTarget(SDL_GPUTexture* texture, SDL_GPULoadOp loadOp, bool cycle);
void UploadShadowCascadeBuffer(const ShadowCascadeData* cascades);
void RendererCullTerrainShadowDraws(const mat4x4 cascadeViewProj[SHADOW_MATRIX_COUNT], const bool updateCascades[SHADOW_MATRIX_COUNT]);
void UpdateLightShadows(void);
void CullScene(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags);

#endif
