#include "Include/Terrain.h"
#include "Include/ShaderPack.h"
#include "Source/Terrain/TerrainInternal.h"
#include "Source/Rendering/RenderingInternal.h"
#include "Include/Graphics.h"
#include "Include/BasisCompressWrapper.h"
#include "Include/BasisBinding.h"
#include "Include/Random.h"
#include "Math/Noise.h"
#include "SDL3/SDL_timer.h"
#include "SDL3/SDL_atomic.h"

#define GRASS_MAX_DEPTH       6.0f   // below the generated surface, keeps caves and pits bare
#define GRASS_ISLAND_MAX      0.02f
#define GRASS_GRID            45     // jittered cells per chunk axis, 45*45 <= GRASS_PER_CHUNK
#define GRASS_JITTER          0.9f   // in cells
#define GRASS_NOISE_AXIS      20     // 1m noise samples, covers 0..16 for bilinear reads
#define GRASS_HEIGHT_SPACING  4      // meters between height samples, the depth test is coarse
#define GRASS_HEIGHT_ROWS     5      // covers 0..16
#define GRASS_HEIGHT_STRIDE   8      // samples per row, a SIMD multiple
#define GRASS_NOISE_FREQUENCY 0.06f
#define GRASS_RARITY          0.38f  // higher leaves more bare ground
#define GRASS_PATCH_SOFTNESS  0.1f   // half width of the thinning band at patch edges
#define GRASS_NOISE_SEED      0x6A55u
#define GRASS_BLADE_EXTENT    0.7f
#define GRASS_BLADE_HEIGHT    2.0f
#define GRASS_SCALE_MIN       0.4f
#define GRASS_SCALE_MAX       1.0f
#define TERRAIN_GRASS_SIZE    512
#define GRASS_STAGE_BYTES     (T_GRASS_MAX_JOBS * T_GRASS_STAGE_STRIDE)
#define GRASS_DRAW_BYTES      (T_GRASS_MAX_DRAWS * sizeof(SDL_GPUIndirectDrawCommand))

//------------------------------------------------------------------------
// bare ground
// areas without blades, read by the chunk jobs on the workers, written on the main thread. the lists are short, a
// job copies the ones near its chunk under the lock and tests blades against its copy
#define GRASS_CLEAR_PIECES  768u
#define GRASS_CLEAR_PATCHES 128u
#define GRASS_CLEAR_NEAR    96u // areas near one chunk

typedef struct GrassVSParams_
{
    mat4x4 view;
    mat4x4 proj;
    f32 cameraTime[4];
    f32 grassParams[4]; // view distance, scale min, scale max, pusher count
    v128f pushers[TERRAIN_GRASS_MAX_PUSHERS];
} GrassVSParams;

// four surface candidates waiting for the SIMD material test
typedef struct GrassBatch_
{
    ALIGNSIMD f32 x[4];
    ALIGNSIMD f32 y[4];
    ALIGNSIMD f32 z[4];
    ALIGNSIMD f32 nx[4];
    ALIGNSIMD f32 ny[4];
    ALIGNSIMD f32 nz[4];
    u32 num;
} GrassBatch;

typedef struct GrassOutput_
{
    GrassInstance* instances;
    float3 origin;
    float3 aabbMin;
    float3 aabbMax;
    u32 count;
} GrassOutput;

static TerrainGrassState* tgActive;
static SDL_GPUSampler* tgCardSampler; // clamped: repeat bleeds the opaque blade bases onto the card's top edge
static v128f tgPushers[TERRAIN_GRASS_MAX_PUSHERS];
static u32 tgNumPushers;
static f32 tgWindTime; // sampled once a frame, both grass passes must place the blades identically

static GrassClear      tgClearPieces[GRASS_CLEAR_PIECES];
static u16             tgClearGeneration[GRASS_CLEAR_PIECES];
static GrassClear      tgClearPatches[GRASS_CLEAR_PATCHES];
static u32             tgNextPatch;
static SDL_SpinLock    tgClearLock;

static const char* const grassPaths[2] = {
    "Assets/Textures/Grass0.png",
    "Assets/Textures/Grass1.png"
};

static void GrassClearBounds(const GrassClear* area, float3* mn, float3* mx)
{
    f32 reach = area->reach + 1.0f;
    *mn = (float3){ area->center.x - reach, -1.0e4f, area->center.y - reach };
    *mx = (float3){ area->center.x + reach, 1.0e4f, area->center.y + reach };
}

static GrassClear MakeGrassClear(float3 center, f32 halfX, f32 halfZ, f32 yaw, f32 soft, u32 shape)
{
    GrassClear area = {
        .center = { center.x, center.z }, .halfX = halfX, .halfZ = halfZ, .sinA = Sin(yaw), .cosA = Cos(yaw),
        .soft = Maxf32(soft, 0.0f), .shape = shape
    };
    area.reach = (shape == 1u ? Sqrtf(halfX * halfX + halfZ * halfZ) : halfX) + area.soft;
    return area;
}

