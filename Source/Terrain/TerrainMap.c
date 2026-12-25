// world map tiles: the real scene (terrain, foliage, buildings) over 4x4 chunk columns seen through an orthographic
// camera from above, read back and tonemapped. one tile at a time, the caller owns the pixels and decides what to
// capture (Include/Terrain.h). Render() draws the requested tile through the normal depth and forward passes

#include "Source/Terrain/TerrainInternal.h"
#include "Source/Rendering/RenderingInternal.h"
#include "Include/Camera.h"
#include "Include/Terrain.h"
#include "Include/Scene.h"
#include "Include/Rendering.h"
#include "Include/GPUDevice.h"
#include "Include/Platform.h"
#include "Include/Profiler.h"
#include "Include/JobSystem.h"
#include "Math/Half.h"

#define MAP_RENDER      (TERRAIN_MAP_PIXELS * 2u) // supersampled, averaged down on the cpu
#define MAP_BYTES       (MAP_RENDER * MAP_RENDER * 8u) // RGBA16F
#define MAP_DEPTH_BYTES (MAP_RENDER * MAP_RENDER * 4u) // R32F of the depth prepass, the heights
#define MAP_RANGE       0.75f // of the draw distance: inside it every chunk of a column is resident
#define MAP_MAX_CHUNKS  256u
#define MAP_EXPOSURE    1.0f
#define MAP_HEADROOM    64.0f // meters over the highest ground for trees and towers
#define MAP_GRASS_CHUNKS 64u   // surface chunks of a tile that grow blades
#define MAP_BLADE_BYTES  (GRASS_PER_CHUNK * (u32)sizeof(GrassInstance))
#define MAP_GRASS_BYTES  (MAP_GRASS_CHUNKS * (MAP_BLADE_BYTES + (u32)sizeof(TerrainGrassChunkInfo) + (u32)sizeof(SDL_GPUIndexedIndirectDrawCommand)))

// the streamed grass only exists around the player, a tile places its own on a worker with the same function
typedef struct TerrainMapGrassChunk_
{
    int3          min;
    u32           count, numClears;
    s8            density[T_SAMPLES_TOTAL]; // copy, the chunk may rebuild mid job
    GrassClear    clears[T_GRASS_FOLIAGE_CLEARS];
    GrassInstance blades[GRASS_PER_CHUNK];
} TerrainMapGrassChunk;

typedef struct TerrainMapCapture_
{
    SDL_GPUTexture*        color;   // resolved, downloaded
    SDL_GPUTexture*        msaa;    // NULL without msaa
    SDL_GPUTexture*        depth;
    SDL_GPUTexture*        prepass;      // depth as color, downloaded for the heights
    SDL_GPUTexture*        prepassDepth; // 1 sample, without msaa the forward pass goes on with it
    f32                    cameraY, nearZ, farZ; // of the capture in flight
    SDL_GPUTransferBuffer* download;
    SDL_GPUFence*          fence;   // NULL: nothing in flight
    SDL_GPUSampleCount     samples;
    s32                    tileX, tileZ;
    bool                   requested;
    TerrainMapGrassChunk*  grass;       // MAP_GRASS_CHUNKS, inputs and blades of the requested tile
    u32                    numGrass;
    u32                    numDraws;
    JobHandle              grassJob;    // 0: none
    SDL_GPUBuffer*         bladeBuffer;
    SDL_GPUBuffer*         chunkBuffer;
    SDL_GPUBuffer*         drawBuffer;
    SDL_GPUTransferBuffer* grassUpload;
} TerrainMapCapture;

static TerrainMapCapture gMap;
bool g_MapCapture;

