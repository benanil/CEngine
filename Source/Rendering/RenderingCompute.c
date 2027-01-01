#include "RenderingInternal.h"
#include "Include/Terrain.h"
#include "bend_sss_cpu.h"
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_time.h>

// sampled on every backend: the cull reads several hi-z mips, a webgpu storage view covers one
static void CullBindHiZ(SDL_GPUComputePass* pass, SDL_GPUTexture* hiZTexture)
{
    SDL_GPUTextureSamplerBinding binding = { .texture = hiZTexture, .sampler = g_RenderState.hiZSampler };
    SDL_BindGPUComputeSamplers(pass, 0, &binding, 1);
}

typedef struct CullDrawParams_
{
    FrustumPlanes planes;
    FrustumPlanes cameraPlanes;
    mat4x4 viewProjection;
    f32 cullSphere[4];
    u32 numEntities;
    u32 numPrimitiveGroups;
    u32 modeAndFlags;
    u32 _pad0;
    u32 hiZSize[2];
    u32 hiZMipCount;
    f32 hiZDepthBias;
    u32 sparseIndexLODStride;
    f32 lodDistanceModifier;
    u32 instanceMultiplier;
    u32 _pad1;
    u32 padding[4];
    f32 sunDirection[4]; // only for shadow cull passes, toward the sun
} CullDrawParams;

#define SHADOW_SWEEP_MAX_LENGTH 60.0f // meters of shadow followed toward the view
#define CULL_MODE_RESET 0u
#define CULL_MODE_CULL  1u
#define CULL_MODE_LATE  2u

static void FillCullDrawParams(CullDrawParams* params, RenderSet* renderSet, FrustumPlanes frustumPlanes, mat4x4 viewProj,
                               CullDrawFlags flags, u32 instanceMultiplier, const f32 cullSphere[4])
{
    WindowState* winstate = &g_WindowState;
    u8 isShadow = (flags & CullDrawFlag_Shadow) != 0;
    MemsetZero(params, sizeof(*params));
    MemCopy(&params->planes, frustumPlanes.planes, sizeof(FrustumPlanes));
    if (isShadow)
    {
        MemCopy(&params->cameraPlanes, g_Camera.frustumPlanes.planes, sizeof(FrustumPlanes));
        float3 sun = GetRenderSunDirection();
        MemCopy(params->sunDirection, &sun, sizeof(float3));
        params->sunDirection[3] = g_RenderSettings.enableLongShadows ? SHADOW_SWEEP_MAX_LENGTH : 0.0f;
    }
    params->numPrimitiveGroups = renderSet->numGroups;
    params->numEntities    = renderSet->numEntities;
    params->modeAndFlags   = CULL_MODE_RESET | (flags << 8);
    params->viewProjection = viewProj;
    params->hiZSize[0]     = winstate->hiz_width;
    params->hiZSize[1]     = winstate->hiz_height;
    params->hiZMipCount    = winstate->hiz_mip_count;
    params->hiZDepthBias   = 0.02f;
    params->sparseIndexLODStride = renderSet->maxEntities;
    params->lodDistanceModifier = Maxf32((g_RenderSettings.lodDistanceModifier + isShadow) * renderSet->lodDistanceScale, 0.001f);
    // lod is picked by camera distance (LOD_MODE_DISTANCE), 0 keeps lod 0: the tile camera is high up and the far
    // lod of a tree is an impostor, upright planes that vanish seen from above
    if (g_MapCapture) params->lodDistanceModifier = 0.0f;
    params->instanceMultiplier = Maxu32(instanceMultiplier, 1u);
    if (cullSphere) MemCopy(params->cullSphere, cullSphere, sizeof(params->cullSphere));
    else MemCopy(params->cullSphere, &g_Camera.position.x, sizeof(float3));
}

// one dispatch per compute pass: SDL_GPU does not synchronize dispatches within a pass, so running reset
// (mode 0) and cull (mode 1) together causes race conditions that zero out instance counts
// read write buffers of CullDrawArgsCompute, in register order: sparse indices, draw args, visible count,
// dispatch args, occluded list, then the debug lines (CULL_DEBUG_AABBS, Include/RenderLimits.h)
#define CULL_RW_BUFFERS (5 + 2 * CULL_DEBUG_AABBS)

static SDL_GPUComputePass* BeginCullPass(SDL_GPUCommandBuffer* cmd, RenderSetBuffers* buffers,
                                         const SDL_GPUStorageBufferReadWriteBinding rwBindings[CULL_RW_BUFFERS],
                                         const CullDrawParams* params)
{
    SDL_GPUBuffer* roBuffers[3] = { buffers->entity, buffers->primitiveGroup, buffers->primitiveGroupLOD };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, rwBindings, CULL_RW_BUFFERS);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_CullDrawArgs]);
    SDL_BindGPUComputeStorageBuffers(pass, 0, roBuffers, SDL_arraysize(roBuffers));
    if (g_WindowState.tex_hiz) CullBindHiZ(pass, g_WindowState.tex_hiz);
    SDL_PushGPUComputeUniformData(cmd, 0, params, sizeof(*params));
    return pass;
}

void DispatchCullDrawArgsCompute(SDL_GPUCommandBuffer* cmd, RenderSet* renderSet,
                                 RenderSetBuffers* buffers,
                                 DrawBuffers*      drawBuffers,
                                 FrustumPlanes     frustumPlanes,
                                 mat4x4            viewProj,
                                 CullDrawFlags     flags,
                                 u32               instanceMultiplier,
                                 const f32         cullSphere[4])
{
    if (renderSet->numGroups == 0) return;
    CHECK_CREATE(g_Compute[Compute_CullDrawArgs], "Cull Draw Args Compute Pipeline");
    // two phase occlusion needs the occluded list and the late args, other draw buffers bind placeholders
    bool twoPhase = drawBuffers->occludedList && drawBuffers->lateArgs;
    if (!twoPhase) flags &= ~CullDrawFlag_OccludedOutput;

    CullDrawParams params;
    FillCullDrawParams(&params, renderSet, frustumPlanes, viewProj, flags, instanceMultiplier, cullSphere);

    SDL_GPUStorageBufferReadWriteBinding rwBindings[CULL_RW_BUFFERS] = {
        { drawBuffers->sparseIndices },
        { drawBuffers->args },
        { buffers->visibleCount },
        { buffers->dispatchArgs },
        { twoPhase ? drawBuffers->occludedList : g_RenderState.cullDummyBuffers[0] },
#if CULL_DEBUG_AABBS
        { g_RenderState.lineBuffer },
        { g_RenderState.lineDrawArgsBuffer },
#endif
    };

    u32 resetCount = renderSet->numGroups * MESH_LOD_COUNT;
    if ((flags & CullDrawFlag_VisibilityOutput) != 0u && renderSet->numEntities > resetCount) 
        resetCount = renderSet->numEntities;

    SDL_GPUComputePass* pass = BeginCullPass(cmd, buffers, rwBindings, &params);
    SDL_DispatchGPUCompute(pass, (resetCount + 63) / 64, 1, 1);
    SDL_EndGPUComputePass(pass);

    // the late draw args start as the freshly reset early args, the late cull only adds instances
    if ((flags & CullDrawFlag_OccludedOutput) != 0u)
    {
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
        SDL_CopyGPUBufferToBuffer(copy, &(SDL_GPUBufferLocation){ drawBuffers->args, 0 },
                                  &(SDL_GPUBufferLocation){ drawBuffers->lateArgs, 0 },
                                  renderSet->numGroups * MESH_LOD_COUNT * (u32)sizeof(SDL_GPUIndexedIndirectDrawCommand), false);
        SDL_EndGPUCopyPass(copy);
    }

    if (renderSet->numEntities > 0)
    {
        params.modeAndFlags |= CULL_MODE_CULL;
        pass = BeginCullPass(cmd, buffers, rwBindings, &params);
        SDL_DispatchGPUCompute(pass, (renderSet->numEntities + 63) / 64, 1, 1);
        SDL_EndGPUComputePass(pass);
    }
}

void DispatchCullDrawArgsLate(SDL_GPUCommandBuffer* cmd, RenderSet* renderSet,
                              RenderSetBuffers* buffers,
                              DrawBuffers*      earlyDraw,
                              DrawBuffers*      lateDraw,
                              FrustumPlanes     frustumPlanes,
                              mat4x4            viewProj,
                              CullDrawFlags     flags)
{
    if (renderSet->numGroups == 0) return;
    CHECK_CREATE(g_Compute[Compute_CullDrawArgs], "Cull Draw Args Compute Pipeline");
    if (!earlyDraw->occludedList || !lateDraw->args)
    {
        AX_WARN("late cull needs draw buffers created with lateDraws");
        return;
    }

    // the early cull (CullDrawFlag_OccludedOutput) already reset the late args and filled the list
    CullDrawParams params;
    flags &= ~(CullDrawFlag_OccludedOutput | CullDrawFlag_VisibilityOutput | CullDrawFlag_ResetVisibility);
    FillCullDrawParams(&params, renderSet, frustumPlanes, viewProj, flags, 1u, NULL);
    params.modeAndFlags |= CULL_MODE_LATE;

    SDL_GPUStorageBufferReadWriteBinding rwBindings[CULL_RW_BUFFERS] = {
        { lateDraw->sparseIndices },
        { lateDraw->args },
        { buffers->visibleCount },
        { buffers->dispatchArgs },
        { earlyDraw->occludedList },
#if CULL_DEBUG_AABBS
        { g_RenderState.lineBuffer },
        { g_RenderState.lineDrawArgsBuffer },
#endif
    };

    // the late pass reads the list length as storage, so it dispatches from a copy of the header (an indirect
    // source can't be a read-write binding of the same pass on webgpu)
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_CopyGPUBufferToBuffer(copy, &(SDL_GPUBufferLocation){ earlyDraw->occludedList, 0 },
                              &(SDL_GPUBufferLocation){ earlyDraw->occludedDispatch, 0 }, sizeof(u32) * 3u, false);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUComputePass* pass = BeginCullPass(cmd, buffers, rwBindings, &params);
    SDL_DispatchGPUComputeIndirect(pass, earlyDraw->occludedDispatch, 0);
    SDL_EndGPUComputePass(pass);
}