u32 Terrain_ClearGrass(float3 center, f32 halfX, f32 halfZ, f32 yaw, f32 soft)
{
    GrassClear area = MakeGrassClear(center, halfX, halfZ, yaw, soft, 1u);
    u32 slot = GRASS_CLEAR_PIECES;
    SDL_LockSpinlock(&tgClearLock);
    for (u32 i = 0; i < GRASS_CLEAR_PIECES && slot == GRASS_CLEAR_PIECES; i++)
        if (!tgClearPieces[i].shape) slot = i;
    if (slot < GRASS_CLEAR_PIECES) tgClearPieces[slot] = area;
    u32 handle = slot < GRASS_CLEAR_PIECES ? ((u32)tgClearGeneration[slot] << 16) | (slot + 1u) : 0u;
    SDL_UnlockSpinlock(&tgClearLock);
    if (!handle) { AX_WARN("no free grass clear slot"); return 0u; }

    float3 mn, mx;
    GrassClearBounds(&area, &mn, &mx);
    tInvalidateGrass(mn, mx);
    return handle;
}

void Terrain_RestoreGrass(u32 handle)
{
    u32 slot = (handle & 0xFFFFu) - 1u;
    if (!handle || slot >= GRASS_CLEAR_PIECES) return;
    SDL_LockSpinlock(&tgClearLock);
    GrassClear area = tgClearPieces[slot];
    bool valid = area.shape && tgClearGeneration[slot] == (u16)(handle >> 16);
    if (valid)
    {
        tgClearPieces[slot].shape = 0u;
        tgClearGeneration[slot]++;
    }
    SDL_UnlockSpinlock(&tgClearLock);
    if (!valid) return;

    float3 mn, mx;
    GrassClearBounds(&area, &mn, &mx);
    tInvalidateGrass(mn, mx);
}

void Terrain_ClearGrassPatch(float3 center, f32 radius, f32 soft)
{
    GrassClear area = MakeGrassClear(center, radius, radius, 0.0f, soft, 2u);
    SDL_LockSpinlock(&tgClearLock);
    tgClearPatches[tgNextPatch++ % GRASS_CLEAR_PATCHES] = area;
    SDL_UnlockSpinlock(&tgClearLock);

    float3 mn, mx;
    GrassClearBounds(&area, &mn, &mx);
    tInvalidateGrass(mn, mx);
}

u32 Terrain_GetGrassPatches(TerrainGrassPatch* out, u32 capacity)
{
    u32 count = 0u;
    SDL_LockSpinlock(&tgClearLock);
    for (u32 i = 0; i < GRASS_CLEAR_PATCHES && count < capacity; i++)
    {
        const GrassClear* area = &tgClearPatches[(tgNextPatch + i) % GRASS_CLEAR_PATCHES]; // the ring, oldest first
        if (!area->shape) continue;
        out[count++] = (TerrainGrassPatch){ { area->center.x, 0.0f, area->center.y }, area->halfX, area->soft };
    }
    SDL_UnlockSpinlock(&tgClearLock);
    return count;
}

void Terrain_SetGrassPatches(const TerrainGrassPatch* patches, u32 count)
{
    count = Minu32(count, GRASS_CLEAR_PATCHES);
    SDL_LockSpinlock(&tgClearLock);
    MemSet(tgClearPatches, 0, sizeof(tgClearPatches));
    for (u32 i = 0; i < count; i++)
        tgClearPatches[i] = MakeGrassClear(patches[i].center, patches[i].radius, patches[i].radius, 0.0f, patches[i].soft, 2u);
    tgNextPatch = count;
    SDL_UnlockSpinlock(&tgClearLock);
    tInvalidateGrass((float3){ -1.0e6f, -1.0e6f, -1.0e6f }, (float3){ 1.0e6f, 1.0e6f, 1.0e6f });
}

void Terrain_RestoreAllGrass(void)
{
    SDL_LockSpinlock(&tgClearLock);
    for (u32 i = 0; i < GRASS_CLEAR_PIECES; i++)
        if (tgClearPieces[i].shape) { tgClearPieces[i].shape = 0u; tgClearGeneration[i]++; }
    MemSet(tgClearPatches, 0, sizeof(tgClearPatches));
    SDL_UnlockSpinlock(&tgClearLock);
    tInvalidateGrass((float3){ -1.0e6f, -1.0e6f, -1.0e6f }, (float3){ 1.0e6f, 1.0e6f, 1.0e6f });
}

// the areas that can touch a chunk's columns, copied for the job
static u32 GrassClearsNear(int3 chunkMin, GrassClear* out)
{
    f32 minX = (f32)chunkMin.x, minZ = (f32)chunkMin.z, maxX = minX + (f32)T_CHUNK_CELLS, maxZ = minZ + (f32)T_CHUNK_CELLS;
    u32 count = 0u;
    SDL_LockSpinlock(&tgClearLock);
    for (u32 i = 0; i < GRASS_CLEAR_PIECES + GRASS_CLEAR_PATCHES && count < GRASS_CLEAR_NEAR; i++)
    {
        const GrassClear* area = i < GRASS_CLEAR_PIECES ? &tgClearPieces[i] : &tgClearPatches[i - GRASS_CLEAR_PIECES];
        if (!area->shape) continue;
        if (area->center.x + area->reach < minX || area->center.x - area->reach > maxX ||
            area->center.y + area->reach < minZ || area->center.y - area->reach > maxZ) continue;
        out[count++] = *area;
    }
    SDL_UnlockSpinlock(&tgClearLock);
    return count;
}