// the chunks of the tile that have a mesh. false when one is not built yet, has no foliage yet or is out of range
static bool GatherChunks(s32 tileX, s32 tileZ, const tChunk** out, u32* outCount, u32* outHash)
{
    const f32 size = TERRAIN_MAP_METERS;
    f32 range = Clampf32(g_RenderSettings.terrainDrawDistance, TERRAIN_DRAW_DISTANCE_MIN, TERRAIN_DRAW_DISTANCE_MAX) * MAP_RANGE;
    f32 x0 = (f32)tileX * size, z0 = (f32)tileZ * size;
    f32 farX = Maxf32(Absf32(g_Camera.position.x - x0), Absf32(g_Camera.position.x - x0 - size));
    f32 farZ = Maxf32(Absf32(g_Camera.position.z - z0), Absf32(g_Camera.position.z - z0 - size));
    if (farX * farX + farZ * farZ > range * range) return false;

    f32 yMin, yMax;
    TD_GetYRange(&yMin, &yMax);
    s32 first = (s32)Floorf32(yMin / (f32)T_CHUNK_CELLS), last = (s32)Floorf32(yMax / (f32)T_CHUNK_CELLS);
    u32 count = 0u, hash = 2166136261u;
    bool foliage = Foliage_IsReady();

    for (s32 z = 0; z < TERRAIN_MAP_CHUNKS; z++)
    for (s32 x = 0; x < TERRAIN_MAP_CHUNKS; x++)
    {
        u32 resident = 0u;
        for (s32 y = first; y <= last; y++)
        {
            int3 min = { (tileX * TERRAIN_MAP_CHUNKS + x) * T_CHUNK_CELLS, y * T_CHUNK_CELLS,
                         (tileZ * TERRAIN_MAP_CHUNKS + z) * T_CHUNK_CELLS };
            const tChunk* chunk = tFindChunkByMin(min);
            if (!chunk) continue; // above or below the streamed sphere
            resident++;
            if (chunk->dirty || chunk->pendingState != PENDING_NONE || chunk->buildState != CHUNK_READY) return false;
            if (!chunk->mesh.indices.count || !chunk->mesh.vertices.heapPtr || !chunk->mesh.indices.heapPtr) continue;
            if (foliage && chunk->density && !chunk->foliagePlaced) return false; // trees are still on their way
            if (count >= MAP_MAX_CHUNKS) { AX_WARN("map tile has too many chunks"); return false; }
            out[count++] = chunk;
            hash = (hash ^ chunk->mesh.indices.first) * 16777619u;
            hash = (hash ^ chunk->mesh.indices.count) * 16777619u;
            hash = (hash ^ chunk->mesh.vertices.first) * 16777619u;
        }
        if (!resident) return false;
    }
    *outCount = count;
    *outHash = hash | 1u;
    return count != 0u;
}

u32 Terrain_MapSignature(s32 tileX, s32 tileZ)
{
    const tChunk* chunks[MAP_MAX_CHUNKS];
    u32 count, hash;
    if (!tGetEnabled() || !GatherChunks(tileX, tileZ, chunks, &count, &hash)) return 0u;
    return hash;
}

static void RunGrassJob(void* userData)
{
    (void)userData;
    for (u32 i = 0; i < gMap.numGrass; i++)
    {
        TerrainMapGrassChunk* grass = &gMap.grass[i];
        float3 mn, mx;
        grass->count = Terrain_BuildChunkGrass(grass->min, grass->density, grass->clears, grass->numClears, grass->blades, &mn, &mx);
    }
}

static void StartGrass(const tChunk* const* chunks, u32 count)
{
    gMap.numGrass = 0u;
    gMap.grassJob = 0;
    if (g_RenderSettings.grassDensity <= 0.0f) return;
    if (!gMap.grass) gMap.grass = (TerrainMapGrassChunk*)AllocTLSF(sizeof(TerrainMapGrassChunk) * MAP_GRASS_CHUNKS);
    if (!gMap.grass) { AX_WARN("no memory for the map grass"); return; }
    for (u32 i = 0; i < count && gMap.numGrass < MAP_GRASS_CHUNKS; i++)
    {
        if (!chunks[i]->density) continue;
        TerrainMapGrassChunk* grass = &gMap.grass[gMap.numGrass++];
        grass->min = chunks[i]->min;
        grass->count = 0u;
        grass->numClears = Foliage_GatherGrassClears(grass->min, grass->clears, T_GRASS_FOLIAGE_CLEARS);
        MemCopy(grass->density, chunks[i]->density, T_SAMPLES_TOTAL);
    }
    if (!gMap.numGrass) return;
    gMap.grassJob = JobSystem_Execute(tGetTerrainJobSystem(), RunGrassJob, NULL);
    if (!gMap.grassJob) { AX_WARN("map grass job submit failed"); gMap.numGrass = 0u; }
}

