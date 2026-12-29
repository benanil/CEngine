// Box reflection probes. The scene authors them (Scene.probes, placed with the editor gizmo), the
// renderer captures each one from its box center with the regular depth prepass + forward pass into
// six 128x128 cube faces, at most one face a frame and PROBE_FACE_INTERVAL apart, then filters the faces into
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
#include "Include/Profiler.h"


#define PROBE_CAPTURE_NEAR 0.05f
#define PROBE_FACE_INTERVAL    (1.0f / 75.0f) // seconds, a high frame rate does not capture more
#define PROBE_REFRESH_INTERVAL (1.0f / 20.0f) // between faces that only follow the light, nobody waits for them
// a capture is out of date when the sun turned this far or its light changed by this share since
#define PROBE_LIGHT_ANGLE_COS  0.99756f // 4 degrees
#define PROBE_LIGHT_CHANGE     0.08f

// terrain probe grid: TERRAIN_PROBE_GRID x TERRAIN_PROBE_GRID probes on world aligned cells around the
// camera, each sitting TERRAIN_PROBE_HEIGHT over the terrain of its cell center. they use the layers the scene's
// probes leave. a capture always goes to a free layer and then fades in, over the older capture of the cell when
// it has one, so no visible layer ever changes its content or place
#define TERRAIN_PROBE_GRID        3
#define TERRAIN_PROBE_HEIGHT      3.0f   // meters above the terrain
#define TERRAIN_PROBE_HALF_SIZE   0.75f  // of the spacing: neighbors cross fade over half a cell
#define TERRAIN_PROBE_BLEND       0.5f   // of the spacing
#define TERRAIN_PROBE_HALF_HEIGHT 40.0f  // vertical half size: outdoors the box only bounds the parallax loosely
#define TERRAIN_PROBE_RAY_UP      300.0f // the height ray starts this far above the camera
#define TERRAIN_PROBE_FADE_TIME   1.0f   // seconds
#define TERRAIN_PROBE_GROUND_WAIT 3.0f   // seconds a cell waits for its terrain to stream in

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

typedef struct ProbeLight_
{
    float3 direction;
    f32    sun, ambient;
} ProbeLight;

static struct
{
    ReflectionProbeGPU probes[MAX_REFLECTION_PROBES]; // the scene's, then the terrain grid's. index = layer
    u32    numProbes;                                  // of the scene
    ProbeLight light[MAX_REFLECTION_PROBES];           // what each layer was captured under
    f32    capturedPosition[MAX_REFLECTION_PROBES][3]; // where each layer was captured from
    bool   captured[MAX_REFLECTION_PROBES];            // the layer holds a finished capture
    bool   upToDate[MAX_REFLECTION_PROBES];            // ...from the probe's current position
    const Scene* scene;                                // a new scene recaptures everything
    s32    capturing;                                  // probe whose faces are being rendered, -1 idle
    u32    face;                                       // next face of it
    f32    faceInterval;                               // PROBE_FACE_INTERVAL or PROBE_REFRESH_INTERVAL
    f32    faceTimer;                                  // seconds since the last face
    f32    capturePosition[3];                         // snapshot, the probe may move mid capture
    SDL_GPUSampleCount faceSampleCount;                // what the msaa capture targets were made for
    bool   neutralCleared;
} gProbes = { .capturing = -1 };

typedef enum TerrainProbeState_
{
    TerrainProbe_Free,
    TerrainProbe_Capturing,
    TerrainProbe_Live
} TerrainProbeState;

typedef struct TerrainProbe_
{
    s32 cellX, cellZ;
    f32 spacing; // cells of another spacing are other cells
    f32 fade;
    u32 serial;  // the newest capture of a cell is the one that fades in
    u32 state;
} TerrainProbe;

static TerrainProbe gTerrainProbes[MAX_REFLECTION_PROBES]; // by layer, unused below gProbes.numProbes
static u32          gTerrainProbeSerial;
static f32          gTerrainGroundWait;
static bool         gTerrainProbesOn;