// 0..1, the share of blades removed at x, z
static f32 GrassClearedAt(const GrassClear* areas, u32 count, f32 x, f32 z)
{
    f32 cleared = 0.0f;
    for (u32 i = 0; i < count; i++)
    {
        const GrassClear* a = &areas[i];
        f32 dx = x - a->center.x, dz = z - a->center.y;
        if (dx * dx + dz * dz > a->reach * a->reach) continue; // foliage brings many areas, most are far
        f32 outside; // meters beyond the edge, negative inside
        if (a->shape == 1u)
        {
            f32 lx = dx * a->cosA + dz * a->sinA, lz = -dx * a->sinA + dz * a->cosA;
            outside = Maxf32(Absf32(lx) - a->halfX, Absf32(lz) - a->halfZ);
        }
        else outside = Sqrtf(dx * dx + dz * dz) - a->halfX;

        f32 amount = 1.0f;
        if (outside > 0.0f)
        {
            f32 t = a->soft > 0.0f ? Minf32(outside / a->soft, 1.0f) : 1.0f;
            amount = 1.0f - t * t * (3.0f - 2.0f * t);
        }
        cleared = Maxf32(cleared, amount);
    }
    return cleared;
}


static f32 TerrainGrassSampleNoise(const f32* noise, s32 stride, f32 x, f32 z)
{
    s32 ix = (s32)x, iz = (s32)z;
    const f32* n = noise + ix * stride + iz;
    f32 a = Lerpf32(n[0], n[1], z - (f32)iz);
    f32 b = Lerpf32(n[stride], n[stride + 1], z - (f32)iz);
    return Lerpf32(a, b, x - (f32)ix);
}

// 0..1 share of dry blades from the mud under them: none up to a quarter mud, all from three quarters
static f32 GrassMudAmount(u32 material)
{
    u32 primary = material & 0xFFu, secondary = (material >> 8) & 0xFFu;
    f32 weight = (f32)((material >> 16) & 0xFFu) / 255.0f;
    f32 mud = 0.0f;
    if (primary == T_DIRT_LAYER) mud = weight;
    else if (secondary == T_DIRT_LAYER) mud = 1.0f - weight;
    return Clampf32((mud - 0.25f) * 2.0f, 0.0f, 1.0f);
}

// keeps the candidates standing on grass or mud material, in order
static void TerrainGrassFlushBatch(GrassBatch* batch, GrassOutput* out)
{
    if (batch->num == 0u) return;
    for (u32 i = batch->num; i < 4u; i++) // pad the unused lanes
    {
        batch->x[i] = batch->x[0];   batch->y[i] = batch->y[0];   batch->z[i] = batch->z[0];
        batch->nx[i] = batch->nx[0]; batch->ny[i] = batch->ny[0]; batch->nz[i] = batch->nz[0];
    }

    Vec3W position = { VecLoad(batch->x), VecLoad(batch->y), VecLoad(batch->z) };
    Vec3W normal = { VecLoad(batch->nx), VecLoad(batch->ny), VecLoad(batch->nz) };
    v128u materials = tTerrainMaterial(position, normal, VecZero(), tTerrainSeaLevelNoise(position.x, position.z));
    ALIGNSIMD f32 island[4];
    ALIGNSIMD f32 desert[4];
    ALIGNSIMD f32 mountain[4];
    VecStore(island, TD_IslandFadeV(position.x, position.z));
    TDBiome biome = TD_BiomeV(position.x, position.z);
    VecStore(desert, biome.desert);
    VecStore(mountain, biome.mountain);

    for (u32 i = 0; i < batch->num; i++)
    {
        u32 primaryLayer = VeciGetN(materials, i) & 0xFFu;
        bool alpine = mountain[i] >= 0.5f;
        bool grassy = alpine ? batch->ny[i] >= T_MOUNTAIN_FLAT : primaryLayer == T_GRASS_LAYER || primaryLayer == T_DIRT_LAYER;
        if (!grassy || island[i] > GRASS_ISLAND_MAX) continue;

        float3 root = { batch->x[i], batch->y[i], batch->z[i] };
        // the grass dies out toward the desert, the chance is the blade's own so rebuilds keep it
        u32 bladeHash = WangHash((u32)(s32)(root.x * 16.0f) * 73856093u ^ (u32)(s32)(root.z * 16.0f) * 19349663u);
        if (desert[i] > 0.0f && NextFloat01(bladeHash) < desert[i] * 2.0f) continue;
        if (alpine && (bladeHash & 1u)) continue; // half as dense, the mountain ground is grass mixed with dirt
        GrassInstance* instance = &out->instances[out->count++];
        instance->positionXY = MakeHalf2(FloatToHalf(root.x - out->origin.x), FloatToHalf(root.y - out->origin.y));
        instance->positionZChunkIndex = (u32)FloatToHalf(root.z - out->origin.z);
        // blades on mud and on mountains are drawn dry, in a blend band the share of dry ones follows the amount
        f32 dry = Maxf32(mountain[i], GrassMudAmount(VeciGetN(materials, i)));
        if (NextFloat01(WangHash(bladeHash)) < dry) instance->positionZChunkIndex |= T_GRASS_DRY_BIT;
        out->aabbMin = F3Min(out->aabbMin, root);
        out->aabbMax = F3Max(out->aabbMax, root);
    }
    batch->num = 0u;
}