// copies the blades, chunk origins and one draw a chunk into the tile's own buffers
static void UploadGrass(SDL_GPUCommandBuffer* cmd)
{
    gMap.numDraws = 0u;
    if (!gMap.numGrass) return;
    if (!gMap.bladeBuffer)
    {
        gMap.bladeBuffer = CreateBuffer(NULL, (size_t)MAP_BLADE_BYTES * MAP_GRASS_CHUNKS, BVertexBit, "MapGrassBlades");
        gMap.chunkBuffer = CreateBuffer(NULL, sizeof(TerrainGrassChunkInfo) * MAP_GRASS_CHUNKS, BReadRasterBit, "MapGrassChunks");
        gMap.drawBuffer  = CreateBuffer(NULL, sizeof(SDL_GPUIndexedIndirectDrawCommand) * MAP_GRASS_CHUNKS, BIndirectBit, "MapGrassDraws");
        gMap.grassUpload = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = MAP_GRASS_BYTES });
    }
    if (!gMap.bladeBuffer || !gMap.chunkBuffer || !gMap.drawBuffer || !gMap.grassUpload) { AX_WARN("no map grass buffers"); return; }
    u8* mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, gMap.grassUpload, true);
    if (!mapped) { AX_WARN("map grass not mapped: %s", SDL_GetError()); return; }

    GrassInstance* blades = (GrassInstance*)mapped;
    TerrainGrassChunkInfo* infos = (TerrainGrassChunkInfo*)(mapped + (size_t)MAP_BLADE_BYTES * MAP_GRASS_CHUNKS);
    SDL_GPUIndexedIndirectDrawCommand* draws = (SDL_GPUIndexedIndirectDrawCommand*)(infos + MAP_GRASS_CHUNKS);
    for (u32 i = 0; i < gMap.numGrass; i++)
    {
        const TerrainMapGrassChunk* grass = &gMap.grass[i];
        u32 count = (u32)((f32)grass->count * Saturatef32(g_RenderSettings.grassDensity));
        if (!count) continue;
        u32 slot = gMap.numDraws++;
        for (u32 b = 0; b < count; b++)
        {
            GrassInstance* out = &blades[slot * GRASS_PER_CHUNK + b];
            out->xzSlope = grass->blades[b].xzSlope;
            out->ySlopeRankSlot = grass->blades[b].ySlopeRankSlot | (slot << T_GRASS_SLOT_SHIFT);
        }
        infos[slot] = (TerrainGrassChunkInfo){ .origin = { (f32)grass->min.x, (f32)grass->min.y, (f32)grass->min.z, 0.0f } };
        draws[slot] = (SDL_GPUIndexedIndirectDrawCommand){ GRASS_NEAR_INDICES, count, 0u, 0, slot * GRASS_PER_CHUNK };
    }
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, gMap.grassUpload);
    if (!gMap.numDraws) return;

    u32 infoOffset = MAP_BLADE_BYTES * MAP_GRASS_CHUNKS;
    u32 drawOffset = infoOffset + MAP_GRASS_CHUNKS * (u32)sizeof(TerrainGrassChunkInfo);
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = gMap.grassUpload },
        &(SDL_GPUBufferRegion){ .buffer = gMap.bladeBuffer, .size = gMap.numDraws * MAP_BLADE_BYTES }, true);
    SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = gMap.grassUpload, .offset = infoOffset },
        &(SDL_GPUBufferRegion){ .buffer = gMap.chunkBuffer, .size = gMap.numDraws * (u32)sizeof(TerrainGrassChunkInfo) }, true);
    SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = gMap.grassUpload, .offset = drawOffset },
        &(SDL_GPUBufferRegion){ .buffer = gMap.drawBuffer, .size = gMap.numDraws * (u32)sizeof(SDL_GPUIndexedIndirectDrawCommand) }, true);
    SDL_EndGPUCopyPass(copy);
}

void TerrainMap_RenderGrass(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass)
{
    TerrainGrass_DrawBuffers(cmd, pass, gMap.bladeBuffer, gMap.chunkBuffer, gMap.drawBuffer, gMap.numDraws);
}

bool Terrain_MapCapture(s32 tileX, s32 tileZ)
{
    const tChunk* chunks[MAP_MAX_CHUNKS];
    u32 count, hash;
    if (gMap.fence || gMap.requested || !tGetEnabled() || !GatherChunks(tileX, tileZ, chunks, &count, &hash)) return false;
    StartGrass(chunks, count);
    gMap.tileX = tileX;
    gMap.tileZ = tileZ;
    gMap.requested = true;
    return true;
}

