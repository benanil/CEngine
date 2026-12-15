// Box reflection probes. The scene authors them (Scene.probes, placed with the editor gizmo), the
// renderer captures each one from its box center with the regular depth prepass + forward pass into
// six 128x128 cube faces, one face a frame so a capture costs no spike, then filters the faces into
// the probe's layer of an equirect array with the sky environment's layout and mips
// (ReflectionProbeFilterCompute.hlsl) plus a diffuse irradiance layer. The forward shaders blend
// the probes over the sky ambient inside their boxes (ReflectionProbes.hlsl).
// A capture sees the sun, the shadow cascades and the sky ambient: no local lights, SSR, AO or probes
// (they all belong to the main camera, and a probe must not reflect itself), no grass and particles.
#include "Include/Rendering.h"
#include "RenderingInternal.h"
#include "Include/Camera.h"
#include "Include/Scene.h"
#include "Include/Terrain.h"

extern Camera g_Camera;

#define PROBE_CAPTURE_NEAR 0.05f
// terrain probe grid: TERRAIN_PROBE_GRID x TERRAIN_PROBE_GRID probes on world aligned cells around the
// camera, each sitting TERRAIN_PROBE_HEIGHT over the terrain of its cell center. a cell keeps its
// probe slot (cell index mod grid), so walking one cell over only recaptures the row that wrapped
#define TERRAIN_PROBE_GRID        3u
#define TERRAIN_PROBE_HEIGHT      3.0f   // meters above the terrain
#define TERRAIN_PROBE_BLEND       8.0f   // meters, neighbors cross fade over it at the shared border
#define TERRAIN_PROBE_HALF_HEIGHT 40.0f  // vertical half size: outdoors the box only bounds the parallax loosely
#define TERRAIN_PROBE_RAY_UP      300.0f // the height ray starts this far above the camera

typedef struct ProbeFace_ { float3 forward, up; } ProbeFace;

// +x -x +y -y +z -z, up never parallel to forward. right = cross(forward, up) as in M44LookAtRH
static const ProbeFace kProbeFaces[6] = {
    { {  1.0f,  0.0f,  0.0f }, { 0.0f, 1.0f,  0.0f } },
    { { -1.0f,  0.0f,  0.0f }, { 0.0f, 1.0f,  0.0f } },
    { {  0.0f,  1.0f,  0.0f }, { 0.0f, 0.0f, -1.0f } },
    { {  0.0f, -1.0f,  0.0f }, { 0.0f, 0.0f,  1.0f } },
    { {  0.0f,  0.0f,  1.0f }, { 0.0f, 1.0f,  0.0f } },
    { {  0.0f,  0.0f, -1.0f }, { 0.0f, 1.0f,  0.0f } },
};

bool g_ReflectionProbeCapture;

static struct
{
    ReflectionProbeGPU probes[MAX_REFLECTION_PROBES]; // this frame's, from the scene
    u32    numProbes;
    f32    capturedPosition[MAX_REFLECTION_PROBES][3]; // where each layer was captured from
    bool   captured[MAX_REFLECTION_PROBES];            // the layer holds a finished capture
    bool   upToDate[MAX_REFLECTION_PROBES];            // ...from the probe's current position
    const Scene* scene;                                // a new scene recaptures everything
    s32    capturing;                                  // probe whose faces are being rendered, -1 idle
    u32    face;                                       // next face of it
    f32    capturePosition[3];                         // snapshot, the probe may move mid capture
    SDL_GPUSampleCount faceSampleCount;                // what the msaa capture targets were made for
    bool   neutralCleared;
} gProbes = { .capturing = -1 };

// one slot of the terrain grid: the cell it covers and its terrain height, the ray runs once per cell
typedef struct TerrainProbeSlot_
{
    s32  cellX, cellZ;
    f32  height;
    bool valid;
} TerrainProbeSlot;

static TerrainProbeSlot gTerrainProbeSlots[TERRAIN_PROBE_GRID * TERRAIN_PROBE_GRID];