void DispatchHiZBuildCompute(SDL_GPUCommandBuffer* cmd)
{
    WindowState* winstate = &g_WindowState;
    SDL_GPUTexture* depthTexture = winstate->tex_hiz_depth;
    SDL_GPUTexture* hiZTexture = winstate->tex_hiz;
    u32 width    = winstate->hiz_width;
    u32 height   = winstate->hiz_height;
    u32 mipCount = winstate->hiz_mip_count;
    if (!depthTexture || !hiZTexture || mipCount == 0) return;

    // Mip 0: raw depth -> r32f format copy (see HiZBuildCompute.hlsl). Not a reduction, so it
    // sits outside the SPD chain below and stays its own tiny dispatch.
    {
        SDL_GPUStorageTextureReadWriteBinding rwTexture = { .texture = hiZTexture, .mip_level = 0, .layer = 0 };
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &rwTexture, 1, NULL, 0);
        struct { u32 sourceSize[2]; u32 outputSize[2]; u32 sourceMip; u32 isBaseLevel; u32 padding[2]; } params = {
            { width, height }, { width, height }, 0u, 1u, { 0u, 0u }
        };
        SDL_GPUTextureSamplerBinding depthBinding = { .texture = depthTexture, .sampler = g_RenderState.hiZSampler };
        CHECK_CREATE(g_Compute[Compute_HiZBuild], "Hi-Z Build Compute Pipeline")
        SDL_BindGPUComputePipeline(pass, g_Compute[Compute_HiZBuild]);
        SDL_BindGPUComputeSamplers(pass, 0, &depthBinding, 1);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
        SDL_EndGPUComputePass(pass);
    }

    if (mipCount <= 1u) return;
    if (!winstate->buf_hiz_spd_counter) {
        AX_WARN("Hi-Z SPD counter buffer is not ready");
        return;
    }
    CHECK_CREATE(g_Compute[Compute_HiZDownscaleSPD], "Hi-Z Downscale SPD Compute Pipeline");

    // Same SDL_GPU MAX_COMPUTE_WRITE_TEXTURES=8 ceiling as bloom, one fixed UAV slot per real
    // tex_hiz mip level (1..8). Full-screen Hi-Z chains almost always need <=8 reduction levels
    // anyway (mip 9+ would be sub-4px tiles), so this rarely bites in practice.
#ifdef IS_WEB
    const u32 kHiZSPDMaxMips = 7u; // 7 written mips + the read-only source fill webgpu's 8 storage textures
#else
    const u32 kHiZSPDMaxMips = 8u;
#endif
    u32 reductionLevels = Minu32(mipCount - 1u, kHiZSPDMaxMips);

    struct {
        u32 sourceSize[2];
        u32 mip1Size[2];
        u32 mips;
        u32 numWorkGroups;
        u32 padding0;
        u32 padding1;
    } spdParams = {0};

    u32 dispatchX = (width + 63u) / 64u;
    u32 dispatchY = (height + 63u) / 64u;

    spdParams.sourceSize[0] = width;
    spdParams.sourceSize[1] = height;
    spdParams.mip1Size[0] = Maxu32(width >> 1, 1u);
    spdParams.mip1Size[1] = Maxu32(height >> 1, 1u);
    spdParams.mips = reductionLevels;
    spdParams.numWorkGroups = dispatchX * dispatchY;

    // tex_hiz's own mip levels 1..8 are bound directly (distinct subresources of one texture,
    // safe to write concurrently); levels beyond mipCount fall back to dedicated dummy textures
    // for the same reason bloom needs them — SPD's mip-count gate never writes these, but a
    // *repeated* real subresource bound at multiple UAV slots would desync SDL_GPU's layout tracker.
    SDL_GPUStorageTextureReadWriteBinding spdTextures[8] = {0};
    for (u32 i = 0; i < kHiZSPDMaxMips; i++)
    {
        u32 realMip = i + 1u;
        if (realMip < mipCount) {
            spdTextures[i].texture = hiZTexture;
            spdTextures[i].mip_level = realMip;
        }
        else {
            spdTextures[i].texture = winstate->tex_hiz_spd_dummy[i];
            spdTextures[i].mip_level = 0;
        }
        spdTextures[i].layer = 0;
        spdTextures[i].cycle = false;
    }

    SDL_GPUStorageBufferReadWriteBinding spdCounter = { .buffer = winstate->buf_hiz_spd_counter };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, spdTextures, kHiZSPDMaxMips, &spdCounter, 1);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_HiZDownscaleSPD]);
    SDL_BindGPUComputeStorageTextures(pass, 0, &hiZTexture, 1); // mip 0, read-only source
    SDL_PushGPUComputeUniformData(cmd, 0, &spdParams, sizeof(spdParams));
    SDL_DispatchGPUCompute(pass, dispatchX, dispatchY, 1);
    SDL_EndGPUComputePass(pass);
}

// GPU written textures are never cycled: each is rewritten every frame by commands that run in order on one queue,
// cycling only made SDL keep a copy per frame in flight. it also lets passes share a target within a frame.
// buffers uploaded from the cpu still cycle.

// Forward+ AO: reconstruct half-res world normals from the prepass depth into
// tex_hbao_normal so the existing HBAO/blur passes can run from the depth prepass.
void DispatchReconstructNormalCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    if (!winstate->tex_hiz_depth || !winstate->tex_hbao_normal) return;
    CHECK_CREATE(g_Compute[Compute_ReconstructNormal], "Reconstruct Normal Compute Pipeline");

    u32 aoWidth = Maxu32(width / 2u, 1u);
    u32 aoHeight = Maxu32(height / 2u, 1u);

    struct {
        mat4x4 invViewProj;
        f32 cameraPosition[4];
        u32 fullSize[2];
        u32 aoSize[2];
    } params = {0};
    params.invViewProj = M44Inverse(viewProj);
    params.cameraPosition[0] = g_Camera.position.x;
    params.cameraPosition[1] = g_Camera.position.y;
    params.cameraPosition[2] = g_Camera.position.z;
    params.fullSize[0] = width;
    params.fullSize[1] = height;
    params.aoSize[0] = aoWidth;
    params.aoSize[1] = aoHeight;

    SDL_PushGPUDebugGroup(cmd, "reconstruct_normal");
    SDL_GPUStorageTextureReadWriteBinding output = {
        .texture = winstate->tex_hbao_normal, .mip_level = 0, .layer = 0
    };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &output, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_ReconstructNormal]);
    SDL_BindGPUComputeSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
        .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler }, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (aoWidth + 7u) / 8u, (aoHeight + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

// Forward+ tiled light culling. First a tiny reset dispatch zeroes the global index
// allocator and per-light visibility, then one group per 16x16 screen tile bins the
// visible local lights into a flat per-tile index list.
// clustered light lists for the forward shaders and the froxel fog, see BuildLightGridCompute.hlsl
void DispatchBuildLightGridCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, u32 numLights)
{
    WindowState* winstate = &g_WindowState;
    if (!winstate->tex_hiz_depth || !g_RenderState.lightBuffer || !g_RenderState.lightGridBuffer ||
        !g_RenderState.lightIndexBuffer || !g_RenderState.lightVisibilityBuffer)
        return;
    CHECK_CREATE(g_Compute[Compute_BuildLightGrid], "Build Light Grid Compute Pipeline");

    struct {
        mat4x4 invViewProj;
        f32 cameraPosition[4];
        f32 cameraForward[4];
        u32 screenSize[2];
        u32 numLights;
        u32 resetMode;
    } params = {0};
    // the fog's unjittered camera: the clusters are its froxel groups
    params.invViewProj = M44Inverse(M44Multiply(g_Camera.view, g_Camera.projection));
    params.cameraPosition[0] = g_Camera.position.x;
    params.cameraPosition[1] = g_Camera.position.y;
    params.cameraPosition[2] = g_Camera.position.z;
    params.cameraForward[0] = g_Camera.front.x;
    params.cameraForward[1] = g_Camera.front.y;
    params.cameraForward[2] = g_Camera.front.z;
    params.screenSize[0] = width;
    params.screenSize[1] = height;
    params.numLights = numLights;

    SDL_GPUStorageBufferReadWriteBinding rw[3] = {
        { g_RenderState.lightGridBuffer },
        { g_RenderState.lightIndexBuffer },
        { g_RenderState.lightVisibilityBuffer }
    };
    SDL_GPUTextureSamplerBinding depthBinding = { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler };
    SDL_GPUBuffer* roBuffers[1] = { g_RenderState.lightBuffer };

    SDL_PushGPUDebugGroup(cmd, "light_grid");
    // reset pass: per light visibility
    params.resetMode = 1u;
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, rw, SDL_arraysize(rw));
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_BuildLightGrid]);
    SDL_BindGPUComputeSamplers(pass, 0, &depthBinding, 1);
    SDL_BindGPUComputeStorageBuffers(pass, 0, roBuffers, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, Maxu32((numLights + 63u) / 64u, 1u), 1, 1);
    SDL_EndGPUComputePass(pass);

    // one workgroup per cluster column
    params.resetMode = 0u;
    pass = SDL_BeginGPUComputePass(cmd, NULL, 0, rw, SDL_arraysize(rw));
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_BuildLightGrid]);
    SDL_BindGPUComputeSamplers(pass, 0, &depthBinding, 1);
    SDL_BindGPUComputeStorageBuffers(pass, 0, roBuffers, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, LIGHT_CLUSTER_X, LIGHT_CLUSTER_Y, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

static void DispatchHBAOCompute(SDL_GPUCommandBuffer* cmd, bool enabled, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    if (!winstate->tex_hiz_depth || !winstate->tex_hbao || !winstate->tex_hbao_blur || !winstate->tex_hbao_normal) return;
    CHECK_CREATE(g_Compute[Compute_HBAO], "HBAO Compute Pipeline");
    CHECK_CREATE(g_Compute[Compute_HBAOBlur], "HBAO Blur Compute Pipeline");

    u32 aoWidth = Maxu32(width / 2u, 1u);
    u32 aoHeight = Maxu32(height / 2u, 1u);

    struct {
        mat4x4 invProjection;
        mat4x4 view;
        u32 fullSize[2];
        u32 aoSize[2];
        f32 radius;
        f32 projectionScale;
        f32 bias;
        f32 intensity;
        f32 power;
        u32 enabled;
        u32 frameIndex;
        u32 numDirections;
    } params;

    params.invProjection = g_Camera.inverseProjection;
    params.view = g_Camera.view;
    params.fullSize[0] = width;
    params.fullSize[1] = height;
    params.aoSize[0] = aoWidth;
    params.aoSize[1] = aoHeight;
    params.radius = Maxf32(g_RenderSettings.hbaoRadius, 0.001f);
    params.projectionScale = g_Camera.projection.m[1][1] * (f32)height * 0.5f;
    params.bias = g_RenderSettings.hbaoBias;
    params.intensity = g_RenderSettings.hbaoIntensity;
    params.power = Maxf32(g_RenderSettings.hbaoPower, 0.001f);
    params.enabled = enabled ? 1u : 0u;
    params.frameIndex = (u32)SDL_GetTicks();
    params.numDirections = (u32)Clampf32(g_RenderSettings.hbaoDirections, 2.0f, 16.0f);

    SDL_GPUStorageTextureReadWriteBinding hbaoOutput = {
        .texture = winstate->tex_hbao,
        .mip_level = 0,
        .layer = 0
    };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &hbaoOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_HBAO]);
    SDL_GPUTextureSamplerBinding hbaoInputs[2] = {
        { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler },
        { .texture = winstate->tex_hbao_normal, .sampler = g_RenderState.hiZSampler }
    };
    SDL_BindGPUComputeSamplers(pass, 0, hbaoInputs, SDL_arraysize(hbaoInputs));
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (aoWidth + 7u) / 8u, (aoHeight + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);

    SDL_GPUStorageTextureReadWriteBinding blurOutput = {
        .texture = winstate->tex_hbao_blur,
        .mip_level = 0,
        .layer = 0
    };
    pass = SDL_BeginGPUComputePass(cmd, &blurOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_HBAOBlur]);
    SDL_GPUTextureSamplerBinding blurInputs[2] = {
        { .texture = winstate->tex_hbao, .sampler = g_RenderState.hiZSampler },
        { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler }
    };
    SDL_BindGPUComputeSamplers(pass, 0, blurInputs, SDL_arraysize(blurInputs));
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (aoWidth + 7u) / 8u, (aoHeight + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
}