static SDL_GPUTexture* CreateTarget(SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage, SDL_GPUSampleCount samples)
{
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(g_GPUDevice, &(SDL_GPUTextureCreateInfo){
        .type = SDL_GPU_TEXTURETYPE_2D, .format = format, .usage = usage, .width = MAP_RENDER, .height = MAP_RENDER,
        .layer_count_or_depth = 1, .num_levels = 1, .sample_count = samples });
    if (!texture) AX_WARN("map target not created: %s", SDL_GetError());
    return texture;
}

static void ReleaseTargets(void)
{
    SDL_GPUTexture** textures[] = { &gMap.color, &gMap.msaa, &gMap.depth, &gMap.prepass, &gMap.prepassDepth };
    for (u32 i = 0; i < SDL_arraysize(textures); i++)
    {
        if (*textures[i]) SDL_ReleaseGPUTexture(g_GPUDevice, *textures[i]);
        *textures[i] = NULL;
    }
}

// the targets follow the sample count of the forward pipelines (the msaa setting)
static bool EnsureTargets(void)
{
    SDL_GPUSampleCount samples = g_RenderState.sceneSampleCount ? g_RenderState.sceneSampleCount : SDL_GPU_SAMPLECOUNT_1;
    bool msaa = samples != SDL_GPU_SAMPLECOUNT_1;
    if (gMap.samples != samples) ReleaseTargets();
    gMap.samples = samples;
    if (!gMap.color) gMap.color = CreateTarget(TEX_FMT_HALF4, TEX_COLOR_TARGET | TEX_SAMPLER, SDL_GPU_SAMPLECOUNT_1);
    if (msaa && !gMap.depth) gMap.depth = CreateTarget(TEX_FMT_D32_FLT, TEX_DEPTH_STENCIL, samples);
    if (msaa && !gMap.msaa) gMap.msaa = CreateTarget(TEX_FMT_HALF4, TEX_COLOR_TARGET, samples);
    if (!gMap.prepass) gMap.prepass = CreateTarget(TEX_FMT_R32_FLT, TEX_COLOR_TARGET, SDL_GPU_SAMPLECOUNT_1);
    if (!gMap.prepassDepth) gMap.prepassDepth = CreateTarget(TEX_FMT_D32_FLT, TEX_DEPTH_STENCIL, SDL_GPU_SAMPLECOUNT_1);
    if (!gMap.download)
        gMap.download = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = MAP_BYTES + MAP_DEPTH_BYTES });
    // the stand in the capture binds for ao and shadows, phones have no reflection probes that made it
    if (!g_RenderState.neutralWhite)
        g_RenderState.neutralWhite = SDL_CreateGPUTexture(g_GPUDevice, &(SDL_GPUTextureCreateInfo){
            .type = SDL_GPU_TEXTURETYPE_2D, .format = TEX_FMT_8UNORM1, .usage = TEX_COLOR_TARGET | TEX_SAMPLER,
            .width = 1, .height = 1, .layer_count_or_depth = 1, .num_levels = 1 });
    return gMap.color && gMap.prepass && gMap.prepassDepth && gMap.download && g_RenderState.neutralWhite &&
           (!msaa || (gMap.msaa && gMap.depth));
}

// looks straight down on the tile, +x right and -z (north) up
static mat4x4 SetTopCamera(s32 tileX, s32 tileZ)
{
    f32 yMin, yMax;
    TD_GetYRange(&yMin, &yMax);
    yMin -= (f32)T_CHUNK_CELLS; // dug pits reach below the field
    const f32 nearZ = 1.0f, farZ = yMax + MAP_HEADROOM - yMin, half = TERRAIN_MAP_METERS * 0.5f;
    g_Camera.position = (float3){ (f32)tileX * TERRAIN_MAP_METERS + half, yMax + MAP_HEADROOM + nearZ,
                                  (f32)tileZ * TERRAIN_MAP_METERS + half };
    gMap.cameraY = g_Camera.position.y;
    gMap.nearZ = nearZ;
    gMap.farZ = farZ;
    g_Camera.front = (float3){ 0.0f, -1.0f, 0.0f };
    g_Camera.up    = (float3){ 0.0f, 0.0f, -1.0f };
    g_Camera.right = (float3){ 1.0f, 0.0f, 0.0f };
    Camera_RecalculateView(&g_Camera);
    mat4x4 projection = M44OrthoRH(-half, half, -half, half, nearZ, farZ);
    projection.m[2][2] = 1.0f / (farZ - nearZ); // reversed-Z, 1 at near and 0 at far
    projection.m[3][2] = farZ / (farZ - nearZ);
    g_Camera.projection = projection;
    g_Camera.inverseProjection = M44Inverse(projection);
    g_Camera.viewportSize = (int2){ (s32)MAP_RENDER, (s32)MAP_RENDER };
    return M44Multiply(g_Camera.view, g_Camera.projection);
}