static ProbeLight CurrentProbeLight(void)
{
    f32 color[4];
    GetRenderSunLight(color);
    return (ProbeLight){ GetRenderSunDirection(), color[0] + color[1] + color[2], color[3] };
}

static bool ProbeLightChanged(const ProbeLight* old, const ProbeLight* now)
{
    // a sun without strength has no direction to follow
    bool turned = now->sun > 0.05f && F3Dot(old->direction, now->direction) < PROBE_LIGHT_ANGLE_COS;
    return turned || Absf32(old->sun - now->sun) > Maxf32(PROBE_LIGHT_CHANGE * now->sun, 0.02f) ||
           Absf32(old->ambient - now->ambient) > Maxf32(PROBE_LIGHT_CHANGE * now->ambient, 0.01f);
}

static f32 TerrainProbeSpacing(void) { return Maxf32(g_RenderSettings.terrainProbeSpacing, 4.0f); }

static bool TerrainProbeInGrid(const TerrainProbe* probe)
{
    f32 spacing = TerrainProbeSpacing();
    s32 dx = probe->cellX - (s32)Floorf32(g_Camera.position.x / spacing);
    s32 dz = probe->cellZ - (s32)Floorf32(g_Camera.position.z / spacing);
    return probe->spacing == spacing && Maxs32(Abss32(dx), Abss32(dz)) <= TERRAIN_PROBE_GRID / 2;
}

static void FreeTerrainProbes(void)
{
    MemsetZero(gTerrainProbes, sizeof(gTerrainProbes));
    if (gProbes.capturing >= (s32)gProbes.numProbes) gProbes.capturing = -1;
}

// layer of the newest capture of the cell, the one in progress included. -1 without one
static s32 FindTerrainProbe(s32 cellX, s32 cellZ, f32 spacing)
{
    s32 newest = -1;
    for (u32 i = gProbes.numProbes; i < MAX_REFLECTION_PROBES; i++)
    {
        const TerrainProbe* probe = &gTerrainProbes[i];
        if (probe->state == TerrainProbe_Free || probe->cellX != cellX || probe->cellZ != cellZ || probe->spacing != spacing) continue;
        if (newest < 0 || probe->serial > gTerrainProbes[newest].serial) newest = (s32)i;
    }
    return newest;
}

static s32 FreeTerrainLayer(void)
{
    for (u32 i = gProbes.numProbes; i < MAX_REFLECTION_PROBES; i++)
        if (gTerrainProbes[i].state == TerrainProbe_Free) return (s32)i;
    return -1;
}

static void UpdateTerrainProbes(f32 dt)
{
    const u32 numCells = TERRAIN_PROBE_GRID * TERRAIN_PROBE_GRID;
    gTerrainProbesOn = g_RenderSettings.enableTerrainProbes && SkyLightingActive() && tGetEnabled() &&
                       gProbes.numProbes + numCells <= MAX_REFLECTION_PROBES;
    if (!gTerrainProbesOn) { FreeTerrainProbes(); return; }

    // the capture in progress does not count as the newest yet, the old one stays until it is done
    f32 step = Minf32(dt, 1.0f / 30.0f) / TERRAIN_PROBE_FADE_TIME; // a hitch must not skip the fade
    for (u32 i = gProbes.numProbes; i < MAX_REFLECTION_PROBES; i++)
    {
        TerrainProbe* probe = &gTerrainProbes[i];
        if (probe->state == TerrainProbe_Free) continue;
        bool wanted = TerrainProbeInGrid(probe);
        if (probe->state == TerrainProbe_Capturing)
        {
            if (wanted) continue;
            probe->state = TerrainProbe_Free; // the camera left
            gProbes.capturing = -1;
            continue;
        }
        for (u32 n = gProbes.numProbes; n < MAX_REFLECTION_PROBES && wanted; n++)
        {
            const TerrainProbe* other = &gTerrainProbes[n];
            wanted = other->state != TerrainProbe_Live || other->serial <= probe->serial || other->spacing != probe->spacing ||
                     other->cellX != probe->cellX || other->cellZ != probe->cellZ;
        }
        probe->fade = Clampf32(probe->fade + (wanted ? step : -step), 0.0f, 1.0f);
        if (!wanted && probe->fade == 0.0f) probe->state = TerrainProbe_Free;
    }
}