// XeGTAO from box3d's samples: prefilter depth, trace, edge aware denoise. Half res like HBAO and
// writes the same result texture (tex_hbao_blur), so the forward shaders do not care which ran.
static void DispatchGTAOCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    if (!winstate->tex_hiz_depth || !winstate->tex_hbao || !winstate->tex_hbao_blur ||
        !winstate->tex_gtao_depth || !winstate->tex_contact_shadow)
        return;
    CHECK_CREATE(g_Compute[Compute_GTAOPrefilter], "GTAO Prefilter Compute Pipeline");
    CHECK_CREATE(g_Compute[Compute_GTAOMain], "GTAO Main Compute Pipeline");
    CHECK_CREATE(g_Compute[Compute_GTAODenoise], "GTAO Denoise Compute Pipeline");

    u32 aoWidth = Maxu32(width / 2u, 1u);
    u32 aoHeight = Maxu32(height / 2u, 1u);

    // mirrored by GTAOParams in GTAOCommon.hlsl
    struct {
        mat4x4 invProjection;
        u32 fullSize[2];
        u32 aoSize[2];
        f32 ndcToViewMul[2];
        f32 ndcToViewAdd[2];
        f32 effectRadius;
        f32 effectFalloffRange;
        f32 finalValuePower;
        f32 denoiseBlurBeta;
        f32 sliceCount;
        f32 stepsPerSlice;
        u32 finalApply;
        u32 padding;
    } params = {0};

    static const f32 sliceCounts[GTAOQuality_Count] = { 2.0f, 3.0f, 9.0f };
    static const f32 stepCounts[GTAOQuality_Count]  = { 2.0f, 3.0f, 3.0f };
    u32 quality = Minu32(g_RenderSettings.gtaoQuality, GTAOQuality_Count - 1u);
    f32 tanHalfFovX = 1.0f / g_Camera.projection.m[0][0];
    f32 tanHalfFovY = 1.0f / g_Camera.projection.m[1][1];

    params.invProjection = g_Camera.inverseProjection;
    params.fullSize[0] = width;
    params.fullSize[1] = height;
    params.aoSize[0] = aoWidth;
    params.aoSize[1] = aoHeight;
    params.ndcToViewMul[0] = tanHalfFovX * 2.0f;
    params.ndcToViewMul[1] = tanHalfFovY * -2.0f;
    params.ndcToViewAdd[0] = -tanHalfFovX;
    params.ndcToViewAdd[1] = tanHalfFovY;
    params.effectRadius = Maxf32(g_RenderSettings.gtaoRadius, 0.001f);
    params.effectFalloffRange = Clampf32(g_RenderSettings.gtaoFalloff, 0.01f, 1.0f);
    params.finalValuePower = Maxf32(g_RenderSettings.gtaoPower, 0.001f);
    params.denoiseBlurBeta = Maxf32(g_RenderSettings.gtaoDenoiseBlurBeta, 0.001f);
    params.sliceCount = sliceCounts[quality];
    params.stepsPerSlice = stepCounts[quality];

    // depth prefilter: all mips in one dispatch, 16x16 half res pixels per group
    SDL_GPUStorageTextureReadWriteBinding depthOutputs[GTAO_DEPTH_MIP_COUNT] = {0};
    for (u32 mip = 0; mip < GTAO_DEPTH_MIP_COUNT; mip++)
    {
        depthOutputs[mip].texture = winstate->tex_gtao_depth;
        depthOutputs[mip].mip_level = mip;
    }
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, depthOutputs, GTAO_DEPTH_MIP_COUNT, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_GTAOPrefilter]);
    SDL_BindGPUComputeSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
        .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler }, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (aoWidth + 15u) / 16u, (aoHeight + 15u) / 16u, 1);
    SDL_EndGPUComputePass(pass);

    // the denoise passes ping pong, pick the first target so the last one lands in tex_hbao_blur
    u32 denoisePasses = (u32)Clampf32(g_RenderSettings.gtaoDenoisePasses, 1.0f, (f32)GTAO_MAX_DENOISE_PASSES);
    SDL_GPUTexture* targets[2] = { winstate->tex_hbao_blur, winstate->tex_hbao };
    u32 source = denoisePasses & 1u;

    SDL_GPUStorageTextureReadWriteBinding mainOutputs[2] = {
        { .texture = targets[source] },
        { .texture = winstate->tex_contact_shadow } // edges, overwritten by the contact shadows after AO
    };
    pass = SDL_BeginGPUComputePass(cmd, mainOutputs, SDL_arraysize(mainOutputs), NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_GTAOMain]);
    SDL_BindGPUComputeSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
        .texture = winstate->tex_gtao_depth, .sampler = g_RenderState.hiZSampler }, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (aoWidth + 7u) / 8u, (aoHeight + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);

    for (u32 i = 0; i < denoisePasses; i++)
    {
        params.finalApply = i + 1u == denoisePasses ? 1u : 0u;
        SDL_GPUStorageTextureReadWriteBinding output = { .texture = targets[source ^ 1u] };
        pass = SDL_BeginGPUComputePass(cmd, &output, 1, NULL, 0);
        SDL_BindGPUComputePipeline(pass, g_Compute[Compute_GTAODenoise]);
        SDL_GPUTextureSamplerBinding inputs[2] = {
            { .texture = winstate->tex_contact_shadow, .sampler = g_RenderState.hiZSampler },
            { .texture = targets[source],          .sampler = g_RenderState.hiZSampler }
        };
        SDL_BindGPUComputeSamplers(pass, 0, inputs, SDL_arraysize(inputs));
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        // 2 horizontal pixels per thread
        SDL_DispatchGPUCompute(pass, (aoWidth + 15u) / 16u, (aoHeight + 7u) / 8u, 1);
        SDL_EndGPUComputePass(pass);
        source ^= 1u;
    }
}

// disabled AO goes through the HBAO path, which writes white
void DispatchAOCompute(SDL_GPUCommandBuffer* cmd, bool enabled, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    bool gtao = enabled && g_RenderSettings.aoMethod == AOMethod_GTAO;
    // at least 8x8 so the depth mips exist on tiny windows
    UpdateOptionalTexture(&winstate->tex_gtao_depth, gtao, Maxu32(width / 2u, 8u), Maxu32(height / 2u, 8u),
                          TEX_FMT_R32_FLT, TEX_SAMPLER | TEX_COMP_WRITE, GTAO_DEPTH_MIP_COUNT, "GTAO Depth Texture");
    SDL_PushGPUDebugGroup(cmd, "ambient_occlusion");
    if (gtao)
        DispatchGTAOCompute(cmd, width, height);
    else
        DispatchHBAOCompute(cmd, enabled, width, height);
    SDL_PopGPUDebugGroup(cmd);
}

void DispatchContactShadowsCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    if (!winstate->tex_hiz_depth || !winstate->tex_contact_shadow) return;
    CHECK_CREATE(g_Compute[Compute_ContactShadows], "Contact Shadows Compute Pipeline");

    u32 shadowWidth = Maxu32(width / 2u, 1u);
    u32 shadowHeight = Maxu32(height / 2u, 1u);
    float3 sunDirection = GetRenderSunDirection();

    struct {
        f32 lightCoordinate[4];
        s32 waveOffset[2];
        u32 fullSize[2];
        u32 shadowSize[2];
        f32 surfaceThickness;
        f32 bilinearThreshold;
        f32 shadowContrast;
        f32 intensity;
        u32 enabled;
        u32 padding;
    } params = {0};

    params.fullSize[0] = width;
    params.fullSize[1] = height;
    params.shadowSize[0] = shadowWidth;
    params.shadowSize[1] = shadowHeight;
    params.surfaceThickness = Maxf32(g_RenderSettings.SSSThickness, 0.0001f);
    params.bilinearThreshold = Maxf32(g_RenderSettings.SSSBilinearThreshold, 0.0001f);
    params.shadowContrast = Maxf32(g_RenderSettings.SSSContrast, 1.0f);
    params.intensity = Saturatef32(g_RenderSettings.SSSIntensity);

    SDL_PushGPUDebugGroup(cmd, "contact_shadows");
    SDL_GPUStorageTextureReadWriteBinding output = {
        .texture = winstate->tex_contact_shadow,
        .mip_level = 0,
        .layer = 0
    };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &output, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_ContactShadows]);
    SDL_BindGPUComputeSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){
        .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler }, 1);

    if (!enabled)
    {
        params.enabled = 0u;
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (shadowWidth + 63u) / 64u, shadowHeight, 1u);
        SDL_EndGPUComputePass(pass);
        SDL_PopGPUDebugGroup(cmd);
        return;
    }

    v128f lightClip = Vec4Transform(VecSetR(sunDirection.x, sunDirection.y, sunDirection.z, 0.0f), viewProj.r);
	f32 lightProjection[4]; 
	VecStore(lightProjection, lightClip);
    
	s32 viewportSize[2] = { (s32)shadowWidth, (s32)shadowHeight };
    s32 minBounds[2] = { 0, 0 };
    s32 maxBounds[2] = { (s32)shadowWidth, (s32)shadowHeight };
    BendDispatchList list = SSSBuildDispatchList(lightProjection, viewportSize, minBounds, maxBounds, false, 64);
    MemCopy(params.lightCoordinate, list.LightCoordinate_Shader, sizeof(params.lightCoordinate));
    params.enabled = 1u;

    if (list.DispatchCount <= 0) {
        params.enabled = 0u;
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (shadowWidth + 63u) / 64u, shadowHeight, 1u);
        SDL_EndGPUComputePass(pass);
        SDL_PopGPUDebugGroup(cmd);
        return;
    }

    for (s32 i = 0; i < list.DispatchCount; i++)
    {
        params.waveOffset[0] = list.Dispatch[i].WaveOffset_Shader[0];
        params.waveOffset[1] = list.Dispatch[i].WaveOffset_Shader[1];
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass,
                               (u32)Maxs32(list.Dispatch[i].WaveCount[0], 1),
                               (u32)Maxs32(list.Dispatch[i].WaveCount[1], 1),
                               (u32)Maxs32(list.Dispatch[i].WaveCount[2], 1));
    }
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

