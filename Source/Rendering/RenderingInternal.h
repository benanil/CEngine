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
    mat4x4 lightViewProj[SHADOW_CASCADE_COUNT];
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
    CullDrawFlag_ExcludeTransparent  = 1u << 6u // not used in gpu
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
extern SDL_GPUComputePipeline* g_BloomDownsampleSPDComputePipeline;
extern SDL_GPUComputePipeline* g_BloomUpsampleComputePipeline;
extern SDL_GPUComputePipeline* g_AutoExposureLumaSPDComputePipeline;
extern SDL_GPUComputePipeline* g_AutoExposureAdaptComputePipeline;
extern SDL_GPUComputePipeline* g_SkyCompositeComputePipeline;
extern SDL_GPUComputePipeline* g_GodRayComputePipeline;
extern SDL_GPUComputePipeline* g_HiZBuildComputePipeline;
extern SDL_GPUComputePipeline* g_HiZDownscaleSPDComputePipeline;
extern SDL_GPUComputePipeline* g_HBAOComputePipeline;
extern SDL_GPUComputePipeline* g_HBAOBlurComputePipeline;
extern SDL_GPUComputePipeline* g_ContactShadowsComputePipeline;
extern SDL_GPUComputePipeline* g_MLAAEdgeMaskComputePipeline;
extern SDL_GPUComputePipeline* g_MLAALineLengthComputePipeline;
extern SDL_GPUComputePipeline* g_MLAABlendComputePipeline;

extern SDL_GPUGraphicsPipeline* g_OutlinePipeline;
extern SDL_GPUGraphicsPipeline* g_GizmoLinePipeline;
extern SDL_GPUGraphicsPipeline* g_TerrainTrianglePipeline;
extern SDL_GPUGraphicsPipeline* g_TerrainTriangleDepthPipeline;
extern SDL_GPUGraphicsPipeline* g_TerrainTriangleShadowPipeline;
extern ALineVertex g_GizmoVertices[MAX_GIZMO_VERTICES];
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
// direction used for lighting and shadows, never drops far below the horizon so the shading does not invert at night
float3 GetRenderSunDirection(void);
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

void DispatchHiZBuildCompute(SDL_GPUCommandBuffer* cmd);
void DispatchHBAOCompute(SDL_GPUCommandBuffer* cmd, bool enabled, u32 width, u32 height);
void DispatchContactShadowsCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height);
void DispatchReconstructNormalCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj, u32 width, u32 height);
void DispatchBuildLightGridCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, u32 tilesX, u32 tilesY);
void DispatchBloomCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height);
// updates g_RenderState.exposureBuffer from the scene luminance, run after the scene is fully drawn and before the tonemap
void DispatchAutoExposureCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height);
// shades the sky and particle coverage into tex_scene, run before bloom and auto exposure
void DispatchSkyCompositeCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, mat4x4 viewProj);
// half res god ray march into tex_godray, false when skipped (the tonemap then adds nothing)
bool DispatchGodRaysCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj);
void DispatchTonemapCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, mat4x4 viewProj, u32 tilesX, bool tileHeatEnabled, bool godRaysReady);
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

void RenderSceneForward(SDL_GPUCommandBuffer* cmd, const ScenePassContext* ctx, u32 width, u32 height, u32 tilesX, bool localLightsEnabled);
void RenderShadows(SDL_GPUCommandBuffer* cmd);
void RenderLines(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj);
void RenderOutline(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, SDL_GPUDepthStencilTargetInfo* depthTarget, mat4x4 viewProj);
void RenderGizmo(SDL_GPUCommandBuffer* cmd, SDL_GPUColorTargetInfo* colorTarget, mat4x4 viewProj);
void RenderTerrain(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, mat4x4 viewProj,
                   u32 width, u32 height, u32 tilesX, bool localLightsEnabled);
void RenderTerrainTrianglesDepth(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* pipeline,
                                 mat4x4 viewProj, SDL_GPUBuffer* drawArgs, u32 drawArgsOffset, u32 drawCount);

SDL_GPUDepthStencilTargetInfo MakeDepthTarget(SDL_GPUTexture* texture, SDL_GPULoadOp loadOp, bool cycle);
void UploadShadowCascadeBuffer(const ShadowCascadeData* cascades);
void RendererCullTerrainShadowDraws(const mat4x4 cascadeViewProj[SHADOW_CASCADE_COUNT], const bool updateCascades[SHADOW_CASCADE_COUNT]);
void UpdateLightShadows(void);
void CullScene(SDL_GPUCommandBuffer* cmd, FrustumPlanes planes, mat4x4 viewProj, CullDrawFlags flags);

#endif