static void DrawTile(SDL_GPUCommandBuffer* cmd, mat4x4 viewProj)
{
    FrustumPlanes frustum = CreateFrustumPlanesRevZ(viewProj);
    Scene* scene = GetActiveScene();
    DispatchCullDrawArgsCompute(cmd, &scene->surfaceSet, &scene->surfaceBuffers, &scene->transparentDrawBuffers, frustum, viewProj,
                                CullDrawFlag_Transparent, 1u, NULL);
    DispatchCullDrawArgsCompute(cmd, &scene->surfaceSet, &scene->surfaceBuffers, &scene->surfaceBuffers.draw, frustum, viewProj,
                                CullDrawFlag_None, 1u, NULL);
    Scene* foliageScene = Foliage_GetScene();
    if (foliageScene && foliageScene->surfaceSet.numGroups > 0)
        DispatchCullDrawArgsCompute(cmd, &foliageScene->surfaceSet, &foliageScene->surfaceBuffers, &foliageScene->surfaceBuffers.draw,
                                    frustum, viewProj, CullDrawFlag_None, 1u, NULL);

    SDL_GPUColorTargetInfo white = { .texture = g_RenderState.neutralWhite, .load_op = SDL_GPU_LOADOP_CLEAR,
                                     .store_op = SDL_GPU_STOREOP_STORE, .clear_color = { 1.0f, 1.0f, 1.0f, 1.0f } };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &white, 1, NULL));

    // the prepass also writes the depth as a color: the heights of the tile
    SDL_GPUDepthStencilTargetInfo depth = MakeDepthTarget(gMap.prepassDepth, SDL_GPU_LOADOP_CLEAR);
    depth.clear_depth = 0.0f;
    depth.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPUColorTargetInfo prepass = { .texture = gMap.prepass, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    RenderDepth(cmd, &(DepthPassContext){
        .colorTarget     = &prepass,
        .depthTarget     = &depth,
        .skinnedPipeline = g_RenderState.skinned.depthPipeline,
        .surfacePipeline = g_RenderState.surface.depthPipeline,
        .viewProj        = viewProj,
        .flags           = DepthPassFlag_AlphaClip | DepthPassFlag_EnableLOD
    });
    if (gMap.msaa)
    {
        depth = MakeDepthTarget(gMap.depth, SDL_GPU_LOADOP_CLEAR);
        depth.clear_depth = 0.0f;
    }
    else depth.load_op = SDL_GPU_LOADOP_LOAD;
    depth.store_op = SDL_GPU_STOREOP_DONT_CARE;

    SDL_GPUColorTargetInfo color = { .load_op = SDL_GPU_LOADOP_CLEAR }; // alpha 0: nothing there
    if (gMap.msaa)
    {
        color.texture         = gMap.msaa;
        color.store_op        = SDL_GPU_STOREOP_RESOLVE;
        color.resolve_texture = gMap.color;
    }
    else
    {
        color.texture  = gMap.color;
        color.store_op = SDL_GPU_STOREOP_STORE;
    }
    ShadowCascadeData noShadows = {0};
    RenderSceneForward(&cmd, &(ScenePassContext){
        .colorTargets    = &color,
        .numColorTargets = 1u,
        .depthTarget     = &depth,
        .shadowCascades  = noShadows,
        .viewProj        = viewProj
    }, MAP_RENDER, MAP_RENDER, 0u, 0u);
}