static f32 TerrainProbeHeight(f32 x, f32 z)
{
    f32 y;
    // the resident chunks' cached density first, the field march only where none is streamed in
    if (tColumnHeight(x, z, g_Camera.position.y + TERRAIN_PROBE_RAY_UP, &y)) return y;
    float3 origin = { x, g_Camera.position.y + TERRAIN_PROBE_RAY_UP, z };
    BVHHit hit;
    if (tRaycastField(origin, (float3){ 0.0f, -1.0f, 0.0f }, TERRAIN_PROBE_RAY_UP * 4.0f, &hit))
        return origin.y - hit.hit.t;
    return g_Camera.position.y - TERRAIN_PROBE_HEIGHT; // no ground under it: at the camera
}

// appends the grid after the authored probes, out: the new probe count
static u32 AppendTerrainProbes(ReflectionProbeGPU* probes, u32 count)
{
    const u32 numSlots = TERRAIN_PROBE_GRID * TERRAIN_PROBE_GRID;
    if (!g_RenderSettings.enableTerrainProbes || !SkyLightingActive() || !tGetEnabled() || count + numSlots > MAX_REFLECTION_PROBES)
    {
        for (u32 i = 0; i < numSlots; i++) gTerrainProbeSlots[i].valid = false;
        return count;
    }
    f32 spacing = Maxf32(g_RenderSettings.terrainProbeSpacing, 4.0f);
    s32 centerX = (s32)Floorf32(g_Camera.position.x / spacing);
    s32 centerZ = (s32)Floorf32(g_Camera.position.z / spacing);
    const s32 half = (s32)TERRAIN_PROBE_GRID / 2;
    for (s32 dz = -half; dz <= half; dz++)
    {
        for (s32 dx = -half; dx <= half; dx++)
        {
            s32 cellX = centerX + dx, cellZ = centerZ + dz;
            u32 slotX = (u32)(((cellX % (s32)TERRAIN_PROBE_GRID) + (s32)TERRAIN_PROBE_GRID) % (s32)TERRAIN_PROBE_GRID);
            u32 slotZ = (u32)(((cellZ % (s32)TERRAIN_PROBE_GRID) + (s32)TERRAIN_PROBE_GRID) % (s32)TERRAIN_PROBE_GRID);
            u32 slot = slotZ * TERRAIN_PROBE_GRID + slotX;
            TerrainProbeSlot* s = &gTerrainProbeSlots[slot];
            f32 x = ((f32)cellX + 0.5f) * spacing;
            f32 z = ((f32)cellZ + 0.5f) * spacing;
            if (!s->valid || s->cellX != cellX || s->cellZ != cellZ)
            {
                s->cellX = cellX;
                s->cellZ = cellZ;
                s->height = TerrainProbeHeight(x, z);
                s->valid = true;
            }
            // half the spacing plus half the blend: two neighbors weigh 0.5 each on their shared border
            f32 halfSize = spacing * 0.5f + TERRAIN_PROBE_BLEND * 0.5f;
            ReflectionProbeGPU* probe = &probes[count + slot];
            probe->positionBlend[0] = x;
            probe->positionBlend[1] = s->height + TERRAIN_PROBE_HEIGHT;
            probe->positionBlend[2] = z;
            probe->positionBlend[3] = TERRAIN_PROBE_BLEND;
            probe->halfExtentsIntensity[0] = halfSize;
            probe->halfExtentsIntensity[1] = TERRAIN_PROBE_HALF_HEIGHT;
            probe->halfExtentsIntensity[2] = halfSize;
            probe->halfExtentsIntensity[3] = 1.0f;
        }
    }
    return count + numSlots;
}

void RendererSetReflectionProbes(const ReflectionProbeGPU* probes, u32 count)
{
    count = Minu32(count, MAX_REFLECTION_PROBES);
    const Scene* scene = GetActiveScene();
    if (scene != gProbes.scene) RendererInvalidateReflectionProbes();
    gProbes.scene = scene;
    if (count) MemCopy(gProbes.probes, probes, count * sizeof(ReflectionProbeGPU));
    count = AppendTerrainProbes(gProbes.probes, count); // terrain scenes: the grid that follows the camera
    for (u32 i = count; i < gProbes.numProbes; i++) gProbes.captured[i] = gProbes.upToDate[i] = false;
    gProbes.numProbes = count;
    // only the capture point matters for the capture, box size, blend and intensity are read live
    for (u32 i = 0; i < count; i++)
    {
        const f32* p = gProbes.probes[i].positionBlend;
        const f32* c = gProbes.capturedPosition[i];
        if (p[0] != c[0] || p[1] != c[1] || p[2] != c[2]) gProbes.upToDate[i] = false;
    }
}