u32 Terrain_BuildChunkGrass(int3 chunkMin, const s8* density, const GrassClear* foliage, u32 numFoliage,
                            GrassInstance* instances, float3* outMin, float3* outMax)
{
    // 2x2 interleave: the first quarter of the blades is every other cell on both axes and
    // the first half is a checkerboard. each pass is shuffled, so any other prefix length
    // (the density setting) stays spread over the whole chunk too
    static const u8 passX[4] = { 0, 1, 1, 0 };
    static const u8 passZ[4] = { 0, 1, 0, 1 };
    const TerrainGenParams* params = Terrain_GetGenParams();
    f32 cellSize = (f32)T_CHUNK_CELLS * T_VOXEL_SIZE / (f32)GRASS_GRID;
    GrassOutput out = {
        .instances = instances,
        .origin = { (f32)chunkMin.x, (f32)chunkMin.y, (f32)chunkMin.z },
        .aabbMin = { 1e30f, 1e30f, 1e30f },
        .aabbMax = { -1e30f, -1e30f, -1e30f }
    };

    ALIGNSIMD f32 existance[GRASS_NOISE_AXIS * GRASS_NOISE_AXIS];
    ALIGNSIMD f32 rarity[GRASS_NOISE_AXIS * GRASS_NOISE_AXIS];
    ALIGNSIMD f32 height[GRASS_HEIGHT_ROWS * GRASS_HEIGHT_STRIDE];
    Foliage_GetExistance(chunkMin.x, chunkMin.z, GRASS_NOISE_AXIS, GRASS_NOISE_FREQUENCY, GRASS_NOISE_SEED, existance);
    Foliage_GetRarityGate(chunkMin.x, chunkMin.z, GRASS_NOISE_AXIS, GRASS_RARITY, rarity, GRASS_NOISE_SEED);
    for (s32 x = 0; x < GRASS_HEIGHT_ROWS; x++)
    for (s32 z = 0; z < GRASS_HEIGHT_STRIDE; z += 4)
    {
        v128f worldZ = VecAdd(VecSet1(out.origin.z + (f32)(z * GRASS_HEIGHT_SPACING)), VecMulf(Vec0123(), (f32)GRASS_HEIGHT_SPACING));
        VecStore(height + x * GRASS_HEIGHT_STRIDE + z,
                 TD_HeightV(VecSet1(out.origin.x + (f32)(x * GRASS_HEIGHT_SPACING)), worldZ));
    }
    f32 maxDepth = GRASS_MAX_DEPTH + TD_ROCK_REACH + (params ? TD_CarveReach(params->carveAmplitude) : 0.0f);

    s32 cx = FloorDiv(chunkMin.x, T_CHUNK_CELLS);
    s32 cz = FloorDiv(chunkMin.z, T_CHUNK_CELLS);
    // the lanes start apart, so x, z and chance are independent
    v128u seed = WangHashx4(VeciAdd(VeciSet1((u32)cx * 73856093u ^ (u32)cz * 19349663u), VeciSetR(1, 234097, 12345, 314159265)));
    GrassClear clears[GRASS_CLEAR_NEAR];
    u32 numClears = GrassClearsNear(chunkMin, clears);
    GrassBatch batch = {0};
    for (u32 pass = 0u; pass < 4u; pass++)
    {
        u32 passStart = out.count;
        for (u32 ix = passX[pass]; ix < GRASS_GRID; ix += 2u)
        for (u32 iz = passZ[pass]; iz < GRASS_GRID; iz += 2u)
        {
            f32 localX = ((f32)ix + 0.5f + (NextFloat01(VeciGetX(seed)) - 0.5f) * GRASS_JITTER) * cellSize;
            f32 localZ = ((f32)iz + 0.5f + (NextFloat01(VeciGetY(seed)) - 0.5f) * GRASS_JITTER) * cellSize;
            f32 chance = NextFloat01(VeciGetZ(seed));
            seed = WangHashx4(seed);

            // patch gate first, it is the cheapest test
            f32 gate = TerrainGrassSampleNoise(rarity, GRASS_NOISE_AXIS, localX, localZ);
            f32 cover = TerrainGrassSampleNoise(existance, GRASS_NOISE_AXIS, localX, localZ) - gate + GRASS_PATCH_SOFTNESS;
            if (chance * 2.0f * GRASS_PATCH_SOFTNESS >= cover) continue;

            if (numClears || numFoliage)
            {
                // the chance is the blade's own, so the thinning is stable when the chunk is built again
                f32 worldX = out.origin.x + localX, worldZ = out.origin.z + localZ;
                f32 cleared = Maxf32(GrassClearedAt(clears, numClears, worldX, worldZ),
                                     GrassClearedAt(foliage, numFoliage, worldX, worldZ));
                if (cleared >= 1.0f || (cleared > 0.0f && NextFloat01(WangHash(((u32)ix << 8) ^ (u32)iz ^ (u32)cx * 2654435761u ^ (u32)cz * 40503u)) < cleared))
                    continue;
            }

            f32 localY; float3 normal;
            if (!TD_ColumnSurface(density, localX, localZ, &localY, &normal)) continue;
            f32 worldY = out.origin.y + localY;
            f32 surfaceHeight = TerrainGrassSampleNoise(height, GRASS_HEIGHT_STRIDE,
                                                        localX / GRASS_HEIGHT_SPACING, localZ / GRASS_HEIGHT_SPACING);
            if (worldY < surfaceHeight - maxDepth) continue;

            u32 lane = batch.num++;
            batch.x[lane] = out.origin.x + localX;
            batch.y[lane] = worldY;
            batch.z[lane] = out.origin.z + localZ;
            batch.nx[lane] = normal.x;
            batch.ny[lane] = normal.y;
            batch.nz[lane] = normal.z;
            if (batch.num == 4u) TerrainGrassFlushBatch(&batch, &out);
        }
        TerrainGrassFlushBatch(&batch, &out);

        u32 shuffleRnd = VeciGetW(seed);
        for (u32 i = out.count; i > passStart + 1u; i--)
        {
            u32 other = passStart + PCG2Next(&shuffleRnd) % (i - passStart);
            GrassInstance swap = instances[i - 1u];
            instances[i - 1u] = instances[other];
            instances[other] = swap;
        }
    }

    if (out.count == 0u)
    {
        *outMin = *outMax = out.origin;
        return 0u;
    }

    *outMin = (float3){ out.aabbMin.x - GRASS_BLADE_EXTENT, out.aabbMin.y, out.aabbMin.z - GRASS_BLADE_EXTENT };
    *outMax = (float3){ out.aabbMax.x + GRASS_BLADE_EXTENT, out.aabbMax.y + GRASS_BLADE_HEIGHT, out.aabbMax.z + GRASS_BLADE_EXTENT };
    return out.count;
}