// out: false while the terrain of the cell streams in, a capture would see the sky from below
static bool TerrainProbeHeight(f32 x, f32 z, f32* height)
{
    if (tColumnHeight(x, z, g_Camera.position.y + TERRAIN_PROBE_RAY_UP, height)) { gTerrainGroundWait = 0.0f; return true; }
    if (gTerrainGroundWait < TERRAIN_PROBE_GROUND_WAIT) return false;
    float3 origin = { x, g_Camera.position.y + TERRAIN_PROBE_RAY_UP, z };
    SceneHit hit;
    *height = g_Camera.position.y - TERRAIN_PROBE_HEIGHT; // no ground under it: at the camera
    if (tRaycastField(origin, (float3){ 0.0f, -1.0f, 0.0f }, TERRAIN_PROBE_RAY_UP * 4.0f, &hit))
        *height = origin.y - hit.hit.t;
    return true;
}

static bool BeginTerrainCapture(s32 cellX, s32 cellZ, f32 height)
{
    s32 layer = FreeTerrainLayer();
    if (layer < 0) return false; // expected: older captures are still fading out
    f32 spacing = TerrainProbeSpacing();
    gTerrainProbes[layer] = (TerrainProbe){ cellX, cellZ, spacing, 0.0f, ++gTerrainProbeSerial, TerrainProbe_Capturing };
    gProbes.probes[layer] = (ReflectionProbeGPU){
        .positionBlend = { ((f32)cellX + 0.5f) * spacing, height, ((f32)cellZ + 0.5f) * spacing, spacing * TERRAIN_PROBE_BLEND },
        .halfExtentsIntensity = { spacing * TERRAIN_PROBE_HALF_SIZE, TERRAIN_PROBE_HALF_HEIGHT, spacing * TERRAIN_PROBE_HALF_SIZE, 1.0f }
    };
    gProbes.capturing = layer;
    return true;
}

// the cell closest to the camera that has no capture
static bool CaptureMissingCell(void)
{
    f32 spacing = TerrainProbeSpacing();
    s32 centerX = (s32)Floorf32(g_Camera.position.x / spacing);
    s32 centerZ = (s32)Floorf32(g_Camera.position.z / spacing);
    const s32 half = TERRAIN_PROBE_GRID / 2;
    f32 bestDistance = 0.0f, bestHeight = 0.0f;
    s32 bestX = 0, bestZ = 0;
    bool found = false, waiting = false;
    for (s32 cellZ = centerZ - half; cellZ <= centerZ + half; cellZ++)
    for (s32 cellX = centerX - half; cellX <= centerX + half; cellX++)
    {
        if (FindTerrainProbe(cellX, cellZ, spacing) >= 0) continue;
        f32 x = ((f32)cellX + 0.5f) * spacing, z = ((f32)cellZ + 0.5f) * spacing;
        f32 dx = x - g_Camera.position.x, dz = z - g_Camera.position.z;
        f32 distance = dx * dx + dz * dz, height;
        if (found && distance >= bestDistance) continue;
        if (!TerrainProbeHeight(x, z, &height)) { waiting = true; continue; }
        found = true;
        bestDistance = distance; bestHeight = height + TERRAIN_PROBE_HEIGHT;
        bestX = cellX; bestZ = cellZ;
    }
    if (waiting && !found) gTerrainGroundWait += GetDeltaTime();
    return found && BeginTerrainCapture(bestX, bestZ, bestHeight);
}