// the forward shaders always sample a reflection texture: a skipped pass binds this 1x1 zero one instead
// tex_ssr: the reflections, later in the frame the depth of field's half res layer
static void UpdateHalfHDRTexture(void)
{
    WindowState* winstate = &g_WindowState;
    u32 width  = Maxu32(winstate->render_width / 2u, 1u);
    u32 height = Maxu32(winstate->render_height / 2u, 1u);
    // the mip chain needs a full 16x16 reduction tile, smaller renders skip SSR (DispatchSSRCompute)
    bool mips = width >= (1u << (SSR_MIP_COUNT - 1u)) && height >= (1u << (SSR_MIP_COUNT - 1u));
    UpdateOptionalTexture(&winstate->tex_ssr, g_RenderSettings.enableSSR || g_RenderSettings.enableDOF, width, height,
                          TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, mips ? SSR_MIP_COUNT : 1u, "Half Res HDR Texture");
}

static void ClearSSROffTexture(SDL_GPUCommandBuffer* cmd)
{
    WindowState* winstate = &g_WindowState;
    if (winstate->ssr_off_cleared || !winstate->tex_ssr_off) return;
    SDL_GPUColorTargetInfo target = {0};
    target.texture     = winstate->tex_ssr_off;
    target.load_op     = SDL_GPU_LOADOP_CLEAR;
    target.store_op    = SDL_GPU_STOREOP_STORE;
    target.clear_color = (SDL_FColor){ 0.0f, 0.0f, 0.0f, 0.0f };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &target, 1, NULL));
    winstate->ssr_off_cleared = true;
}

// Half res screen space reflections plus their blur mips, see SSRCompute.hlsl. Skipped (no dispatch,
// tex_ssr_off bound) when the setting is off, before tex_scene holds a frame, or the render is too small.
void DispatchSSRCompute(SDL_GPUCommandBuffer* cmd, bool enabled, mat4x4 viewProj, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    winstate->ssr_active = false;
    UpdateHalfHDRTexture();
    ClearSSROffTexture(cmd);
    u32 ssrWidth  = Maxu32(width / 2u, 1u);
    u32 ssrHeight = Maxu32(height / 2u, 1u);
    const u32 tile = 1u << (SSR_MIP_COUNT - 1u); // one reduction group, see CreateWindowBuffers
    // expected and silent: setting off, first frame after a resize (empty history), zero intensity
    if (!enabled || !winstate->ssr_history_valid || g_RenderSettings.ssrIntensity <= 0.0f) return;
    if (ssrWidth < tile || ssrHeight < tile) return; // tiny render, tex_ssr has no mip chain
    if (!winstate->tex_hiz_depth || !winstate->tex_hbao_normal || !winstate->tex_scene || !winstate->tex_ssr)
    {
        AX_WARN("SSR resources are not ready");
        return;
    }
    if (!g_Compute[Compute_SSR])
    {
        AX_WARN("SSR compute pipeline is missing");
        return;
    }

    struct {
        mat4x4 viewProj;
        mat4x4 invViewProj;
        mat4x4 prevViewProj;
        f32 cameraPosition[4];
        f32 cameraForward[4];
        u32 fullSize[2];
        u32 halfSize[2];
        f32 linearize[2];
        f32 maxDistance;
        f32 thickness;
        f32 edgeFade;
        u32 padding;
        u32 frameIndex;
        f32 intensity;
    } params = {0};

    params.viewProj     = viewProj;
    params.invViewProj  = M44Inverse(viewProj);
    params.prevViewProj = winstate->ssr_prev_view_proj;
    params.cameraPosition[0] = g_Camera.position.x;
    params.cameraPosition[1] = g_Camera.position.y;
    params.cameraPosition[2] = g_Camera.position.z;
    params.cameraForward[0] = g_Camera.front.x;
    params.cameraForward[1] = g_Camera.front.y;
    params.cameraForward[2] = g_Camera.front.z;
    params.fullSize[0] = width;
    params.fullSize[1] = height;
    params.halfSize[0] = ssrWidth;
    params.halfSize[1] = ssrHeight;
    // reversed-Z perspective: ndc depth = m32 / viewDepth - m22, so viewDepth = m32 / (ndc + m22)
    params.linearize[0] = g_Camera.projection.m[3][2];
    params.linearize[1] = g_Camera.projection.m[2][2];
    params.maxDistance = Maxf32(g_RenderSettings.ssrMaxDistance, 0.1f);
    params.thickness   = Maxf32(g_RenderSettings.ssrThickness, 0.001f);
    params.edgeFade    = 0.1f;
    params.frameIndex  = (u32)SDL_GetTicks();
    params.intensity   = g_RenderSettings.ssrIntensity;

    // every mip of one texture, distinct subresources (as the Hi-Z SPD chain)
    SDL_PushGPUDebugGroup(cmd, "ssr");
    STATIC_ASSERT(SSR_MIP_COUNT == 5u, "SSRCompute.hlsl binds OutputMip0..4, update it with SSR_MIP_COUNT");
    SDL_GPUStorageTextureReadWriteBinding outputs[SSR_MIP_COUNT];
    for (u32 mip = 0; mip < SSR_MIP_COUNT; mip++)
        outputs[mip] = (SDL_GPUStorageTextureReadWriteBinding){
            .texture = winstate->tex_ssr, .mip_level = mip, .layer = 0
        };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, outputs, SDL_arraysize(outputs), NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_SSR]);
    SDL_GPUTextureSamplerBinding inputs[3] = {
        { .texture = winstate->tex_hiz_depth,   .sampler = g_RenderState.hiZSampler },
        { .texture = winstate->tex_hbao_normal, .sampler = g_RenderState.hiZSampler },
        { .texture = winstate->tex_scene,       .sampler = g_RenderState.linearClampSampler }
    };
    SDL_BindGPUComputeSamplers(pass, 0, inputs, SDL_arraysize(inputs));
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (ssrWidth + tile - 1u) / tile, (ssrHeight + tile - 1u) / tile, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
    winstate->ssr_active = true;
}

static float2 GetGodRaySunPos(mat4x4 viewProj, float* intensity)
{
    float3 dir = GetSkySunDirection();
    if (g_RenderSettings.enableTimeOfDay && dir.y < 0.0f)
        dir = (float3){ -dir.x, -dir.y, -dir.z }; // moon shafts at night, tinted in the tonemap pass
    float3 sunWorld = F3Add(g_Camera.position, F3MulF(dir, 100.0f));
    v128f clip = Vec3Transform(Vec3Load(&sunWorld.x), viewProj.r);
    float w = VecGetW(clip);
    float facing = F3Dot(g_Camera.front, dir);
    if (facing <= -0.2f) {
        *intensity = 0.0f;
        return (float2){ -10.0f, -10.0f };
    }

    if (w <= 0.0001f) w = 0.0001f;
    v128f ndcV = VecDiv(clip, VecSet1(w));
    float ndcX = VecGetX(ndcV);
    float ndcY = VecGetY(ndcV);
    *intensity *= Saturatef32((facing + 0.2f) / 0.7f);
    *intensity *= Saturatef32(dir.y / 0.17f); // fades out at the horizon, so the sun / moon swap is invisible
    *intensity *= (1.0f - SmoothStep(0.5f, 0.9f, g_RenderSettings.cloudCoverage)) * (1.0f - Saturatef32(g_RenderSettings.fogginess));
    return (float2){ Clampf32(ndcX * 0.5f + 0.5f, -0.5f, 1.5f), Clampf32(0.5f - ndcY * 0.5f, -0.5f, 1.5f) };
}

static u32 BloomMipSize(u32 size, u32 mip)
{
    return Maxu32(size >> mip, 1u);
}

static SDL_GPUTexture* BloomDownsampleTexture(WindowState* winstate, u32 mip) {
    return winstate->tex_bloom_downsample[mip];
}

static SDL_GPUTexture* BloomUpsampleTexture(WindowState* winstate, u32 mip) {
    return winstate->tex_bloom_upsample[mip];
}

static bool PostSPDNeeded(void)
{
    return g_RenderSettings.enableBloom || g_RenderSettings.enableAutoExposure || g_RenderSettings.enableDOF;
}

static SDL_GPUTexture* DOFFarTexture(WindowState* winstate)
{
    return winstate->bloom_mip_count > 1u ? winstate->tex_bloom_downsample[0] : winstate->tex_dof_far;
}

static f32 DOFMaxRadius(void)
{
    return Clampf32(g_RenderSettings.dofMaxRadius, 0.0f, DOF_MAX_RADIUS);
}

void DispatchAutoExposureAdaptCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    bool autoExposure = g_RenderSettings.enableAutoExposure;
    bool dof = g_RenderSettings.enableDOF;
    if (!autoExposure && !dof) return;
    if (!winstate->buf_lum_partial || !winstate->tex_hiz_depth || !g_RenderState.exposureBuffer) {
        AX_WARN("Auto exposure resources are not ready");
        return;
    }
    CHECK_CREATE(g_Compute[Compute_AutoExposureAdapt], "Auto Exposure Adapt Compute Pipeline");

    struct {
        u32 numGroups;
        f32 invPixelCount;
        f32 deltaTime;
        f32 targetKey;
        f32 adaptSpeed;
        f32 minExposure;
        f32 maxExposure;
        u32 autoExposureEnabled;
        u32 dofEnabled;
        u32 dofAutoFocus;
        f32 dofManualFocus;
        f32 dofFocusSpeed;
        f32 dofCocNumerator;
        f32 dofFocalMm;
        f32 depthA;
        f32 depthB;
    } params = {0};

    // PostSPD sums every texel of its 2x mip 0 area, odd edge columns/rows are skipped there too
    u32 sumWidth  = Maxu32(width  / 2u, 1u) * 2u;
    u32 sumHeight = Maxu32(height / 2u, 1u) * 2u;
    params.numGroups     = Minu32(((width + 63u) / 64u) * ((height + 63u) / 64u), POST_SPD_MAX_GROUPS);
    params.invPixelCount = 1.0f / (f32)(sumWidth * sumHeight);
    params.deltaTime     = Clampf32(GetDeltaTime(), 0.0f, 0.25f);
    params.targetKey     = Maxf32(g_RenderSettings.autoExposureKey, 0.001f);
    params.adaptSpeed    = Maxf32(g_RenderSettings.autoExposureSpeed, 0.0f);
    params.minExposure   = Maxf32(g_RenderSettings.autoExposureMin, 0.001f);
    params.maxExposure   = Maxf32(g_RenderSettings.autoExposureMax, params.minExposure);
    f32 day = GetDayFactor();
    params.targetKey    *= Lerpf32(0.35f, 1.0f, day);
    params.maxExposure   = Maxf32(Lerpf32(Minf32(params.maxExposure, 1.5f), params.maxExposure, day), params.minExposure);
    params.autoExposureEnabled = autoExposure ? 1u : 0u;

    // Thin lens CoC on a 36x24 sensor: c_mm = f^2 / (N * (S - f)) * (z - S) / z. The sensor height maps
    // to the render height, so half res pixels per mm = height / 2 / 24. With reversed-Z
    // (z = B / (depth + A), A and B from the projection) the shader turns this into depth * scale + bias.
    f32 focalMm = Clampf32(g_RenderSettings.dofFocalLength, 8.0f, 600.0f);
    f32 fStop   = Maxf32(g_RenderSettings.dofFStop, 0.5f);
    params.dofEnabled      = dof ? 1u : 0u;
    params.dofAutoFocus    = g_RenderSettings.dofAutoFocus ? 1u : 0u;
    params.dofManualFocus  = Maxf32(g_RenderSettings.dofFocusDistance, 0.05f);
    params.dofFocusSpeed   = Maxf32(g_RenderSettings.dofFocusSpeed, 0.0f);
    params.dofCocNumerator = focalMm * focalMm / fStop * ((f32)height * 0.5f / 24.0f);
    params.dofFocalMm      = focalMm;
    params.depthA          = g_Camera.projection.m[2][2];
    params.depthB          = Maxf32(g_Camera.projection.m[3][2], 1e-6f);

    SDL_PushGPUDebugGroup(cmd, "auto_exposure");
    SDL_GPUStorageBufferReadWriteBinding exposureBinding = { .buffer = g_RenderState.exposureBuffer };
    SDL_GPUTextureSamplerBinding depthBinding = { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &exposureBinding, 1);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_AutoExposureAdapt]);
    SDL_BindGPUComputeSamplers(pass, 0, &depthBinding, 1);
    SDL_BindGPUComputeStorageBuffers(pass, 0, &winstate->buf_lum_partial, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, 1, 1, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

void DispatchPostSPDCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    if (!PostSPDNeeded()) return;
    if (!winstate->tex_scene || !winstate->tex_hiz_depth || !BloomDownsampleTexture(winstate, 0u) || winstate->bloom_mip_count == 0u) {
        AX_WARN("Post SPD resources are not ready");
        return;
    }
    if (!winstate->buf_bloom_spd_counter || !winstate->buf_lum_partial || !winstate->buf_dof_tile || !g_RenderState.exposureBuffer) {
        AX_WARN("Post SPD buffers are not ready");
        return;
    }
    CHECK_CREATE(g_Compute[Compute_PostSPD], "Post SPD Compute Pipeline");

    u32 dispatchX = (width + 63u) / 64u;
    u32 dispatchY = (height + 63u) / 64u;
    if (dispatchX * dispatchY > POST_SPD_MAX_GROUPS) {
        AX_WARN("Post SPD: %ux%u render exceeds POST_SPD_MAX_GROUPS", width, height);
        return;
    }

    struct {
        f32 invInputSize[2];
        u32 mip0Size[2];
        u32 mips;
        u32 numWorkGroups;
        f32 threshold;
        f32 knee;
        f32 clampValue;
        u32 dispatchX;
        u32 dofEnabled;
        f32 dofMaxRadius;
        u32 dofTiles[2];
        u32 padding0[2];
    } spdParams = {0};

    spdParams.invInputSize[0] = 1.0f / Maxf32((f32)width, 1.0f);
    spdParams.invInputSize[1] = 1.0f / Maxf32((f32)height, 1.0f);
    spdParams.mip0Size[0]     = winstate->bloom_width;
    spdParams.mip0Size[1]     = winstate->bloom_height;
    // without bloom only mip 0 is stored, the luminance sums and the dof prefilter still need every source texel
    spdParams.mips            = g_RenderSettings.enableBloom ? Minu32(winstate->bloom_mip_count, BLOOM_MAX_MIPS) : 1u;
    spdParams.numWorkGroups   = dispatchX * dispatchY;
    spdParams.threshold       = Maxf32(g_RenderSettings.bloomThreshold, 0.0f);
    spdParams.knee            = Maxf32(g_RenderSettings.bloomKnee, 0.0001f);
    spdParams.clampValue      = Maxf32(g_RenderSettings.bloomClamp, 1.0f);
    spdParams.dispatchX       = dispatchX;
    spdParams.dofEnabled      = g_RenderSettings.enableDOF ? 1u : 0u;
    spdParams.dofMaxRadius    = DOFMaxRadius();
    spdParams.dofTiles[0]     = winstate->dof_tiles_x;
    spdParams.dofTiles[1]     = winstate->dof_tiles_y;

    // 8 fixed UAV slots: Mip0..Mip6 then the DOF half res target. Bloom slots past bloom_mip_count
    // are padded with dedicated 1x1 dummy textures (never written, SPD's own mip-count gate stops
    // before them) — padding with a *repeated* real mip texture would bind the same VkImage at
    // multiple UAV slots in one pass, which desyncs SDL_GPU's per-texture layout tracker.
    SDL_GPUStorageTextureReadWriteBinding spdTextures[8] = {0};
    for (u32 i = 0; i < BLOOM_MAX_MIPS; i++)
    {
        spdTextures[i].texture = (i < winstate->bloom_mip_count) ? BloomDownsampleTexture(winstate, i) : winstate->tex_bloom_spd_dummy[i];
        if (!spdTextures[i].texture) {
            AX_WARN("Post SPD bloom mip texture is not ready");
            return;
        }
    }
    // unused slot without DOF, any storage texture will do
    UpdateHalfHDRTexture();
    spdTextures[BLOOM_MAX_MIPS].texture = winstate->tex_ssr ? winstate->tex_ssr : winstate->tex_bloom_spd_dummy[BLOOM_MAX_MIPS];

    SDL_GPUStorageBufferReadWriteBinding spdBuffers[] = {
        { .buffer = winstate->buf_bloom_spd_counter },
        { .buffer = winstate->buf_lum_partial },
        { .buffer = winstate->buf_dof_tile },
#ifdef IS_WEB
        { .buffer = winstate->buf_spd_mip5 }, // u11 Mip5Buffer
#endif
    };
    SDL_GPUTextureSamplerBinding sources[2] = {
        { .texture = winstate->tex_scene,     .sampler = g_RenderState.sampler },
        { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler }
    };

    SDL_PushGPUDebugGroup(cmd, "post_spd");
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, spdTextures, SDL_arraysize(spdTextures), spdBuffers, SDL_arraysize(spdBuffers));
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_PostSPD]);
    SDL_BindGPUComputeSamplers(pass, 0, sources, SDL_arraysize(sources));
    SDL_BindGPUComputeStorageBuffers(pass, 0, &g_RenderState.exposureBuffer, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &spdParams, sizeof(spdParams));
    SDL_DispatchGPUCompute(pass, dispatchX, dispatchY, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

void DispatchBloomUpsampleCompute(SDL_GPUCommandBuffer* cmd)
{
    WindowState* winstate = &g_WindowState;
    if (!g_RenderSettings.enableBloom || winstate->bloom_mip_count <= 1u) return;
    CHECK_CREATE(g_Compute[Compute_BloomUpsample], "Bloom Upsample Compute Pipeline");

    struct {
        f32 lowTexelSize[2];
        u32 outputSize[2];
    } upParams = {0};

    SDL_PushGPUDebugGroup(cmd, "bloom_upsample");
    SDL_GPUStorageTextureReadWriteBinding output = {0};
    for (u32 mip = winstate->bloom_mip_count - 1u; mip > 0u; mip--)
    {
        u32 outMip = mip - 1u;
        u32 lowWidth  = BloomMipSize(winstate->bloom_width, mip);
        u32 lowHeight = BloomMipSize(winstate->bloom_height, mip);
        upParams.outputSize[0] = BloomMipSize(winstate->bloom_width, outMip);
        upParams.outputSize[1] = BloomMipSize(winstate->bloom_height, outMip);
        upParams.lowTexelSize[0] = 1.0f / (f32)lowWidth;
        upParams.lowTexelSize[1] = 1.0f / (f32)lowHeight;

        output.texture = BloomUpsampleTexture(winstate, outMip);
        if (!output.texture) {
            AX_WARN("Bloom upsample mip texture is not ready");
            break;
        }
        output.mip_level = 0;
        output.cycle = false;
        SDL_GPUTextureSamplerBinding inputs[2] = {
            { .texture = (mip == winstate->bloom_mip_count - 1u) ? BloomDownsampleTexture(winstate, mip) : BloomUpsampleTexture(winstate, mip), .sampler = g_RenderState.hiZSampler },
            { .texture = BloomDownsampleTexture(winstate, outMip), .sampler = g_RenderState.hiZSampler }
        };
        if (!inputs[0].texture || !inputs[1].texture) {
            AX_WARN("Bloom upsample source texture is not ready");
            break;
        }
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &output, 1, NULL, 0);
        SDL_BindGPUComputePipeline(pass, g_Compute[Compute_BloomUpsample]);
        SDL_BindGPUComputeSamplers(pass, 0, inputs, SDL_arraysize(inputs));
        SDL_PushGPUComputeUniformData(cmd, 0, &upParams, sizeof(upParams));
        SDL_DispatchGPUCompute(pass, (upParams.outputSize[0] + 7u) / 8u, (upParams.outputSize[1] + 7u) / 8u, 1);
        SDL_EndGPUComputePass(pass);
    }
    SDL_PopGPUDebugGroup(cmd);
}