static void TerrainGrassCreatePipeline(TerrainGrassState* tf)
{
    SDL_GPUVertexAttribute grassAttr = { .location = 0, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT2, .offset = 0 };
    SDL_GPUVertexInputState grassInput = {
        .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){ 0, sizeof(GrassInstance), SDL_GPU_VERTEXINPUTRATE_INSTANCE, 0 },
        .num_vertex_buffers = 1,
        .vertex_attributes = &grassAttr,
        .num_vertex_attributes = 1
    };

    SDL_GPUShader* vert = ShaderPackCreateVertex("GrassVert");
    SDL_GPUShader* frag = ShaderPackCreateFragment("GrassFrag");
    CHECK_CREATE(vert, "Grass Vertex Shader");
    CHECK_CREATE(frag, "Grass Fragment Shader");

    tf->pipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader = vert,
        .fragment_shader = frag,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP, // 4 corners per blade, Grass.hlsl kCorners
        .target_info = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT },
            .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target = true
        },
        .rasterizer_state = (SDL_GPURasterizerState){ .cull_mode = SDL_GPU_CULLMODE_NONE },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test = true,
            .enable_depth_write = true,
            .compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = g_RenderState.sceneSampleCount },
        .vertex_input_state = grassInput
    });
    CHECK_CREATE(tf->pipeline, "Terrain Grass Pipeline");
    tf->sampleCount = g_RenderState.sceneSampleCount;

    SDL_GPUShader* depthFrag = ShaderPackCreateShader("GrassDepthFrag", SDL_GPU_SHADERSTAGE_FRAGMENT, "depthFrag");
    CHECK_CREATE(depthFrag, "Grass Depth Fragment Shader");

    // always single sampled, it writes the prepass depth textures
    tf->depthPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader = vert,
        .fragment_shader = depthFrag,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP, // 4 corners per blade, Grass.hlsl kCorners
        .target_info = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT },
            .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target = true
        },
        .rasterizer_state = (SDL_GPURasterizerState){ .cull_mode = SDL_GPU_CULLMODE_NONE },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test = true,
            .enable_depth_write = true,
            .compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .vertex_input_state = grassInput
    });
    CHECK_CREATE(tf->depthPipeline, "Terrain Grass Depth Pipeline");
    SDL_ReleaseGPUShader(g_GPUDevice, vert);
    SDL_ReleaseGPUShader(g_GPUDevice, frag);
    SDL_ReleaseGPUShader(g_GPUDevice, depthFrag);
}

static void TerrainGrassResetSlots(TerrainGrassState* tg)
{
    tg->freeCount = 0u;
    for (u32 i = 0; i < T_GRASS_MAX_SLOTS; i++)
        tg->freeSlots[tg->freeCount++] = (u16)(T_GRASS_MAX_SLOTS - 1u - i);
}

void TerrainGrass_ReloadShaders(void)
{
    TerrainGrassState* tg = tgActive;
    if (!tg || !tg->initialized) return;

    if (tg->pipeline)      SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->pipeline);
    if (tg->depthPipeline) SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->depthPipeline);
    TerrainGrassCreatePipeline(tg);
}