void RendererInvalidateReflectionProbes(void)
{
    for (u32 i = 0; i < MAX_REFLECTION_PROBES; i++) gProbes.upToDate[i] = false;
    gProbes.capturing = -1;
}

void GetReflectionProbeUniform(ReflectionProbeUniform* out)
{
    MemsetZero(out, sizeof(*out));
    // a probe without a finished capture keeps an empty box, its weight is zero everywhere
    out->count[0] = (f32)gProbes.numProbes;
    for (u32 i = 0; i < gProbes.numProbes; i++)
    {
        out->probes[i] = gProbes.probes[i];
        if (gProbes.captured[i]) continue;
        out->probes[i].halfExtentsIntensity[0] = 0.0f;
        out->probes[i].halfExtentsIntensity[1] = 0.0f;
        out->probes[i].halfExtentsIntensity[2] = 0.0f;
    }
}

static SDL_GPUTexture* CreateProbeTexture(SDL_GPUTextureType type, u32 width, u32 height, u32 layers, u32 levels,
                                          SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage,
                                          SDL_GPUSampleCount samples, const char* label)
{
    SDL_GPUTextureCreateInfo info = {
        .type = type, .format = format, .usage = usage, .width = width, .height = height,
        .layer_count_or_depth = layers, .num_levels = levels, .sample_count = samples
    };
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(g_GPUDevice, &info);
    CHECK_CREATE(texture, label)
    GraphicsLogTexture(&info, label);
    return texture;
}

// the capture targets have to match the forward pipelines' sample count, which follows the msaa setting
static bool EnsureCaptureTargets(void)
{
    SDL_GPUSampleCount samples = g_RenderState.sceneSampleCount ? g_RenderState.sceneSampleCount : SDL_GPU_SAMPLECOUNT_1;
    if (g_RenderState.probeFaceDepth && gProbes.faceSampleCount == samples) return true;
    if (g_RenderState.probeFaceDepth) SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.probeFaceDepth);
    if (g_RenderState.probeFaceMSAA)  SDL_ReleaseGPUTexture(g_GPUDevice, g_RenderState.probeFaceMSAA);
    g_RenderState.probeFaceMSAA = NULL;
    const u32 size = REFLECTION_PROBE_FACE_SIZE;
    // no msaa: a 1 sample depth prepass, the forward pass tests against it. msaa: the forward pass writes its own depth
    g_RenderState.probeFaceDepth = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D, size, size, 1u, 1u, TEX_FMT_D32_FLT,
                                                      TEX_DEPTH_STENCIL, samples, "Probe Face Depth");
    if (samples != SDL_GPU_SAMPLECOUNT_1)
        g_RenderState.probeFaceMSAA = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D, size, size, 1u, 1u, TEX_FMT_HALF4,
                                                         TEX_COLOR_TARGET, samples, "Probe Face MSAA");
    gProbes.faceSampleCount = samples;
    return g_RenderState.probeFaceDepth != NULL;
}

// the 1x1 stand ins the capture binds in place of the main camera's screen space textures
static void ClearNeutralTextures(SDL_GPUCommandBuffer* cmd)
{
    if (gProbes.neutralCleared) return;
    SDL_GPUColorTargetInfo target = {0};
    target.texture     = g_RenderState.neutralWhite;
    target.load_op     = SDL_GPU_LOADOP_CLEAR;
    target.store_op    = SDL_GPU_STOREOP_STORE;
    target.clear_color = (SDL_FColor){ 1.0f, 1.0f, 1.0f, 1.0f };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &target, 1, NULL));
    gProbes.neutralCleared = true;
}