void DispatchDOFCompute(SDL_GPUCommandBuffer* cmd)
{
    WindowState* winstate = &g_WindowState;
    bool dof = g_RenderSettings.enableDOF;
    UpdateOptionalTexture(&winstate->tex_dof_far, dof && winstate->bloom_mip_count <= 1u, winstate->bloom_width, winstate->bloom_height,
                          TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, 1u, "DOF Far Texture");
    UpdateOptionalTexture(&winstate->tex_dof_near, dof, winstate->bloom_width, winstate->bloom_height,
                          TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE, 1u, "DOF Near Texture");
    if (!dof) return;
    if (!winstate->tex_ssr || !winstate->buf_dof_tile || !DOFFarTexture(winstate) || !winstate->tex_dof_near) {
        AX_WARN("DOF resources are not ready");
        return;
    }
    CHECK_CREATE(g_Compute[Compute_DOFGather], "DOF Gather Compute Pipeline");

    u32 halfW = winstate->bloom_width;
    u32 halfH = winstate->bloom_height;
    u32 tilesX = winstate->dof_tiles_x;
    u32 tilesY = winstate->dof_tiles_y;
    struct {
        u32 halfSize[2];
        f32 invHalfSize[2];
        u32 tileCount[2];
        u32 ringCount;
        f32 padding0;
    } gatherParams = {
        { halfW, halfH },
        { 1.0f / (f32)halfW, 1.0f / (f32)halfH },
        { tilesX, tilesY },
        g_RenderSettings.dofQuality == 0u ? 2u : 3u,
        0.0f
    };
    SDL_PushGPUDebugGroup(cmd, "dof_gather");
    // one 8x8 workgroup per tile, the tile maxima come from PostSPD (LDS atomics there, no tile pass)
    SDL_GPUStorageTextureReadWriteBinding gatherOutputs[2] = {
        { .texture = DOFFarTexture(winstate) },
        { .texture = winstate->tex_dof_near }
    };
    SDL_GPUTextureSamplerBinding halfBinding = { .texture = winstate->tex_ssr, .sampler = g_RenderState.linearClampSampler };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, gatherOutputs, SDL_arraysize(gatherOutputs), NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_DOFGather]);
    SDL_BindGPUComputeSamplers(pass, 0, &halfBinding, 1);
    SDL_BindGPUComputeStorageBuffers(pass, 0, &winstate->buf_dof_tile, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &gatherParams, sizeof(gatherParams));
    SDL_DispatchGPUCompute(pass, tilesX, tilesY, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

// SkyParams cbuffer of SkyCompositeCompute, SkyPanoramaCompute and SkyEnvironmentCompute
typedef struct SkyParams_
{
    u32 outputSize[2];
    f32 time;
    f32 cloudTime;
    mat4x4 invViewProj;
    f32 cameraPosition[4];
    f32 sunDirection[4];
    f32 fogColorDensity[4];
    f32 fogParams[4];
    f32 weather[4];
} SkyParams;

static SkyParams MakeSkyParams(u32 width, u32 height)
{
    SkyParams params = {0};
    float3 sunDir = GetSkySunDirection();
    params.outputSize[0] = width;
    params.outputSize[1] = height;
    params.cloudTime = TimeSinceStartup();
    params.time = params.cloudTime;
    // camera relative: with the translation in the matrix, float precision far from the origin shakes the sun and moon
    mat4x4 viewRotation = g_Camera.view;
    viewRotation.r[3] = VecSetR(0.0f, 0.0f, 0.0f, 1.0f);
    params.invViewProj = M44Inverse(M44Multiply(viewRotation, g_Camera.projection));
    params.cameraPosition[0] = g_Camera.position.x;
    params.cameraPosition[1] = g_Camera.position.y;
    params.cameraPosition[2] = g_Camera.position.z;
    params.sunDirection[0] = sunDir.x;
    params.sunDirection[1] = sunDir.y;
    params.sunDirection[2] = sunDir.z;
    params.sunDirection[3] = GetSkyHourAngle();
    GetFogParams(params.fogColorDensity, params.fogParams, params.weather);
    return params;
}

#define SKY_ENV_UPDATE_FRAMES 4u        // cloud drift is slow, a refresh every few frames keeps up with it
#define SKY_ENV_SUN_COS_CHANGE 0.99995f // ~0.6 degrees of sun movement forces a refresh (fast time of day)
#define SKY_ENV_WEATHER_CHANGE 0.01f    // cloud coverage or fogginess change that forces a refresh

// what the last sky environment was built from, a large enough change rebuilds it at once
static struct
{
    SDL_GPUTexture* texture; // the environment it was written into, a recreated texture is empty
    float3 sunDirection;
    f32    weather[2];       // cloud coverage, fogginess
    u32    framesSince;
} gSkyEnvState;

static bool SkyEnvironmentNeedsUpdate(void)
{
    float3 sun = GetSkySunDirection();
    f32 fogColorDensity[4], fogParams[4], weather[4];
    GetFogParams(fogColorDensity, fogParams, weather);
    bool stale = gSkyEnvState.texture != g_RenderState.skyEnvironment ||
                 ++gSkyEnvState.framesSince >= SKY_ENV_UPDATE_FRAMES ||
                 F3Dot(sun, gSkyEnvState.sunDirection) < SKY_ENV_SUN_COS_CHANGE ||
                 Absf32(weather[0] - gSkyEnvState.weather[0]) > SKY_ENV_WEATHER_CHANGE ||
                 Absf32(weather[1] - gSkyEnvState.weather[1]) > SKY_ENV_WEATHER_CHANGE;
    if (!stale) return false;
    gSkyEnvState.texture      = g_RenderState.skyEnvironment;
    gSkyEnvState.sunDirection = sun;
    gSkyEnvState.weather[0]   = weather[0];
    gSkyEnvState.weather[1]   = weather[1];
    gSkyEnvState.framesSince  = 0u;
    return true;
}

// Sky image based lighting: 128x64 sky + 4 blur mips in one dispatch, then a 32x16 cosine convolution
// of mip 2. rebuilt every SKY_ENV_UPDATE_FRAMES frames, or at once when the sun or the weather moved,
// so clouds, weather and time of day stay in sync with the visible sky
void DispatchSkyEnvironmentCompute(SDL_GPUCommandBuffer* cmd)
{
    SDL_GPUTexture* env = g_RenderState.skyEnvironment;
    SDL_GPUTexture* irradiance = g_RenderState.skyIrradiance;
    SDL_GPUTexture* source = g_RenderState.envFilterSource;
    if (!env || !irradiance || !source || !g_RenderState.skyNoise3D) {
        AX_WARN("Sky environment resources are not ready");
        return;
    }
    if (!g_Compute[Compute_SkyEnvironment] || !g_Compute[Compute_SkyIrradiance] || !g_Compute[Compute_EnvironmentPrefilter]) {
        AX_WARN("Sky environment compute pipelines are missing");
        return;
    }
    if (!SkyEnvironmentNeedsUpdate()) return; // expected most frames, the textures keep the last build
    STATIC_ASSERT(SKY_ENV_MIP_COUNT == 5u, "SkyEnvironmentCompute.hlsl binds OutputMip0..4, update it with SKY_ENV_MIP_COUNT");
    const u32 tile = 1u << (SKY_ENV_MIP_COUNT - 1u);
    STATIC_ASSERT(SKY_ENV_WIDTH % (1u << (SKY_ENV_MIP_COUNT - 1u)) == 0u && SKY_ENV_HEIGHT % (1u << (SKY_ENV_MIP_COUNT - 1u)) == 0u,
                  "the sky environment is reduced in whole 16x16 tiles");

    // the camera only matters for the cloud parallax, the environment is per direction
    SkyParams params = MakeSkyParams(SKY_ENV_WIDTH, SKY_ENV_HEIGHT);
    SDL_GPUStorageTextureReadWriteBinding envOutputs[SKY_ENV_MIP_COUNT];
    for (u32 mip = 0; mip < SKY_ENV_MIP_COUNT; mip++)
        envOutputs[mip] = (SDL_GPUStorageTextureReadWriteBinding){ .texture = source, .mip_level = mip, .layer = 0 };
    SDL_GPUTextureSamplerBinding noise = { .texture = g_RenderState.skyNoise3D, .sampler = g_RenderState.sampler };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, envOutputs, SKY_ENV_MIP_COUNT, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_SkyEnvironment]);
    SDL_BindGPUComputeSamplers(pass, 0, &noise, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, SKY_ENV_WIDTH / tile, SKY_ENV_HEIGHT / tile, 1);
    SDL_EndGPUComputePass(pass);

    FilterEnvironment(cmd, env, irradiance, 0u);
}

void FilterEnvironment(SDL_GPUCommandBuffer* cmd, SDL_GPUTexture* environment, SDL_GPUTexture* irradiance, u32 layer)
{
    STATIC_ASSERT(SKY_ENV_MIP_COUNT == 5u, "EnvironmentPrefilterCompute.hlsl binds OutputMip0..4");
    SDL_GPUTextureSamplerBinding source = { .texture = g_RenderState.envFilterSource, .sampler = g_RenderState.skyEnvSampler };

    // one thread per texel of the destination chain, every mip in one dispatch
    u32 texels = 0u;
    SDL_GPUStorageTextureReadWriteBinding outputs[SKY_ENV_MIP_COUNT];
    for (u32 mip = 0; mip < SKY_ENV_MIP_COUNT; mip++)
    {
        texels += (SKY_ENV_WIDTH >> mip) * (SKY_ENV_HEIGHT >> mip);
        outputs[mip] = (SDL_GPUStorageTextureReadWriteBinding){ .texture = environment, .mip_level = mip, .layer = layer };
    }
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, outputs, SKY_ENV_MIP_COUNT, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_EnvironmentPrefilter]);
    SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
    SDL_DispatchGPUCompute(pass, (texels + 63u) / 64u, 1, 1);
    SDL_EndGPUComputePass(pass);

    SDL_GPUStorageTextureReadWriteBinding irradianceOutput = { .texture = irradiance, .mip_level = 0, .layer = layer };
    pass = SDL_BeginGPUComputePass(cmd, &irradianceOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_SkyIrradiance]);
    SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
    SDL_DispatchGPUCompute(pass, (SKY_IRRADIANCE_WIDTH + 7u) / 8u, (SKY_IRRADIANCE_HEIGHT + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
}

void DispatchSkyCompositeCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    if (!winstate->tex_color || !winstate->tex_scene || !winstate->tex_hiz_depth || !g_RenderState.skyNoise3D) {
        AX_WARN("Sky composite resources are not ready");
        return;
    }
    CHECK_CREATE(g_Compute[Compute_SkyComposite], "Sky Composite Compute Pipeline");

    SkyParams params = MakeSkyParams(width, height);

    SDL_PushGPUDebugGroup(cmd, "sky_composite");
#ifdef IS_MOBILE
    // sky and clouds per direction into the small panorama, the composite takes one tap per pixel from it
    // instead of the cloud noise octaves at full resolution (~512x256 vs the whole screen)
    SDL_GPUTexture* skyTexture = g_RenderState.skyPanorama;
    if (!skyTexture || !g_Compute[Compute_SkyPanorama]) {
        AX_WARN("Sky panorama resources are not ready");
        SDL_PopGPUDebugGroup(cmd);
        return;
    }
    {
        params.outputSize[0] = SKY_PANORAMA_WIDTH;
        params.outputSize[1] = SKY_PANORAMA_HEIGHT;
        SDL_GPUStorageTextureReadWriteBinding panoTarget = { .texture = skyTexture };
        SDL_GPUTextureSamplerBinding noise = { .texture = g_RenderState.skyNoise3D, .sampler = g_RenderState.sampler };
        SDL_GPUComputePass* panoPass = SDL_BeginGPUComputePass(cmd, &panoTarget, 1, NULL, 0);
        SDL_BindGPUComputePipeline(panoPass, g_Compute[Compute_SkyPanorama]);
        SDL_BindGPUComputeSamplers(panoPass, 0, &noise, 1);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(panoPass, (SKY_PANORAMA_WIDTH + 7u) / 8u, (SKY_PANORAMA_HEIGHT + 7u) / 8u, 1);
        SDL_EndGPUComputePass(panoPass);
        params.outputSize[0] = width;
        params.outputSize[1] = height;
    }
#else
    SDL_GPUTexture* skyTexture = g_RenderState.skyNoise3D;
#endif

    SDL_GPUStorageTextureReadWriteBinding rwTexture = { .texture = winstate->tex_scene, .mip_level = 0, .layer = 0 };
    SDL_GPUTextureSamplerBinding inputs[3] = {
        { .texture = winstate->tex_color,     .sampler = g_RenderState.sampler },
        { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler },
        { .texture = skyTexture,              .sampler = g_RenderState.sampler }
    };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &rwTexture, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_SkyComposite]);
    SDL_BindGPUComputeSamplers(pass, 0, inputs, SDL_arraysize(inputs));
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