void TerrainMap_Render(void)
{
    if (!gMap.requested || ProfilerGpuCapturing()) return; // a gpu capture splits passes, try again after it
    if (gMap.grassJob && !JobSystem_IsJobDone(tGetTerrainJobSystem(), gMap.grassJob)) return; // blades still being placed
    gMap.requested = false;
    const tChunk* chunks[MAP_MAX_CHUNKS];
    u32 count, hash;
    if (!GetActiveScene() || !tGetEnabled() || !GatherChunks(gMap.tileX, gMap.tileZ, chunks, &count, &hash)) return;
    if (!EnsureTargets()) { AX_WARN("map capture without targets: %s", SDL_GetError()); return; }
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!cmd) { AX_WARN("map capture without a command buffer: %s", SDL_GetError()); return; }

    // the camera's terrain draw list is frustum culled, the tile gets its own and the camera's comes back after
    static TerrainChunkDraw saved[MAX_TERRAIN_CHUNK_DRAWS];
    static TerrainChunkDraw draws[MAP_MAX_CHUNKS];
    u32 savedVisible = g_NumTerrainChunkDraws, savedCount = g_NumTerrainShadowDraws;
    MemCopy(saved, g_TerrainChunkDraws, savedCount * sizeof(TerrainChunkDraw));
    for (u32 i = 0; i < count; i++)
    {
        const tChunk* chunk = chunks[i];
        draws[i] = (TerrainChunkDraw){
            .firstIndex = chunk->mesh.indices.first,
            .indexCount = chunk->mesh.indices.count,
            .baseVertex = (s32)chunk->mesh.vertices.first,
            .chunkXY    = (u32)(u16)(s16)(chunk->min.x / T_CHUNK_CELLS) | ((u32)(u16)(s16)(chunk->min.y / T_CHUNK_CELLS) << 16),
            .chunkZ     = (u32)(u16)(s16)(chunk->min.z / T_CHUNK_CELLS)
        };
    }
    RendererSetTerrainChunkDraws(draws, count, count);
    UploadGrass(cmd);

    Camera savedCamera = g_Camera;
    f32 savedBrush = g_TerrainBrushPosRadius[3];
    bool savedLate = g_LateDrawsActive;
    g_TerrainBrushPosRadius[3] = 0.0f;
    g_LateDrawsActive = false;
    g_MapCapture = g_ReflectionProbeCapture = true;
    DrawTile(cmd, SetTopCamera(gMap.tileX, gMap.tileZ));
    g_MapCapture = g_ReflectionProbeCapture = false;
    g_LateDrawsActive = savedLate;
    g_TerrainBrushPosRadius[3] = savedBrush;
    g_Camera = savedCamera;
    RendererSetTerrainChunkDraws(saved, savedVisible, savedCount);

    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUTexture(copy,
        &(SDL_GPUTextureRegion){ .texture = gMap.color, .w = MAP_RENDER, .h = MAP_RENDER, .d = 1 },
        &(SDL_GPUTextureTransferInfo){ .transfer_buffer = gMap.download });
    SDL_DownloadFromGPUTexture(copy,
        &(SDL_GPUTextureRegion){ .texture = gMap.prepass, .w = MAP_RENDER, .h = MAP_RENDER, .d = 1 },
        &(SDL_GPUTextureTransferInfo){ .transfer_buffer = gMap.download, .offset = MAP_BYTES });
    SDL_EndGPUCopyPass(copy);
    gMap.fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!gMap.fence) AX_WARN("map capture not submitted: %s", SDL_GetError());
}

// linear hdr to a display byte, the filmic curve fit of ACES
static u32 ToneByte(f32 x)
{
    x *= MAP_EXPOSURE;
    f32 mapped = (x * (2.51f * x + 0.03f)) / (x * (2.43f * x + 0.59f) + 0.14f);
    return (u32)(SDL_powf(Clampf32(mapped, 0.0f, 1.0f), 1.0f / 2.2f) * 255.0f + 0.5f);
}