// one cube face: the main camera is swapped for a 90 degree face camera so every pass that reads
// g_Camera (forward params, terrain, culling) sees the face
static void CaptureFace(SDL_GPUCommandBuffer** cmdInOut, u32 face, ShadowCascadeData shadowCascades)
{
    SDL_GPUCommandBuffer* cmd = *cmdInOut;
    const u32 size = REFLECTION_PROBE_FACE_SIZE;
    Camera saved = g_Camera;
    g_Camera.position = (float3){ gProbes.capturePosition[0], gProbes.capturePosition[1], gProbes.capturePosition[2] };
    g_Camera.front = kProbeFaces[face].forward;
    g_Camera.up    = kProbeFaces[face].up;
    g_Camera.right = F3Cross(g_Camera.front, g_Camera.up);
    Camera_RecalculateView(&g_Camera);
    g_Camera.projection = PerspectiveFovRH_ReverseZ(90.0f * MATH_DegToRad, (f32)size, (f32)size, PROBE_CAPTURE_NEAR, saved.farClip);
    g_Camera.inverseProjection = M44Inverse(g_Camera.projection);
    g_Camera.viewportSize = (int2){ (s32)size, (s32)size };
    mat4x4 viewProj = M44Multiply(g_Camera.view, g_Camera.projection);
    FrustumPlanes frustum = CreateFrustumPlanesRevZ(viewProj);

    // the main camera's cull runs after this and rewrites the same draw buffers
    g_LateDrawsActive = false;
    CullScene(cmd, frustum, viewProj, CullDrawFlag_None);
    Scene* foliageScene = Foliage_GetScene();
    if (foliageScene && foliageScene->surfaceSet.numGroups > 0)
        DispatchCullDrawArgsCompute(cmd, &foliageScene->surfaceSet, &foliageScene->surfaceBuffers, &foliageScene->surfaceBuffers.draw,
                                    frustum, viewProj, CullDrawFlag_None, 1u, NULL);

    bool msaa = g_RenderState.probeFaceMSAA != NULL;
    SDL_GPUDepthStencilTargetInfo depth = MakeDepthTarget(g_RenderState.probeFaceDepth, SDL_GPU_LOADOP_CLEAR, false);
    depth.clear_depth = 0.0f; // reversed-Z far
    if (!msaa)
    {
        SDL_GPUColorTargetInfo prepassColor = {0};
        prepassColor.texture  = g_RenderState.probeFacePrepass;
        prepassColor.load_op  = SDL_GPU_LOADOP_CLEAR;
        prepassColor.store_op = SDL_GPU_STOREOP_DONT_CARE;
        RenderDepth(cmd, &(DepthPassContext){
            .colorTarget     = &prepassColor,
            .depthTarget     = &depth,
            .skinnedPipeline = g_RenderState.skinned.depthPipeline,
            .surfacePipeline = g_RenderState.surface.depthPipeline,
            .viewProj        = viewProj,
            .flags           = DepthPassFlag_AlphaClip | DepthPassFlag_EnableLOD
        });
        depth.load_op = SDL_GPU_LOADOP_LOAD;
    }
    depth.store_op = SDL_GPU_STOREOP_DONT_CARE;

    // alpha 0 marks texels nothing drew into, the filter puts the sky there
    SDL_GPUColorTargetInfo color = {0};
    color.load_op     = SDL_GPU_LOADOP_CLEAR;
    color.clear_color = (SDL_FColor){ 0.0f, 0.0f, 0.0f, 0.0f };
    if (msaa)
    {
        color.texture         = g_RenderState.probeFaceMSAA;
        color.store_op        = SDL_GPU_STOREOP_RESOLVE;
        color.resolve_texture = g_RenderState.probeFaces;
        color.resolve_layer   = face;
    }
    else
    {
        color.texture              = g_RenderState.probeFaces;
        color.layer_or_depth_plane = face;
        color.store_op             = SDL_GPU_STOREOP_STORE;
    }

    g_ReflectionProbeCapture = true;
    RenderSceneForward(cmdInOut, &(ScenePassContext){
        .colorTargets    = &color,
        .numColorTargets = 1u,
        .depthTarget     = &depth,
        .shadowCascades  = shadowCascades,
        .viewProj        = viewProj
    }, size, size, 0u, 0u);
    g_ReflectionProbeCapture = false;
    g_Camera = saved;
}