// a terrain probe captured under another light. one at a time, the oldest first
static bool RefreshTerrainProbe(const ProbeLight* light)
{
    s32 oldest = -1;
    for (u32 i = gProbes.numProbes; i < MAX_REFLECTION_PROBES; i++)
    {
        const TerrainProbe* probe = &gTerrainProbes[i];
        if (probe->state != TerrainProbe_Live || probe->fade < 1.0f || !TerrainProbeInGrid(probe)) continue;
        if (!ProbeLightChanged(&gProbes.light[i], light)) continue;
        if (oldest < 0 || probe->serial < gTerrainProbes[oldest].serial) oldest = (s32)i;
    }
    if (oldest < 0) return false;
    return BeginTerrainCapture(gTerrainProbes[oldest].cellX, gTerrainProbes[oldest].cellZ, gProbes.probes[oldest].positionBlend[1]);
}

// picks the next probe to capture into gProbes.capturing: what was never seen first, then what the light left behind
static void BeginNextCapture(void)
{
    gProbes.faceInterval = PROBE_FACE_INTERVAL;
    for (u32 i = 0; i < gProbes.numProbes && gProbes.capturing < 0; i++)
        if (!gProbes.upToDate[i]) gProbes.capturing = (s32)i;
    if (gProbes.capturing < 0 && gTerrainProbesOn) CaptureMissingCell();
    if (gProbes.capturing < 0)
    {
        gProbes.faceInterval = PROBE_REFRESH_INTERVAL;
        ProbeLight light = CurrentProbeLight();
        for (u32 i = 0; i < gProbes.numProbes && gProbes.capturing < 0; i++)
            if (ProbeLightChanged(&gProbes.light[i], &light)) gProbes.capturing = (s32)i;
        if (gProbes.capturing < 0 && gTerrainProbesOn) RefreshTerrainProbe(&light);
    }
    if (gProbes.capturing < 0) return; // expected: every probe is captured
    gProbes.light[gProbes.capturing] = CurrentProbeLight();
    MemCopy(gProbes.capturePosition, gProbes.probes[gProbes.capturing].positionBlend, sizeof(gProbes.capturePosition));
    gProbes.face = 0u;
}

void RendererSetReflectionProbes(const ReflectionProbeGPU* probes, u32 count)
{
    count = Minu32(count, MAX_REFLECTION_PROBES);
    const Scene* scene = GetActiveScene();
    if (scene != gProbes.scene) RendererInvalidateReflectionProbes();
    gProbes.scene = scene;
    if (count != gProbes.numProbes)
    {
        FreeTerrainProbes(); // their layers start after the scene's
        for (u32 i = count; i < gProbes.numProbes; i++) gProbes.captured[i] = gProbes.upToDate[i] = false;
        if (gProbes.capturing >= (s32)count) gProbes.capturing = -1;
        gProbes.numProbes = count;
    }
    if (count) MemCopy(gProbes.probes, probes, count * sizeof(ReflectionProbeGPU));
    // only the capture point matters for the capture, box size, blend and intensity are read live
    for (u32 i = 0; i < count; i++)
    {
        const f32* p = gProbes.probes[i].positionBlend;
        const f32* c = gProbes.capturedPosition[i];
        if (p[0] != c[0] || p[1] != c[1] || p[2] != c[2]) gProbes.upToDate[i] = false;
    }
    UpdateTerrainProbes(GetDeltaTime());
}

void RendererInvalidateReflectionProbes(void)
{
    for (u32 i = 0; i < MAX_REFLECTION_PROBES; i++) gProbes.upToDate[i] = false;
    FreeTerrainProbes();
    gProbes.capturing = -1;
}