bool TerrainGrass_Init(TerrainGrassState* tg)
{
    if (!tg) return false;
    if (tg->initialized) { tgActive = tg; return true; }
    if (!g_GPUDevice) return false;

    MemSet(tg, 0, sizeof(*tg));
    TerrainGrassResetSlots(tg);

    tg->grassBuffer = CreateBuffer(NULL, sizeof(GrassInstance) * T_MAX_GRASS, BVertexBit, "TerrainGrassBuffer");
    tg->chunkBuffer = CreateBuffer(NULL, sizeof(TerrainGrassChunkInfo) * T_GRASS_MAX_SLOTS, BReadRasterBit, "TerrainGrassChunks");
    tg->indirectBuffer = CreateBuffer(NULL, sizeof(SDL_GPUIndirectDrawCommand) * T_GRASS_MAX_DRAWS, BIndirectBit, "TerrainGrassIndirect");
    TerrainGrassCreatePipeline(tg);
    tg->transfer = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
        .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
        .size  = (u32)(GRASS_STAGE_BYTES + GRASS_DRAW_BYTES)
    });
    CHECK_CREATE(tg->transfer, "Terrain Grass Transfer");
    tgCardSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter     = SDL_GPU_FILTER_LINEAR,
        .mag_filter     = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode    = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR,
        .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .max_lod        = 12.0f
    });
    CHECK_CREATE(tgCardSampler, "Terrain Grass Sampler");
    // grass art is grayscale, only red and alpha are stored
#if BASIS_MOBILE_CONTENT
    tg->grassLayers = basis_load_or_build_texture_array(grassPaths, NULL, 2u, TERRAIN_GRASS_SIZE, true,
                                                        "Assets/Textures/Grass.m.basis", BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_RED_ALPHA, "TerrainGrass");
#else
    basis_build_texture_array_file(grassPaths, NULL, 2u, TERRAIN_GRASS_SIZE, true, // the mobile variant android and web ship
                                   "Assets/Textures/Grass.m.basis", BASIS_FORMAT_XUASTC_8X8 | BASIS_FLAG_RED_ALPHA);
    tg->grassLayers = basis_load_or_build_texture_array(grassPaths, NULL, 2u, TERRAIN_GRASS_SIZE, true,
                                                        "Assets/Textures/Grass.basis", BASIS_FLAG_RED_ALPHA, "TerrainGrass");
#endif
    tg->initialized = true;
    tgActive = tg;
    return true;
}

void TerrainGrass_Clear(TerrainGrassState* tg)
{
    if (!tg || !tg->initialized) return;
    TerrainGrassResetSlots(tg);
    tg->drawCount = 0u;
}

void TerrainGrass_Destroy(TerrainGrassState* tg)
{
    if (!tg || !tg->initialized) return;
    if (tg->pipeline)       SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->pipeline);
    if (tg->depthPipeline)  SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->depthPipeline);
    if (tg->grassBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, tg->grassBuffer);
    if (tg->chunkBuffer)    SDL_ReleaseGPUBuffer(g_GPUDevice, tg->chunkBuffer);
    if (tg->indirectBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, tg->indirectBuffer);
    if (tg->transfer)       SDL_ReleaseGPUTransferBuffer(g_GPUDevice, tg->transfer);
    ReleaseTexture(&tg->grassLayers);
    if (tgCardSampler)      SDL_ReleaseGPUSampler(g_GPUDevice, tgCardSampler);
    tgCardSampler = NULL;
    if (tgActive == tg) tgActive = NULL;
    MemSet(tg, 0, sizeof(*tg));
}

void TerrainGrass_BeginFrame(TerrainGrassState* tg, const FrustumPlanes* frustum)
{
    if (!TerrainGrass_Init(tg)) return;
    tg->drawCount = 0u;
    tg->frustum = *frustum;
    tgWindTime = (f32)SDL_GetTicks() * 0.001f;
}

static u8* TerrainGrassMap(TerrainGrassState* tg)
{
    if (!tg->mapped)
        tg->mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, tg->transfer, true);
    return tg->mapped;
}

// stages the chunk, TerrainGrass_EndFrame copies everything to the gpu in one pass
bool TerrainGrass_UploadChunk(TerrainGrassState* tg, TerrainGrassChunk* chunk, const GrassInstance* src)
{
    if (!tg || !tg->initialized || !chunk || !src || chunk->count == 0u) return false;
    if (chunk->slot != UINT32_MAX) return true;
    if (tg->freeCount == 0u || tg->numStaged >= T_GRASS_MAX_JOBS) return false;
    u8* mapped = TerrainGrassMap(tg);
    if (!mapped) { AX_WARN("terrain grass transfer map failed"); return false; }

    u32 slot = tg->freeSlots[--tg->freeCount];
    u8* stage = mapped + tg->numStaged * T_GRASS_STAGE_STRIDE;
    GrassInstance* instances = (GrassInstance*)stage;
    for (u32 i = 0; i < chunk->count; i++) {
        instances[i].positionXY = src[i].positionXY;
        instances[i].positionZChunkIndex = (src[i].positionZChunkIndex & (T_GRASS_DRY_BIT | 0xFFFFu)) | (slot << 16);
    }

    TerrainGrassChunkInfo info = { .origin = { chunk->origin.x, chunk->origin.y, chunk->origin.z, 0.0f } };
    MemCopy(stage + GRASS_PER_CHUNK * sizeof(GrassInstance), &info, sizeof(info));
    tg->stagedSlots[tg->numStaged] = (u16)slot;
    tg->stagedCounts[tg->numStaged] = (u16)chunk->count;
    tg->numStaged++;
    chunk->slot = slot;
    return true;
}