// the six faces into the probe's equirect layer with its blur mips, then its diffuse irradiance
static void FilterProbe(SDL_GPUCommandBuffer* cmd, u32 layer)
{
    STATIC_ASSERT(SKY_ENV_MIP_COUNT == 5u, "ReflectionProbeFilterCompute.hlsl binds OutputMip0..4");
    struct { f32 forward[6][4]; f32 up[6][4]; } params = {0};
    for (u32 f = 0; f < 6u; f++)
    {
        params.forward[f][0] = kProbeFaces[f].forward.x; params.forward[f][1] = kProbeFaces[f].forward.y; params.forward[f][2] = kProbeFaces[f].forward.z;
        params.up[f][0]      = kProbeFaces[f].up.x;      params.up[f][1]      = kProbeFaces[f].up.y;      params.up[f][2]      = kProbeFaces[f].up.z;
    }
    // no cycle: the other probes' layers must survive
    SDL_GPUStorageTextureReadWriteBinding outputs[SKY_ENV_MIP_COUNT];
    for (u32 mip = 0; mip < SKY_ENV_MIP_COUNT; mip++)
        outputs[mip] = (SDL_GPUStorageTextureReadWriteBinding){ .texture = g_RenderState.probeEnvironment, .mip_level = mip, .layer = layer, .cycle = false };
    SDL_GPUTextureSamplerBinding inputs[2] = {
        { .texture = g_RenderState.probeFaces,     .sampler = g_RenderState.linearClampSampler },
        { .texture = g_RenderState.skyEnvironment, .sampler = g_RenderState.skyEnvSampler }
    };
    const u32 tile = 1u << (SKY_ENV_MIP_COUNT - 1u);
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, outputs, SKY_ENV_MIP_COUNT, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_ReflectionProbeFilterComputePipeline);
    SDL_BindGPUComputeSamplers(pass, 0, inputs, 2);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, SKY_ENV_WIDTH / tile, SKY_ENV_HEIGHT / tile, 1);
    SDL_EndGPUComputePass(pass);

    u32 layerParams[4] = { layer, 0u, 0u, 0u };
    SDL_GPUStorageTextureReadWriteBinding irradianceOutput = { .texture = g_RenderState.probeIrradiance, .mip_level = 0, .layer = layer, .cycle = false };
    SDL_GPUTextureSamplerBinding envInput = { .texture = g_RenderState.probeEnvironment, .sampler = g_RenderState.skyEnvSampler };
    pass = SDL_BeginGPUComputePass(cmd, &irradianceOutput, 1, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_ReflectionProbeIrradianceComputePipeline);
    SDL_BindGPUComputeSamplers(pass, 0, &envInput, 1);
    SDL_PushGPUComputeUniformData(cmd, 0, layerParams, sizeof(layerParams));
    SDL_DispatchGPUCompute(pass, (SKY_IRRADIANCE_WIDTH + 7u) / 8u, (SKY_IRRADIANCE_HEIGHT + 7u) / 8u, 1);
    SDL_EndGPUComputePass(pass);
}

void RenderReflectionProbeCaptures(SDL_GPUCommandBuffer** cmdInOut, ShadowCascadeData shadowCascades)
{
    if (gProbes.numProbes == 0u) return;
    if (!g_RenderState.probeEnvironment || !g_RenderState.probeIrradiance || !g_RenderState.probeFaces ||
        !g_RenderState.probeFacePrepass || !g_RenderState.neutralWhite || !EnsureCaptureTargets())
    {
        AX_WARN("Reflection probe resources are not ready");
        return;
    }
    if (!g_ReflectionProbeFilterComputePipeline || !g_ReflectionProbeIrradianceComputePipeline)
    {
        AX_WARN("Reflection probe compute pipelines are missing");
        return;
    }
    ClearNeutralTextures(*cmdInOut);

    if (gProbes.capturing >= (s32)gProbes.numProbes) gProbes.capturing = -1; // deleted mid capture
    if (gProbes.capturing < 0)
    {
        for (u32 i = 0; i < gProbes.numProbes && gProbes.capturing < 0; i++)
            if (!gProbes.upToDate[i]) gProbes.capturing = (s32)i;
        if (gProbes.capturing < 0) return; // expected: every probe is captured
        MemCopy(gProbes.capturePosition, gProbes.probes[gProbes.capturing].positionBlend, sizeof(gProbes.capturePosition));
        gProbes.face = 0u;
    }

    SDL_PushGPUDebugGroup(*cmdInOut, "reflection_probe_capture");
    CaptureFace(cmdInOut, gProbes.face, shadowCascades);
    if (++gProbes.face == 6u)
    {
        u32 probe = (u32)gProbes.capturing;
        FilterProbe(*cmdInOut, probe);
        MemCopy(gProbes.capturedPosition[probe], gProbes.capturePosition, sizeof(gProbes.capturePosition));
        gProbes.captured[probe] = true;
        // moved while its faces were rendering: RendererSetReflectionProbes sees the new position next frame
        gProbes.upToDate[probe] = true;
        gProbes.capturing = -1;
    }
    SDL_PopGPUDebugGroup(*cmdInOut);
}