TerrainMapResult Terrain_MapCaptureResult(u32* rgba)
{
    if (gMap.requested) return TerrainMapResult_Pending;
    if (!gMap.fence) return TerrainMapResult_None;
    if (!SDL_QueryGPUFence(g_GPUDevice, gMap.fence)) return TerrainMapResult_Pending;
    SDL_ReleaseGPUFence(g_GPUDevice, gMap.fence);
    gMap.fence = NULL;
    const u16* mapped = (const u16*)SDL_MapGPUTransferBuffer(g_GPUDevice, gMap.download, false);
    if (!mapped) { AX_WARN("map capture not mapped: %s", SDL_GetError()); return TerrainMapResult_None; }
    const f32* depths = (const f32*)((const u8*)mapped + MAP_BYTES);
    for (u32 y = 0; y < TERRAIN_MAP_PIXELS; y++)
    for (u32 x = 0; x < TERRAIN_MAP_PIXELS; x++)
    {
        f32 sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        f32 nearest = 0.0f; // reversed-Z, the largest is the highest
        for (u32 s = 0; s < 4u; s++)
        {
            size_t at = ((size_t)y * 2u + (s >> 1)) * MAP_RENDER + x * 2u + (s & 1u);
            for (u32 c = 0; c < 4u; c++) sum[c] += HalfToFloat(mapped[at * 4u + c]);
            nearest = Maxf32(nearest, depths[at]);
        }
        u32 height = 0u;
        if (sum[3] > 0.0f)
        {
            // grass is not in the prepass, the ground under it is
            f32 world = gMap.cameraY - (gMap.farZ - nearest * (gMap.farZ - gMap.nearZ));
            height = 1u + (u32)Clampf32((world - TERRAIN_MAP_HEIGHT_MIN) / TERRAIN_MAP_HEIGHT_STEP, 0.0f, 254.0f);
        }
        rgba[y * TERRAIN_MAP_PIXELS + x] = ToneByte(sum[0] * 0.25f) | (ToneByte(sum[1] * 0.25f) << 8) |
                                           (ToneByte(sum[2] * 0.25f) << 16) | (height << 24);
    }
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, gMap.download);
    return TerrainMapResult_Ready;
}

void TerrainMap_Destroy(void)
{
    if (gMap.grassJob) JobSystem_WaitJob(tGetTerrainJobSystem(), gMap.grassJob); // it writes into gMap.grass
    if (gMap.grass) DeAllocTLSF(gMap.grass);
    if (gMap.bladeBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, gMap.bladeBuffer);
    if (gMap.chunkBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, gMap.chunkBuffer);
    if (gMap.drawBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, gMap.drawBuffer);
    if (gMap.grassUpload) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, gMap.grassUpload);
    if (gMap.fence)
    {
        SDL_WaitForGPUFences(g_GPUDevice, true, &gMap.fence, 1);
        SDL_ReleaseGPUFence(g_GPUDevice, gMap.fence);
    }
    ReleaseTargets();
    if (gMap.download) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, gMap.download);
    SDL_memset(&gMap, 0, sizeof(gMap));
}

void Terrain_MapCompose(const TerrainMapView* view, SDL_GPUTexture* target)
{
    if (!g_Pipelines[Pipeline_TerrainMap] || !view->atlas || !view->lookup || !target) return;
    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!cmd) { AX_WARN("map view without a command buffer: %s", SDL_GetError()); return; }
    SDL_GPUColorTargetInfo color = { .texture = target, .load_op = SDL_GPU_LOADOP_DONT_CARE, .store_op = SDL_GPU_STOREOP_STORE,
                                     .cycle = true };
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &color, 1, NULL);
    SDL_BindGPUGraphicsPipeline(pass, g_Pipelines[Pipeline_TerrainMap]);
    SDL_GPUTextureSamplerBinding textures[2] = {
        { .texture = view->atlas,  .sampler = g_RenderState.linearClampSampler },
        { .texture = view->lookup, .sampler = g_RenderState.linearClampSampler }
    };
    SDL_BindGPUFragmentSamplers(pass, 0, textures, 2);
    f32 params[16] = {
        view->centerX, view->centerZ, view->metersPerPixel, view->time,
        (f32)view->width, (f32)view->height, (f32)view->atlasTiles, TERRAIN_MAP_HEIGHT_STEP,
        (f32)view->lookupX, (f32)view->lookupZ, TERRAIN_MAP_METERS, (f32)TERRAIN_MAP_LOOKUP,
        (f32)view->tilePixels, 0.0f, 0.0f, 0.0f
    };
    SDL_PushGPUFragmentUniformData(cmd, 0, params, sizeof(params));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
    SDL_SubmitGPUCommandBuffer(cmd);
}