void TerrainGrass_FreeChunk(TerrainGrassState* tg, TerrainGrassChunk* chunk)
{
    if (!chunk) return;
    if (tg && chunk->slot != UINT32_MAX && tg->freeCount < T_GRASS_MAX_SLOTS)
        tg->freeSlots[tg->freeCount++] = (u16)chunk->slot;
    *chunk = (TerrainGrassChunk){ .slot = UINT32_MAX };
}

// any prefix of a chunk covers it evenly (see Terrain_BuildChunkGrass), so density and
// distance lods only shorten the instance count
static u32 TerrainGrassLodCount(const TerrainGrassChunk* chunk)
{
    float3 p = g_Camera.position;
    f32 dx = p.x - Clampf32(p.x, chunk->aabbMin.x, chunk->aabbMax.x);
    f32 dy = p.y - Clampf32(p.y, chunk->aabbMin.y, chunk->aabbMax.y);
    f32 dz = p.z - Clampf32(p.z, chunk->aabbMin.z, chunk->aabbMax.z);
    f32 distSq = dx * dx + dy * dy + dz * dz;
    u32 lod = (u32)(distSq > T_GRASS_NEAR_DISTANCE * T_GRASS_NEAR_DISTANCE) +
              (u32)(distSq > T_GRASS_MID_DISTANCE * T_GRASS_MID_DISTANCE);
    u32 count = (u32)((f32)chunk->count * Saturatef32(g_RenderSettings.grassDensity));
    return count >> lod;
}

void TerrainGrass_AppendDraw(TerrainGrassState* tg, const TerrainGrassChunk* chunk)
{
    if (!tg || !tg->initialized || !chunk || chunk->slot == UINT32_MAX || chunk->count == 0u) return;
    if (!CheckAABBCulled(Vec3Load(&chunk->aabbMin.x), Vec3Load(&chunk->aabbMax.x), tg->frustum.planes)) return;
    if (tg->drawCount >= T_GRASS_MAX_DRAWS) return;
    u32 instances = TerrainGrassLodCount(chunk);
    if (instances == 0u) return;
    tg->draws[tg->drawCount++] = (SDL_GPUIndirectDrawCommand){ 4u, instances, 0u, chunk->slot * GRASS_PER_CHUNK };
}

// one copy pass for the staged chunks and the draw commands, no fence wait: the queue
// orders it before this frame's draws
void TerrainGrass_EndFrame(TerrainGrassState* tg)
{
    if (!tg || !tg->initialized || (tg->drawCount == 0u && tg->numStaged == 0u)) return;
    u8* mapped = TerrainGrassMap(tg);
    if (!mapped) { AX_WARN("terrain grass transfer map failed"); tg->drawCount = 0u; return; }

    u32 drawBytes = tg->drawCount * (u32)sizeof(SDL_GPUIndirectDrawCommand);
    MemCopy(mapped + GRASS_STAGE_BYTES, tg->draws, drawBytes);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, tg->transfer);
    tg->mapped = NULL;

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    if (!cmd) { AX_WARN("terrain grass command buffer: %s", SDL_GetError()); tg->drawCount = 0u; return; }
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    for (u32 i = 0; i < tg->numStaged; i++)
    {
        u32 offset = i * (u32)T_GRASS_STAGE_STRIDE;
        u32 slot = tg->stagedSlots[i];
        u32 bladeBytes = GRASS_PER_CHUNK * (u32)sizeof(GrassInstance);
        SDL_UploadToGPUBuffer(copy,
            &(SDL_GPUTransferBufferLocation){ .transfer_buffer = tg->transfer, .offset = offset },
            &(SDL_GPUBufferRegion){ .buffer = tg->grassBuffer, .offset = slot * bladeBytes,
                                    .size = tg->stagedCounts[i] * (u32)sizeof(GrassInstance) }, false);
        SDL_UploadToGPUBuffer(copy,
            &(SDL_GPUTransferBufferLocation){ .transfer_buffer = tg->transfer, .offset = offset + bladeBytes },
            &(SDL_GPUBufferRegion){ .buffer = tg->chunkBuffer, .offset = slot * (u32)sizeof(TerrainGrassChunkInfo),
                                    .size = sizeof(TerrainGrassChunkInfo) }, false);
    }
    if (drawBytes)
        SDL_UploadToGPUBuffer(copy,
            &(SDL_GPUTransferBufferLocation){ .transfer_buffer = tg->transfer, .offset = (u32)GRASS_STAGE_BYTES },
            &(SDL_GPUBufferRegion){ .buffer = tg->indirectBuffer, .offset = 0, .size = drawBytes }, true);
    SDL_EndGPUCopyPass(copy);
    SDL_SubmitGPUCommandBuffer(cmd);
    tg->numStaged = 0u;
}

void tSetGrassPushers(const v128f* pushers, u32 count)
{
    tgNumPushers = Minu32(count, TERRAIN_GRASS_MAX_PUSHERS);
    MemCopy(tgPushers, pushers, tgNumPushers * sizeof(v128f));
}