void ReflectionProbes_CreateDevice(void)
{
#ifdef IS_MOBILE
    // no sky lighting on mobile: 1x1 stand ins fill the shaders' declared slots, no capture targets
    g_RenderState.probeEnvironment = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D_ARRAY, 1u, 1u, 1u, 1u, TEX_FMT_HALF4, TEX_SAMPLER,
                                                        SDL_GPU_SAMPLECOUNT_1, "Probe Environment");
    g_RenderState.probeIrradiance  = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D_ARRAY, 1u, 1u, 1u, 1u, TEX_FMT_HALF4, TEX_SAMPLER,
                                                        SDL_GPU_SAMPLECOUNT_1, "Probe Irradiance");
#else
    g_RenderState.probeEnvironment = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D_ARRAY, SKY_ENV_WIDTH, SKY_ENV_HEIGHT, MAX_REFLECTION_PROBES,
                                                        SKY_ENV_MIP_COUNT, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE,
                                                        SDL_GPU_SAMPLECOUNT_1, "Probe Environment");
    g_RenderState.probeIrradiance  = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D_ARRAY, SKY_IRRADIANCE_WIDTH, SKY_IRRADIANCE_HEIGHT,
                                                        MAX_REFLECTION_PROBES, 1u, TEX_FMT_HALF4, TEX_SAMPLER | TEX_COMP_WRITE,
                                                        SDL_GPU_SAMPLECOUNT_1, "Probe Irradiance");
    g_RenderState.probeFaces       = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D_ARRAY, REFLECTION_PROBE_FACE_SIZE, REFLECTION_PROBE_FACE_SIZE,
                                                        6u, 1u, TEX_FMT_HALF4, TEX_COLOR_TARGET | TEX_SAMPLER,
                                                        SDL_GPU_SAMPLECOUNT_1, "Probe Faces");
    g_RenderState.probeFacePrepass = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D, REFLECTION_PROBE_FACE_SIZE, REFLECTION_PROBE_FACE_SIZE,
                                                        1u, 1u, TEX_FMT_R32_FLT, TEX_COLOR_TARGET, SDL_GPU_SAMPLECOUNT_1, "Probe Face Prepass");
    g_RenderState.neutralWhite     = CreateProbeTexture(SDL_GPU_TEXTURETYPE_2D, 1u, 1u, 1u, 1u, TEX_FMT_8UNORM1,
                                                        TEX_COLOR_TARGET | TEX_SAMPLER, SDL_GPU_SAMPLECOUNT_1, "Neutral White");
    gProbes.neutralCleared = false;
    gProbes.faceSampleCount = SDL_GPU_SAMPLECOUNT_1;
    for (u32 i = 0; i < MAX_REFLECTION_PROBES; i++) gProbes.captured[i] = gProbes.upToDate[i] = false;
    gProbes.capturing = -1;
#endif
}

void ReflectionProbes_DestroyDevice(void)
{
    SDL_GPUTexture** textures[] = {
        &g_RenderState.probeEnvironment, &g_RenderState.probeIrradiance, &g_RenderState.probeFaces,
        &g_RenderState.probeFacePrepass, &g_RenderState.probeFaceDepth, &g_RenderState.probeFaceMSAA,
        &g_RenderState.neutralWhite
    };
    for (u32 i = 0; i < SDL_arraysize(textures); i++)
    {
        if (*textures[i]) SDL_ReleaseGPUTexture(g_GPUDevice, *textures[i]);
        *textures[i] = NULL;
    }
}