bool DispatchGodRaysCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj)
{
    WindowState* winstate = &g_WindowState;
    f32 intensity = g_RenderSettings.godRayIntensity;
    f32 samples = Clampf32(g_RenderSettings.godRaySamples, 0.0f, 128.0f);
    float2 sunPos = GetGodRaySunPos(viewProj, &intensity);
    if (samples < 1.0f || intensity <= 0.0f) return false;
    if (sunPos.x < -0.5f || sunPos.x > 1.5f || sunPos.y < -0.5f || sunPos.y > 1.5f) return false;
    if (!winstate->tex_hbao || !winstate->tex_hiz_depth) return false;
    CHECK_CREATE(g_Compute[Compute_GodRay], "God Ray Compute Pipeline");

    u32 w = Maxu32(winstate->render_width  / 2u, 1u);
    u32 h = Maxu32(winstate->render_height / 2u, 1u);
    struct {
        u32 outputSize[2];
        f32 sunPos[2];
        f32 godRayIntensity;
        f32 godRaySamples;
        f32 padding0[2];
    } params = { { w, h }, { sunPos.x, sunPos.y }, intensity, samples, { 0.0f, 0.0f } };

    SDL_PushGPUDebugGroup(cmd, "god_rays");
    SDL_GPUStorageTextureReadWriteBinding rwTexture = { .texture = winstate->tex_hbao, .mip_level = 0, .layer = 0 };
    SDL_GPUTextureSamplerBinding depthBinding = { .texture = winstate->tex_hiz_depth, .sampler = g_RenderState.hiZSampler };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &rwTexture, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_GodRay]);
    SDL_BindGPUComputeSamplers(pass, 0, &depthBinding, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (w + 7u) / 8u, (h + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
    return true;
}

// radical inverse base 2, the per frame slice jitter of the froxel samples
static f32 FroxelHalton2(u32 index)
{
    f32 result = 0.0f;
    f32 fraction = 0.5f;
    for (; index > 0u; index >>= 1u, fraction *= 0.5f)
        result += fraction * (f32)(index & 1u);
    return result;
}

bool DispatchVolumetricFogCompute(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj)
{
    WindowState* winstate = &g_WindowState;
    if (!g_RenderSettings.enableVolumetricFog || !g_RenderSettings.enableHeightFog) {
        winstate->froxel_history_valid = false;
        return false;
    }
    if (!winstate->tex_froxel_scatter[0] || !winstate->tex_froxel_scatter[1] || !winstate->tex_froxel_integrated ||
        !winstate->tex_shadow_color || !g_RenderState.shadowCascadeBuffer || !g_RenderState.lightBuffer ||
        !g_RenderState.pointShadowMatrixBuffer || !g_RenderState.spotShadowMatrixBuffer || !g_RenderState.skyNoise3D) {
        AX_WARN("Volumetric fog resources are not ready");
        winstate->froxel_history_valid = false;
        return false;
    }
    CHECK_CREATE(g_Compute[Compute_FroxelInject], "Froxel Inject Compute Pipeline");
    CHECK_CREATE(g_Compute[Compute_FroxelIntegrate], "Froxel Integrate Compute Pipeline");

    u32 current = winstate->froxel_frame & 1u;
    SDL_GPUTexture* scatter = winstate->tex_froxel_scatter[current];
    SDL_GPUTexture* history = winstate->tex_froxel_scatter[current ^ 1u];
    mat4x4 invViewProj = M44Inverse(viewProj);
    float3 lightDir = GetRenderSunDirection();
    float3 skySunDir = GetSkySunDirection();

    struct {
        mat4x4 invViewProj;
        mat4x4 prevViewProj;
        f32 cameraPosition[4];
        f32 cameraForward[4];
        f32 prevCameraPosition[4];
        f32 prevCameraForward[4];
        f32 lightDirection[4];
        f32 sunColor[4];
        f32 sunDirection[4];
        f32 fogColorDensity[4];
        f32 fogParams[4];
        f32 weather[4];
        f32 noiseParams[4];
        f32 noiseAmount[4];
        u32 numLights;
        u32 frame;
        f32 padding0[2];
    } injectParams = {0};
    injectParams.invViewProj = invViewProj;
    injectParams.prevViewProj = winstate->froxel_prev_view_proj;
    injectParams.cameraPosition[0] = g_Camera.position.x;
    injectParams.cameraPosition[1] = g_Camera.position.y;
    injectParams.cameraPosition[2] = g_Camera.position.z;
    injectParams.cameraPosition[3] = FroxelHalton2((winstate->froxel_frame & 7u) + 1u) - 0.5f;
    injectParams.cameraForward[0] = g_Camera.front.x;
    injectParams.cameraForward[1] = g_Camera.front.y;
    injectParams.cameraForward[2] = g_Camera.front.z;
    injectParams.cameraForward[3] = winstate->froxel_history_valid ? 1.0f : 0.0f;
    for (u32 i = 0; i < 4u; i++)
    {
        injectParams.prevCameraPosition[i] = winstate->froxel_prev_camera[i];
        injectParams.prevCameraForward[i]  = winstate->froxel_prev_forward[i];
    }
    injectParams.lightDirection[0] = lightDir.x;
    injectParams.lightDirection[1] = lightDir.y;
    injectParams.lightDirection[2] = lightDir.z;
    injectParams.lightDirection[3] = Clampf32(g_RenderSettings.volumetricAnisotropy, 0.0f, 0.95f);
    GetRenderSunLight(injectParams.sunColor);
    f32 volumetricSunScale = GetVolumetricSunScale();
    for (u32 i = 0; i < 3u; i++)
        injectParams.sunColor[i] *= volumetricSunScale;
    injectParams.sunColor[3] = Maxf32(g_RenderSettings.volumetricLightScale, 0.0f);
    injectParams.sunDirection[0] = skySunDir.x;
    injectParams.sunDirection[1] = skySunDir.y;
    injectParams.sunDirection[2] = skySunDir.z;
    GetFogParams(injectParams.fogColorDensity, injectParams.fogParams, injectParams.weather);
    // the noise drifts with a fixed breeze, accumulated so changing the speed does not jump
    static f32 s_noiseTime = -1.0f;
    static f32 s_noiseDrift = 0.0f;
    f32 now = TimeSinceStartup();
    if (s_noiseTime >= 0.0f)
        s_noiseDrift += Clampf32(now - s_noiseTime, 0.0f, 0.1f) * g_RenderSettings.volumetricNoiseSpeed;
    s_noiseTime = now;
    f32 invNoiseSize = 1.0f / Maxf32(g_RenderSettings.volumetricNoiseSize, 0.5f);
    injectParams.noiseParams[0] = -s_noiseDrift * 0.92f * invNoiseSize;
    injectParams.noiseParams[1] = -s_noiseDrift * 0.08f * invNoiseSize;
    injectParams.noiseParams[2] = -s_noiseDrift * 0.38f * invNoiseSize;
    injectParams.noiseParams[3] = invNoiseSize;
    injectParams.noiseAmount[0] = Saturatef32(g_RenderSettings.volumetricNoiseAmount);
    injectParams.numLights = g_RenderSettings.enableLocalLights ? g_RenderState.numLights : 0u;
    injectParams.frame = winstate->froxel_frame;

    // the ping-pong volumes keep their contents, cycling would throw the history away
    SDL_GPUStorageTextureReadWriteBinding scatterOutput = { .texture = scatter };
    SDL_GPUTextureSamplerBinding injectInputs[6] = {
        { .texture = winstate->tex_shadow_color,       .sampler = g_RenderState.shadowSampler },
        { .texture = winstate->tex_point_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = winstate->tex_spot_shadow_color,  .sampler = g_RenderState.shadowSampler },
        { .texture = history,                          .sampler = g_RenderState.linearClampSampler },
        { .texture = g_RenderState.skyNoise3D,         .sampler = g_RenderState.sampler },
        { .texture = g_RenderState.distantShadowColor, .sampler = g_RenderState.shadowSampler }
    };
    SDL_GPUBuffer* injectBuffers[6] = {
        g_RenderState.lightBuffer,
        g_RenderState.pointShadowMatrixBuffer,
        g_RenderState.spotShadowMatrixBuffer,
        g_RenderState.shadowCascadeBuffer,
        g_RenderState.lightGridBuffer,  // light clusters of BuildLightGridCompute
        g_RenderState.lightIndexBuffer
    };
    SDL_PushGPUDebugGroup(cmd, "volumetric_fog");
    SDL_PushGPUDebugGroup(cmd, "froxel_inject");
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &scatterOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_FroxelInject]);
    SDL_BindGPUComputeSamplers(pass, 0, injectInputs, SDL_arraysize(injectInputs));
    SDL_BindGPUComputeStorageBuffers(pass, 0, injectBuffers, SDL_arraysize(injectBuffers));
    SDL_PushGPUComputeUniformData(cmd, 0, &injectParams, sizeof(injectParams));
    SDL_DispatchGPUCompute(pass, (FROXEL_X + FROXEL_GROUP_SIZE - 1u) / FROXEL_GROUP_SIZE,
                                 (FROXEL_Y + FROXEL_GROUP_SIZE - 1u) / FROXEL_GROUP_SIZE,
                                 (FROXEL_Z + FROXEL_GROUP_SIZE - 1u) / FROXEL_GROUP_SIZE);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);

    struct {
        mat4x4 invViewProj;
        f32 cameraPosition[4];
        f32 cameraForward[4];
    } integrateParams = {0};
    integrateParams.invViewProj = invViewProj;
    MemCopy(integrateParams.cameraPosition, injectParams.cameraPosition, sizeof(integrateParams.cameraPosition));
    MemCopy(integrateParams.cameraForward, injectParams.cameraForward, sizeof(integrateParams.cameraForward));

    SDL_GPUStorageTextureReadWriteBinding integratedOutput = { .texture = winstate->tex_froxel_integrated };
    SDL_GPUTextureSamplerBinding scatterInput = { .texture = scatter, .sampler = g_RenderState.linearClampSampler };
    SDL_PushGPUDebugGroup(cmd, "froxel_integrate");
    pass = SDL_BeginGPUComputePass(cmd, &integratedOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_FroxelIntegrate]);
    SDL_BindGPUComputeSamplers(pass, 0, &scatterInput, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &integrateParams, sizeof(integrateParams));
    SDL_DispatchGPUCompute(pass, (FROXEL_X + 7u) / 8u, (FROXEL_Y + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);

    SDL_PopGPUDebugGroup(cmd);
    winstate->froxel_prev_view_proj  = viewProj;
    winstate->froxel_prev_camera[0]  = g_Camera.position.x;
    winstate->froxel_prev_camera[1]  = g_Camera.position.y;
    winstate->froxel_prev_camera[2]  = g_Camera.position.z;
    winstate->froxel_prev_forward[0] = g_Camera.front.x;
    winstate->froxel_prev_forward[1] = g_Camera.front.y;
    winstate->froxel_prev_forward[2] = g_Camera.front.z;
    winstate->froxel_history_valid   = true;
    winstate->froxel_frame++;
    return true;
}

void DispatchTonemapCompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height, mat4x4 viewProj, u32 tilesX, bool tileHeatEnabled, bool godRaysReady, bool volumetricReady)
{
    WindowState* winstate       = &g_WindowState;
    SDL_GPUTexture* source      = winstate->tex_scene; 
    SDL_GPUTexture* depth       = winstate->tex_hiz_depth; 
    SDL_GPUTexture* bloom       = (winstate->bloom_mip_count > 1u) ? winstate->tex_bloom_pong : winstate->tex_bloom_ping;
    bool bloomReady             = bloom != NULL;
    if (!bloom) bloom = source;
    SDL_GPUTexture* destination = winstate->tex_post;
    CHECK_CREATE(g_Compute[Compute_Tonemap], "Tonemap Compute Pipeline");
    SDL_PushGPUDebugGroup(cmd, "tonemap");
    SDL_GPUStorageTextureReadWriteBinding rwTexture = {
        .texture = destination,
        .mip_level = 0,
        .layer = 0
    };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &rwTexture, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_Tonemap]);
    bool dofReady = g_RenderSettings.enableDOF && DOFFarTexture(winstate) && winstate->tex_dof_near && g_RenderState.exposureBuffer;
    SDL_GPUTexture* cover = Particles_CoverTexture();
    SDL_GPUTextureSamplerBinding inputs[8] = {
        { .texture = source, .sampler = g_RenderState.sampler },
        { .texture = depth, .sampler = g_RenderState.hiZSampler },
        { .texture = bloom, .sampler = g_RenderState.sampler },
        { .texture = winstate->tex_hbao ? winstate->tex_hbao : source, .sampler = g_RenderState.sampler },
        { .texture = dofReady ? DOFFarTexture(winstate) : source, .sampler = g_RenderState.linearClampSampler },
        { .texture = dofReady ? winstate->tex_dof_near : source, .sampler = g_RenderState.linearClampSampler },
        { .texture = winstate->tex_froxel_integrated, .sampler = g_RenderState.linearClampSampler }, // 3D slot, always the froxel volume
        { .texture = cover ? cover : source, .sampler = g_RenderState.linearClampSampler }
    };
    SDL_BindGPUComputeSamplers(pass, 0, inputs, SDL_arraysize(inputs));
    SDL_GPUBuffer* storageBuffers[2] = { g_RenderState.lightGridBuffer, g_RenderState.exposureBuffer };
    SDL_BindGPUComputeStorageBuffers(pass, 0, storageBuffers, SDL_arraysize(storageBuffers));

    struct {
        u32 outputSize[2];
        f32 exposure;
        f32 gamma;
        f32 time;
        f32 bloomIntensity;
        u32 tilesX;
        u32 enableFlags; // TONEMAP_FLAG_*
        mat4x4 invViewProj;
        f32 cameraPosition[4];
        f32 sunDirection[4];
        f32 fogColorDensity[4];
        f32 fogParams[4];
        f32 weather[4];
        f32 dofParams[4];
        f32 cameraForward[4];
    } params = {0};
    float3 sunDir = GetSkySunDirection();
    params.outputSize[0] = width;
    params.outputSize[1] = height;
    params.exposure = g_RenderSettings.exposure;
    params.gamma = g_RenderSettings.gamma;
    params.time = TimeSinceStartup();
    params.bloomIntensity = g_RenderSettings.bloomIntensity;
    u32 flags = 0u;
    if (g_RenderSettings.enableBloom && bloomReady)                         flags |= TONEMAP_FLAG_BLOOM;
    if (godRaysReady && winstate->tex_hbao)                               flags |= TONEMAP_FLAG_GOD_RAYS;
    if (tileHeatEnabled)                                                    flags |= TONEMAP_FLAG_TILE_HEAT;
    if (g_RenderSettings.enableAutoExposure && g_RenderState.exposureBuffer) flags |= TONEMAP_FLAG_AUTO_EXPOSURE;
    if (dofReady)                                                           flags |= TONEMAP_FLAG_DOF;
    if (volumetricReady)                                                    flags |= TONEMAP_FLAG_VOLUMETRIC;
    if (cover)                                                              flags |= TONEMAP_FLAG_FLAME_COVER;
    f32 chromaticShift = Clampf32(g_RenderSettings.chromaticAberration, 0.0f, 32.0f);
    if (g_RenderSettings.enableChromaticAberration && chromaticShift > 0.0f) flags |= TONEMAP_FLAG_CHROMATIC;
    params.enableFlags = flags;
    params.dofParams[0] = DOFMaxRadius();
    params.dofParams[1] = chromaticShift;
    params.cameraForward[0] = g_Camera.front.x;
    params.cameraForward[1] = g_Camera.front.y;
    params.cameraForward[2] = g_Camera.front.z;
    params.tilesX = tilesX;
    params.invViewProj = M44Inverse(viewProj);
    params.cameraPosition[0] = g_Camera.position.x;
    params.cameraPosition[1] = g_Camera.position.y;
    params.cameraPosition[2] = g_Camera.position.z;
    params.sunDirection[0] = sunDir.x;
    params.sunDirection[1] = sunDir.y;
    params.sunDirection[2] = sunDir.z;
    GetFogParams(params.fogColorDensity, params.fogParams, params.weather);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
}

bool DispatchMLAACompute(SDL_GPUCommandBuffer* cmd, u32 width, u32 height)
{
    WindowState* winstate = &g_WindowState;
    bool enabled = g_RenderSettings.enableMLAA;
    f32 threshold = g_RenderSettings.mlaaThreshold;
    bool showEdges = g_RenderSettings.showMLAAEdges;
    UpdateOptionalTexture(&winstate->tex_mlaa_edge_mask, enabled, width, height, TEX_FMT_R32_UINT,
                          TEX_COMP_READ | TEX_COMP_WRITE, 1u, "MLAA Edge Mask Texture");
    UpdateOptionalTexture(&winstate->tex_mlaa_edge_count, enabled, width, height, TEX_FMT_MLAA_COUNT,
                          TEX_COMP_READ | TEX_COMP_WRITE, 1u, "MLAA Edge Count Texture");
    if (!enabled) return false;
    // the output stays until the next resize: the scene view's ui may still hold it from before the toggle
    UpdateOptionalTexture(&winstate->tex_mlaa_output, true, width, height, TEX_FMT_8UNORM4,
                          TEX_SAMPLER | TEX_COLOR_TARGET | TEX_COMP_WRITE, 1u, "MLAA Output Texture");
    SDL_GPUTexture* source = winstate->tex_post;
    SDL_GPUTexture* destination = winstate->tex_mlaa_output;
    if (!source || !destination || !winstate->tex_mlaa_edge_mask || !winstate->tex_mlaa_edge_count) {
        AX_WARN("MLAA resources are not ready");
        return false;
    }
    if (!g_Compute[Compute_MLAAEdgeMask]) { AX_WARN("MLAA Edge Mask Compute Pipeline is missing"); return false; }
    if (!g_Compute[Compute_MLAALineLength]) { AX_WARN("MLAA Line Length Compute Pipeline is missing"); return false; }
    if (!g_Compute[Compute_MLAABlend]) { AX_WARN("MLAA Blend Compute Pipeline is missing"); return false; }

    struct {
        u32 outputSize[2];
        f32 threshold;
        u32 showEdges;
    } params = {
        { width, height },
        threshold,
        showEdges ? 1u : 0u
    };

    SDL_PushGPUDebugGroup(cmd, "mlaa");
    SDL_GPUStorageTextureReadWriteBinding edgeMaskOutput = {
        .texture = winstate->tex_mlaa_edge_mask,
        .mip_level = 0,
        .layer = 0
    };
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, &edgeMaskOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_MLAAEdgeMask]);
    SDL_GPUTextureSamplerBinding sourceBinding = { .texture = source, .sampler = g_RenderState.hiZSampler };
    SDL_BindGPUComputeSamplers(pass, 0, &sourceBinding, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);

    SDL_GPUStorageTextureReadWriteBinding edgeCountOutput = {
        .texture = winstate->tex_mlaa_edge_count,
        .mip_level = 0,
        .layer = 0
    };
    pass = SDL_BeginGPUComputePass(cmd, &edgeCountOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_MLAALineLength]);
    SDL_BindGPUComputeStorageTextures(pass, 0, &winstate->tex_mlaa_edge_mask, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);

    SDL_GPUStorageTextureReadWriteBinding blendOutput = {
        .texture = destination,
        .mip_level = 0,
        .layer = 0
    };
    pass = SDL_BeginGPUComputePass(cmd, &blendOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_MLAABlend]);
    SDL_BindGPUComputeSamplers(pass, 0, &sourceBinding, 1);
    SDL_GPUTexture* readonlyTextures[2] = { winstate->tex_mlaa_edge_mask, winstate->tex_mlaa_edge_count };
    SDL_BindGPUComputeStorageTextures(pass, 0, readonlyTextures, SDL_arraysize(readonlyTextures));
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
    SDL_PopGPUDebugGroup(cmd);
    return true;
}

void DispatchAnimationCompute(SDL_GPUCommandBuffer* cmd, RenderSet* renderSet, RenderSetBuffers* setBuffers, AnimationSystem* anims)
{
    if (renderSet->numEntities == 0 || !anims->poseBuffer) return;
    CHECK_CREATE(g_Compute[Compute_Anim], "Animation Compute Pipeline")

    // an instance is a sparse id: the vertex shaders read the bones of EntityGetSparseID(entity) and the instance data is
    // stored by it, so every id up to the highest one in use is computed. the dense order moves when entities come and go
    u32 numInstances = 0u;
    for (u32 word = (renderSet->maxEntities + 63u) >> 6; word > 0u && numInstances == 0u; word--)
    {
        u64 bits = renderSet->sparseSlots[word - 1u];
        for (u32 bit = 64u; bits != 0u && bit > 0u && numInstances == 0u; bit--)
            if ((bits >> (bit - 1u)) & 1u) numInstances = (word - 1u) * 64u + bit;
    }
    numInstances = Minu32(numInstances, (u32)MAX_ANIM_INSTANCES);
    if (numInstances == 0u) return;

    struct {
        int numInstances;
    } params;
    params.numInstances = (int)numInstances;

    SDL_GPUStorageBufferReadWriteBinding rw_bindings[1] = {
        { anims->boneBuffer }
    };

    SDL_GPUBuffer* buffers[6] = {
        anims->poseBuffer,
        anims->hierarchyBuffer,
        anims->dataBuffer,
        anims->jointsBuffer,
        anims->invBindBuffer,
        anims->instanceBuffer
    };

    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, NULL, 0, rw_bindings, SDL_arraysize(rw_bindings));
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_Anim]);
    SDL_BindGPUComputeStorageBuffers(pass, 0, buffers, SDL_arraysize(buffers));
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    (void)setBuffers;
    SDL_DispatchGPUCompute(pass, (numInstances + 31u) / 32u, 1, 1);
    SDL_EndGPUComputePass(pass);
}

static void GetSkinnedAnimationDispatchSize(RenderSet* renderSet, u32* maxGroupEntities, u32* maxLODVertices)
{
    *maxGroupEntities = 0;
    *maxLODVertices = 0;

    for (u32 groupIdx = 0; groupIdx < renderSet->numGroups; groupIdx++)
    {
        PrimitiveGroup* group = renderSet->primitiveGroups + groupIdx;
        *maxGroupEntities = Maxu32(*maxGroupEntities, group->numEntities);
        for (u32 lod = 0; lod < MESH_LOD_COUNT; lod++)
            *maxLODVertices = Maxu32(*maxLODVertices, group->lodNumVertices[lod]);
    }
}