static void TerrainGrassDraw(TerrainGrassState* tg, SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUGraphicsPipeline* pipeline)
{
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_GPUBufferBinding instanceBinding = { tg->grassBuffer, 0 };
    SDL_BindGPUVertexBuffers(pass, 0, &instanceBinding, 1);
    // same order as the registers in Grass.hlsl, mobile has no local light shadows
    SDL_GPUTextureSamplerBinding vertexTextures[] = {
        // a map tile has no sun shadows, white reads as lit
        { .texture = g_MapCapture ? g_RenderState.neutralWhite : g_WindowState.tex_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = g_RenderState.skyIrradiance,    .sampler = g_RenderState.skyEnvSampler },
#ifndef IS_MOBILE
        { .texture = g_WindowState.tex_point_shadow_color, .sampler = g_RenderState.shadowSampler },
        { .texture = g_WindowState.tex_spot_shadow_color,  .sampler = g_RenderState.shadowSampler },
#endif
    };
    SDL_BindGPUVertexSamplers(pass, 0, vertexTextures, SDL_arraysize(vertexTextures));
    SDL_GPUBuffer* storage[] = {
        tg->chunkBuffer, g_RenderState.shadowCascadeBuffer, g_RenderState.lightBuffer,
#ifndef IS_MOBILE
        g_RenderState.pointShadowMatrixBuffer, g_RenderState.spotShadowMatrixBuffer,
#endif
    };
    SDL_BindGPUVertexStorageBuffers(pass, 0, storage, SDL_arraysize(storage));
    SDL_GPUTextureSamplerBinding grassTex = { .texture = tg->grassLayers.handle, .sampler = tgCardSampler };
    SDL_BindGPUFragmentSamplers(pass, 0, &grassTex, 1);

    GrassVSParams vs = {0};
    vs.view = g_Camera.view;
    vs.proj = g_Camera.projection;
    vs.cameraTime[0] = g_Camera.position.x;
    vs.cameraTime[1] = g_Camera.position.y;
    vs.cameraTime[2] = g_Camera.position.z;
    vs.cameraTime[3] = tgWindTime;
    vs.grassParams[0] = Clampf32(g_RenderSettings.grassDistance, 0.0f, TERRAIN_GRASS_MAX_DISTANCE);
    vs.grassParams[1] = GRASS_SCALE_MIN;
    vs.grassParams[2] = GRASS_SCALE_MAX;
    vs.grassParams[3] = g_MapCapture ? 0.0f : (f32)tgNumPushers;
    MemCopy(vs.pushers, tgPushers, sizeof(tgPushers));
    SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));

    VertexLighting lighting;
    GetVertexLighting(&lighting);
    SDL_PushGPUVertexUniformData(cmd, 1, &lighting, sizeof(lighting));

    SDL_DrawGPUPrimitivesIndirect(pass, tg->indirectBuffer, 0, tg->drawCount);
}

static bool TerrainGrassVisible(const TerrainGrassState* tg)
{
    return tg && tg->initialized && tg->drawCount != 0u && tg->pipeline && tg->grassLayers.handle;
}

void tRenderGrass(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass)
{
    TerrainGrassState* tg = tgActive;
    if (!TerrainGrassVisible(tg)) return;

    if (tg->sampleCount != g_RenderState.sceneSampleCount) // msaa setting changed
    {
        SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->pipeline);
        SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->depthPipeline);
        TerrainGrassCreatePipeline(tg);
    }
    TerrainGrassDraw(tg, cmd, pass, tg->pipeline);
}

void TerrainGrass_DrawBuffers(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUBuffer* blades,
                              SDL_GPUBuffer* chunks, SDL_GPUBuffer* draws, u32 drawCount)
{
    TerrainGrassState* tg = tgActive;
    if (!tg || !tg->initialized || !drawCount || !tg->pipeline || !tg->grassLayers.handle) return;
    if (tg->sampleCount != g_RenderState.sceneSampleCount)
    {
        SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->pipeline);
        SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, tg->depthPipeline);
        TerrainGrassCreatePipeline(tg);
    }
    // the same draw with other buffers, the camera's blades stay as they are
    SDL_GPUBuffer* savedBlades = tg->grassBuffer;
    SDL_GPUBuffer* savedChunks = tg->chunkBuffer;
    SDL_GPUBuffer* savedDraws  = tg->indirectBuffer;
    u32 savedCount = tg->drawCount;
    tg->grassBuffer = blades; tg->chunkBuffer = chunks; tg->indirectBuffer = draws; tg->drawCount = drawCount;
    TerrainGrassDraw(tg, cmd, pass, tg->pipeline);
    tg->grassBuffer = savedBlades; tg->chunkBuffer = savedChunks; tg->indirectBuffer = savedDraws; tg->drawCount = savedCount;
}

void tRenderGrassDepth(SDL_GPUCommandBuffer* cmd, const SDL_GPUColorTargetInfo* color, const SDL_GPUDepthStencilTargetInfo* depth)
{
    TerrainGrassState* tg = tgActive;
    if (!TerrainGrassVisible(tg) || !tg->depthPipeline) return;
#ifdef IS_MOBILE
    // a second draw of every blade plus a render pass that loads and stores depth and the r32 target on a tile
    // gpu. there is no dof on mobile, and the blades only miss the height fog of the ground right behind them.
    // the sky composite keeps them anyway: they write alpha 1 into the forward target
    (void)cmd; (void)color; (void)depth;
    return;
#endif

    SDL_PushGPUDebugGroup(cmd, "grass_depth");
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, color, 1u, depth);
    TerrainGrassDraw(tg, cmd, pass, tg->depthPipeline);
    SDL_EndGPURenderPass(pass);
    SDL_PopGPUDebugGroup(cmd);
}