void GetReflectionProbeUniform(ReflectionProbeUniform* out)
{
    MemsetZero(out, sizeof(*out));
    u32 used = gProbes.numProbes;
    for (u32 i = 0; i < gProbes.numProbes; i++) out->fade[i] = gProbes.captured[i] ? 1.0f : 0.0f;
    for (u32 i = gProbes.numProbes; i < MAX_REFLECTION_PROBES; i++)
    {
        if (gTerrainProbes[i].state != TerrainProbe_Live) continue;
        out->fade[i] = gTerrainProbes[i].fade;
        used = i + 1u;
    }
    out->count[0] = (f32)used;
    out->count[1] = (f32)gProbes.numProbes;
    out->count[2] = TerrainProbeSpacing() * 0.5f;
    out->count[3] = TerrainProbeSpacing();
    MemCopy(out->probes, gProbes.probes, used * sizeof(ReflectionProbeGPU));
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
    CullExtraScenes(cmd, frustum, viewProj, CullDrawFlag_None, 1u, NULL);

    bool msaa = g_RenderState.probeFaceMSAA != NULL;
    SDL_GPUDepthStencilTargetInfo depth = MakeDepthTarget(g_RenderState.probeFaceDepth, SDL_GPU_LOADOP_CLEAR);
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
    // faces -> unfiltered equirect + box mips in the shared filter source
    SDL_GPUStorageTextureReadWriteBinding outputs[SKY_ENV_MIP_COUNT];
    for (u32 mip = 0; mip < SKY_ENV_MIP_COUNT; mip++)
        outputs[mip] = (SDL_GPUStorageTextureReadWriteBinding){ .texture = g_RenderState.envFilterSource, .mip_level = mip, .layer = 0 };
    SDL_GPUTextureSamplerBinding inputs[2] = {
        { .texture = g_RenderState.probeFaces,     .sampler = g_RenderState.linearClampSampler },
        { .texture = g_RenderState.skyEnvironment, .sampler = g_RenderState.skyEnvSampler }
    };
    const u32 tile = 1u << (SKY_ENV_MIP_COUNT - 1u);
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, outputs, SKY_ENV_MIP_COUNT, NULL, 0);
    SDL_BindGPUComputePipeline(pass, g_Compute[Compute_ReflectionProbeFilter]);
    SDL_BindGPUComputeSamplers(pass, 0, inputs, 2);
    SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, SKY_ENV_WIDTH / tile, SKY_ENV_HEIGHT / tile, 1);
    SDL_EndGPUComputePass(pass);

    // no cycle: the other probes' layers must survive
    FilterEnvironment(cmd, g_RenderState.probeEnvironment, g_RenderState.probeIrradiance, layer);
}

void RenderReflectionProbeCaptures(SDL_GPUCommandBuffer** cmdInOut, ShadowCascadeData shadowCascades)
{
    if (gProbes.numProbes == 0u && !gTerrainProbesOn) return;
    if (!g_RenderState.probeEnvironment || !g_RenderState.probeIrradiance || !g_RenderState.probeFaces ||
        !g_RenderState.probeFacePrepass || !g_RenderState.neutralWhite || !g_RenderState.envFilterSource || !EnsureCaptureTargets())
    {
        AX_WARN("Reflection probe resources are not ready");
        return;
    }
    if (!g_Compute[Compute_ReflectionProbeFilter] || !g_Compute[Compute_EnvironmentPrefilter] || !g_Compute[Compute_SkyIrradiance])
    {
        AX_WARN("Reflection probe compute pipelines are missing");
        return;
    }
    ClearNeutralTextures(*cmdInOut);

    gProbes.faceTimer += GetDeltaTime();
    if (gProbes.capturing < 0) BeginNextCapture();
    if (gProbes.capturing < 0 || gProbes.faceTimer < gProbes.faceInterval) return;
    gProbes.faceTimer = 0.0f;

    SDL_PushGPUDebugGroup(*cmdInOut, "reflection_probe_capture");
    CaptureFace(cmdInOut, gProbes.face, shadowCascades);
    ProfilerGpuSplit(cmdInOut, GpuZone_ProbeFaces);
    if (++gProbes.face == 6u)
    {
        u32 probe = (u32)gProbes.capturing;
        FilterProbe(*cmdInOut, probe);
        ProfilerGpuSplit(cmdInOut, GpuZone_ProbeFilter);
        if (probe < gProbes.numProbes)
        {
            MemCopy(gProbes.capturedPosition[probe], gProbes.capturePosition, sizeof(gProbes.capturePosition));
            gProbes.captured[probe] = true;
            // moved while its faces were rendering: RendererSetReflectionProbes sees the new position next frame
            gProbes.upToDate[probe] = true;
        }
        else gTerrainProbes[probe].state = TerrainProbe_Live;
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
    FreeTerrainProbes();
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
