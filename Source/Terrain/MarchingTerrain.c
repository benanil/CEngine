#include "Source/Terrain/TerrainInternal.h"
#include "Include/Camera.h"
#include "Include/Terrain.h"
#include "Include/Rendering.h"
#include "Include/Platform.h"
#include "Include/Scene.h"
#include "Include/Memory.h"
#include "Include/Profiler.h"
#include "Include/JobSystem.h"
#include "Include/DataStructures/HashMap.h"
#include "Include/Bitset.h"
#include "Math/Noise.h"
#include <SDL3/SDL_timer.h>
#include "Math/Bitpack.h"
#include "Extern/meshoptimizer/src/meshoptimizer.h"

// residency and draw radius in meters
static f32 tDrawDistance(void)
{
    return Clampf32(g_RenderSettings.terrainDrawDistance, TERRAIN_DRAW_DISTANCE_MIN, TERRAIN_DRAW_DISTANCE_MAX);
}
// columns further than this only stream the chunks around the ground line (tColumnBand), the rest of their height is
// solid, air or unseen caves. a column that drops out of the full range keeps its chunks for the margin
#define T_FULL_COLUMN_RANGE  192.0f
#define T_FULL_COLUMN_MARGIN 32.0f
// off screen chunks within shadowMaxDistance * this can cast shadows
#define T_SHADOW_CASTER_RADIUS_SCALE 2.0f
// box3d's collider build (b3CreateMesh, BVH) runs synchronously on the main thread; terrain
// past this radius is unreachable, so gate collider creation by distance, not draw distance
#define T_PHYSICS_COLLIDER_RADIUS 64.0f
// one in-flight grass placement. keyed by chunk position, indices move on eviction
typedef struct tGrassJob_
{
    int3          min;
    float3        aabbMin;
    float3        aabbMax;
    JobHandle     handle;
    u32           count;
    bool          busy;
    s8            density[T_SAMPLES_TOTAL]; // copy, the chunk may rebuild or evict mid job
    u32           numFoliage;
    GrassClear    foliage[T_GRASS_FOLIAGE_CLEARS]; // footprints copied at schedule time
    GrassInstance instances[GRASS_PER_CHUNK];
} tGrassJob;

// what the loops over every resident chunk read, tens of thousands a frame. a tChunk is several cache lines
typedef struct tChunkHot_
{
    f32 min[3]; // same as tChunk.min
    u32 dirty;  // the mesh needs a build
} tChunkHot;

// direct mapped cache of chunkLookup, an entry is checked against chunksHot before use so nothing has to clear it.
// a chunk column shares one cache line. x and z cover the largest draw distance
#if defined(IS_MOBILE) || defined(IS_WEB)
#define T_LOOKUP_XZ_BITS  7
#define T_BAND_CACHE_BITS 6 // columns, wraps past the diameter of TERRAIN_DRAW_DISTANCE_MAX
#else
#define T_LOOKUP_XZ_BITS  9
#define T_BAND_CACHE_BITS 9
#endif
#define T_LOOKUP_Y_BITS  4
#define T_LOOKUP_SIZE    (1u << (2 * T_LOOKUP_XZ_BITS + T_LOOKUP_Y_BITS))

// chunk layers of a column that can hold the ground surface
typedef struct tColumnBandEntry_
{
    s32 x, z;
    s16 lo, hi;
    u32 generation; // 0: empty
} tColumnBandEntry;

// what a draw needs of a chunk mesh
typedef struct tDrawMesh_
{
    u32 firstIndex, indexCount;
    u32 lodFirstIndex, lodIndexCount; // 0 without a lod
    u32 baseVertex;
    s16 y;      // chunk layer
    u16 buried; // tChunk.buried
} tDrawMesh;

#define T_COLUMN_DRAWS 4

// what the draw walk remembers of a column whose chunks are all resident and built: its meshes are drawn from here
// without reading a chunk, nothing is visited off screen. any change to one of its chunks clears settled (tColumnTouch)
typedef struct tColumnDrawEntry_
{
    s32 x, z;
    s16 lo, hi;
    u8  settled;
    u8  resident; // every layer lo..hi has its chunk, settled or not. cleared when one leaves
    u16 numMeshes;
    tDrawMesh meshes[T_COLUMN_DRAWS];
} tColumnDrawEntry;

#define T_EVICT_SLICES       16u   // eviction checks one of this many parts of the chunks a frame
#define T_PHYSICS_SWEEP      1024u // chunks past the near list the collider sync looks at a frame

typedef struct tMarchingTerrainState_
{
    tDensityGenerator generator;
    JobSystem* jobSystem; // the shared one, everything here runs as JobPriority_Low
    tBuildJob  buildJobs[T_MAX_BUILD_JOBS];
    TerrainChunkDraw* chunkDraws; // per-frame heap ranges, one indirect multidraw
    tChunk  chunks[T_MAX_CHUNKS];
    tChunkHot chunksHot[T_MAX_CHUNKS]; // same index as chunks
    u32     lookupCache[T_LOOKUP_SIZE];
    tColumnBandEntry bandCache[1u << (2 * T_BAND_CACHE_BITS)];
    u32     bandGeneration; // bumped when the ground is generated anew
    tColumnDrawEntry drawCache[1u << (2 * T_BAND_CACHE_BITS)];
    u64     foliageQueue[T_CHUNK_BITSET_WORDS]; // chunks Foliage_Update has to look at, by chunk index
    u32     evictCursor;
    u32     nearChunks[T_MAX_CHUNKS]; // this frame's chunks in reach of grass and shadow casters, tGatherNearChunks
    u32     numNearChunks;
    int3    grassOwner[T_GRASS_MAX_SLOTS]; // chunk of each grass slot, checked before use
    bool    grassOwned[T_GRASS_MAX_SLOTS];
    bool    anyPending; // a chunk may have a pending mesh
    bool    eyeAboveGround; // of this frame's camera
    tGrassJob grassJobs[T_GRASS_MAX_JOBS];
    TerrainGrassState grass;
    HashMap chunkLookup; // key: tChunkKey, value: u32 index into chunks
    const FrustumPlanes* frustum;
    u64*    occupiedChunksBitset;
    s8*     chunkDensity; // T_MAX_BUILD_JOBS * T_SAMPLES_TOTAL, one (T_CHUNK_CELLS+3)^3 slab per build-job slot
    u32     numChunkDraws;
    u32     chunkCount;
    u32     peakChunkCount; // most chunks resident at once, sizes T_MAX_CHUNKS (MemoryLogUsage call sites)
    u32     builtThisFrame; // jobs scheduled this frame, capped by T_MAX_BUILDS_PER_FRAME
    u32     culledChunks;
    u32     emptyChunks;
    u32     physicsSyncCursor;
    SDL_AtomicInt physicsInvalidated;
    u64    lastStatsTicks;
    float3 brushPos;
    f32    brushRadius;
    f32    lodDistanceSq; // chunks further than this draw lod 1, this frame (BeginTerrainFrame)
    bool   brushActive;
    bool   initialized;
} tMarchingTerrain;


static tMarchingTerrain gMarchingTerrain;

static void tClearChunks(void);

tChunk* tGetChunkByIndex(u32 index) {
    return &gMarchingTerrain.chunks[index];
}

tChunk* tFindChunkByMin(int3 min) {
    u32* found = (u32*)HMFind(&gMarchingTerrain.chunkLookup, tChunkKey(min));
    return found ? &gMarchingTerrain.chunks[*found] : NULL;
}

bool tChunkIsDirty(const tChunk* chunk) {
    return gMarchingTerrain.chunksHot[chunk - gMarchingTerrain.chunks].dirty != 0u;
}

static tColumnDrawEntry* tColumnDraw(s32 chunkX, s32 chunkZ)
{
    const u32 mask = (1u << T_BAND_CACHE_BITS) - 1u;
    return &gMarchingTerrain.drawCache[(((u32)chunkZ & mask) << T_BAND_CACHE_BITS) | ((u32)chunkX & mask)];
}

static void tColumnTouch(const tChunk* chunk)
{
    tColumnDraw(chunk->min.x / T_CHUNK_CELLS, chunk->min.z / T_CHUNK_CELLS)->settled = 0u;
}

u64* tFoliageQueue(void) { return gMarchingTerrain.foliageQueue; }

void tQueueFoliage(const tChunk* chunk)
{
    BitsetSet(gMarchingTerrain.foliageQueue, (s32)(chunk - gMarchingTerrain.chunks));
}

static void tSetChunkDirty(const tChunk* chunk, bool dirty) {
    gMarchingTerrain.chunksHot[chunk - gMarchingTerrain.chunks].dirty = dirty;
    if (dirty) tColumnTouch(chunk);
}

JobSystem* tGetTerrainJobSystem(void) {
    return tMarchingInit() ? gMarchingTerrain.jobSystem : NULL;
}

const u64* tGetOccupiedChunksBitset(void) {
    return gMarchingTerrain.occupiedChunksBitset;
}

#define T_COLUMN_SEARCH_CHUNKS 16 // 256 m of column below the start height

bool tColumnHeight(f32 x, f32 z, f32 startY, f32* outY)
{
    s32 chunkX = (s32)Floorf32(x / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS;
    s32 chunkZ = (s32)Floorf32(z / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS;
    s32 chunkY = (s32)Floorf32(startY / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS;
    for (s32 i = 0; i < T_COLUMN_SEARCH_CHUNKS; i++, chunkY -= T_CHUNK_CELLS)
    {
        tChunk* chunk = tFindChunkByMin((int3){ chunkX, chunkY, chunkZ });
        if (!chunk || !chunk->density) continue; // air or not built yet, keep going down
        f32 localY;
        if (!TD_ColumnFloor(chunk->density, x - (f32)chunkX, z - (f32)chunkZ, startY - (f32)chunkY, &localY)) continue;
        *outY = (f32)chunkY + localY;
        return true;
    }
    return false;
}

static bool tAABBVisible(float3 aabbMin, float3 aabbMax, const FrustumPlanes* frustum)
{
    return CheckAABBCulled(Vec3Load(&aabbMin.x), Vec3Load(&aabbMax.x), frustum->planes);
}

// the engine density field (TerrainDensity.c noise) plugged into the port's generator
// contract: tDensityGeneratorGetValue returns -y + noise3D, and the port treats
// positive values as solid, so returning y - At makes the total exactly -At.
// TerrainDensity_At = SDF + sculpt edits, so editor manipulation shows up in the mesh.
static f32 tDensityNoise(f32 x, f32 y, f32 z, void* userData) {
    (void)userData;
    return y - TD_At(x, y, z);
}

// thread safe: TerrainDensity_SampleChunk is pure + edit overlay is mutex guarded
static void tBuildDensity(int3 chunkMin, s8* out)
{
    const s32 densitySize = T_SAMPLES_AXIS;
    s32 cx = chunkMin.x / T_CHUNK_CELLS;
    s32 cy = chunkMin.y / T_CHUNK_CELLS;
    s32 cz = chunkMin.z / T_CHUNK_CELLS;
    s8 samples[T_SAMPLES_TOTAL];
    TD_SampleChunk(cx, cy, cz, samples);

    for (s32 x = 0; x < T_SAMPLES_AXIS; x++)
    for (s32 y = 0; y < T_SAMPLES_AXIS; y++)
    for (s32 z = 0; z < T_SAMPLES_AXIS; z++)
    {
        size_t dst = (size_t)x * (size_t)densitySize * (size_t)densitySize + (size_t)y * (size_t)densitySize + (size_t)z;
        size_t src = ((size_t)z * (size_t)densitySize + (size_t)y) * (size_t)densitySize + (size_t)x;
        out[dst] = samples[src];
    }
}

static v128f tUnpackNormal(u32 packed)
{
    f32 x = (f32)((s32)(packed << 21) >> 21) * (1.0f / 1023.0f);
    f32 y = (f32)((s32)(packed << 10) >> 21) * (1.0f / 1023.0f);
    return OctDecode(VecSetR(x, y, 0.0f, 0.0f));
}

// hoed vertices become the tilled layer by their share of it, over what was their first layer. the shader fades it
static v128u tPaintTilled(Vec3W position, v128u materials)
{
    ALIGNSIMD f32 x[4], y[4], z[4];
    VecStore(x, position.x);
    VecStore(y, position.y);
    VecStore(z, position.z);
    for (s32 i = 0; i < 4; i++)
    {
        f32 share = TerrainEdit_PaintShare((float3){ x[i], y[i], z[i] }, T_TILLED_PAINT);
        if (share <= 0.0f) continue;
        u32 old = VeciGetN(materials, i);
        u32 kept = old & ~(T_LAYER_MASK | (T_LAYER_MASK << 8) | (0xFFu << 16));
        u32 layers = T_TILLED_LAYER | ((old & T_LAYER_MASK) << 8) | ((u32)(share * 255.0f + 0.5f) << 16);
        VeciSetN(&materials, i, kept | layers);
    }
    return materials;
}

// runs on a worker: reads only the job's own scratch mesh and buffers, plus the
// thread safe density/edit/params reads inside tTerrainMaterial. emits an indexed mesh
// (shared source vertices materialized once, triangles reference them) so shared verts
// are shaded once instead of once per triangle, and the GPU draws indexed
static bool tAppendMeshSlotTriangles(tBuildJob* job)
{
    const tMeshData* mesh = &job->scratchMesh;
    if (!mesh || !mesh->vertices || !mesh->indices || !job->buildVertices || !job->buildIndices)
        return true;

    size_t vertexCount = (size_t)mesh->numVertices;
    size_t indexCount = (size_t)mesh->numIndices;
    if (vertexCount < 3 || indexCount < 3)
        return true;

    if (job->buildVertexCount + vertexCount > T_MARCHING_VERTEX_CAP)
    {
        AX_ERROR("-- tAppendMeshSlotTriangles");
        return false;
    }
    u32 base = job->buildVertexCount;

    v128f offset = VecI32ToF32(VeciLoad((const u32*)&job->min.x));
    const f32 chunkSize = (f32)(T_CHUNK_CELLS);
    
    u32 iterCount = Minu32(vertexCount + (vertexCount & 3), T_CHUNK_VERTEX_CAP-4);
    for (u32 v = 0; v < iterCount; v += 4)
    {
        Vec3W position = Vec3WFromVTranspose(
            VecAdd(UnpackXY11Z10UnormFixed(mesh->vertices[v + 0].position, chunkSize), offset),
            VecAdd(UnpackXY11Z10UnormFixed(mesh->vertices[v + 1].position, chunkSize), offset),
            VecAdd(UnpackXY11Z10UnormFixed(mesh->vertices[v + 2].position, chunkSize), offset),
            VecAdd(UnpackXY11Z10UnormFixed(mesh->vertices[v + 3].position, chunkSize), offset)
        );
        
        Vec3W normal = Vec3WFromVTranspose(
            tUnpackNormal(mesh->vertices[v + 0].normal),
            tUnpackNormal(mesh->vertices[v + 1].normal),
            tUnpackNormal(mesh->vertices[v + 2].normal),
            tUnpackNormal(mesh->vertices[v + 3].normal)
        );

        v128f seaLevel    = tTerrainSeaLevelNoise(position.x, position.z);
        v128u materials   = tTerrainMaterial(position, normal, seaLevel);
        
        if (TerrainEdit_NumChunks() != 0u) materials = tPaintTilled(position, materials);

        for (s32 i = 0; i < 4 && v + i < vertexCount; i++)
        {
            tVertex vertex = {0};
            vertex.position  = mesh->vertices[v + i].position;
            vertex.normal    = mesh->vertices[v + i].normal;
            vertex.materials = VeciGetN(materials, i);
            job->buildVertices[job->buildVertexCount++] = vertex;
        }
    }

    for (size_t i = 0; i + 2 < indexCount; i += 3)
    {
        if (job->buildIndexCount + 3u > T_CHUNK_INDEX_CAP)
        {
            AX_ERROR("terrain index capacity reached!");
            return false;
        }

        u32 ia = mesh->indices[i + 0];
        u32 ib = mesh->indices[i + 1];
        u32 ic = mesh->indices[i + 2];
        if ((size_t)ia >= vertexCount || (size_t)ib >= vertexCount || (size_t)ic >= vertexCount)
        {
            AX_ERROR("terrain index out of range!");
            continue;
        }

        v128f pa = UnpackXY11Z10UnormFixed(mesh->vertices[ia].position, chunkSize);
        v128f pb = UnpackXY11Z10UnormFixed(mesh->vertices[ib].position, chunkSize);
        v128f pc = UnpackXY11Z10UnormFixed(mesh->vertices[ic].position, chunkSize);

        // Skip zero-area marching-cubes triangles instead of shading degenerate faces.
        v128f ab = VecSub(pb, pa);
        v128f ac = VecSub(pc, pa);
        v128f cross = Vec3Cross(ab, ac);
        if (Vec3DotfV(cross, cross) <= 1.0e-12f)
            continue;

        job->buildIndices[job->buildIndexCount++] = (u16)(base + ia);
        job->buildIndices[job->buildIndexCount++] = (u16)(base + ib);
        job->buildIndices[job->buildIndexCount++] = (u16)(base + ic);
    }
    return true;
}

// lod 1 index set over the lod 0 vertices: meshopt collapses edges onto existing vertices, so
// no vertex is added or moved. LockBorder pins every vertex on the chunk's open boundary, so the
// border polyline equals lod 0 and any neighbor (lod 0 or 1, edited or not) meets it without
// cracks. worker thread, reads only the job's buffers.
static void tBuildLodIndices(tBuildJob* job)
{
    job->lodIndices = NULL;
    job->lodIndexCount = 0;
    const u32 vertexCount = job->buildVertexCount;
    const u32 indexCount = job->buildIndexCount;
    if (vertexCount < 3u || indexCount < T_LOD_MIN_INDICES) return;

    const f32 chunkSize = (f32)T_CHUNK_CELLS;
    float3* positions = (float3*)ArenaPushGlobal(sizeof(float3) * vertexCount);
    u32* source = (u32*)ArenaPushGlobal(sizeof(u32) * indexCount);
    u32* simplified = (u32*)ArenaPushGlobal(sizeof(u32) * indexCount);
    for (u32 v = 0; v < vertexCount; v++)
    {
        v128f p = UnpackXY11Z10UnormFixed(job->buildVertices[v].position, chunkSize);
        positions[v] = (float3){ VecGetX(p), VecGetY(p), VecGetZ(p) };
    }
    for (u32 i = 0; i < indexCount; i++)
        source[i] = job->buildIndices[i];

    u32 target = (u32)((f32)indexCount * T_LOD_TARGET_RATIO);
    target -= target % 3u;
    size_t count = meshopt_simplify(simplified, source, indexCount, &positions[0].x, vertexCount, sizeof(float3),
                                    Maxu32(target, 3u), T_LOD_MAX_ERROR,
                                    meshopt_SimplifyLockBorder | meshopt_SimplifyErrorAbsolute, NULL);
    // barely simplified (a locked border dominates tiny chunks): the lod is not worth a range
    if (count < 3u || (f32)count > (f32)indexCount * T_LOD_MAX_KEEP_RATIO) return;

    u16* out = (u16*)ArenaPushGlobal(sizeof(u16) * count);
    for (size_t i = 0; i < count; i++)
        out[i] = (u16)simplified[i];
    job->lodIndices = out;
    job->lodIndexCount = (u32)count;
}

static void tFreeMeshHandle(tMeshHandle* mesh)
{
    if (mesh->lodIndices.heapPtr)
        GeometryHeapFree(GeometryBuffer_TerrainIndex, mesh->lodIndices.heapPtr);
    if (mesh->vertices.heapPtr)
        GeometryHeapFree(GeometryBuffer_TerrainVert, mesh->vertices.heapPtr);
    if (mesh->indices.heapPtr)
        GeometryHeapFree(GeometryBuffer_TerrainIndex, mesh->indices.heapPtr);
    DeAllocTLSF(mesh->physics.vertices);
    DeAllocTLSF(mesh->physics.indices);
    *mesh = (tMeshHandle){0};
}

static void tClearChunkPending(tChunk* chunk) {
    if (!chunk) return;
    chunk->pendingFrames = 0;
    chunk->pendingState = PENDING_NONE;
}

static void tFreePendingMesh(tChunk* chunk) {
    tFreeMeshHandle(&chunk->pendingMesh);
    tClearChunkPending(chunk);
}

static void tDestroyChunkPhysics(tChunk* chunk)
{
    if (!chunk) return;
    Physics_DestroyTerrainChunk(&chunk->physicsBody, &chunk->physicsMesh);
}

static const char* tChunkStateName(ChunkBuildState state)
{
    const char* results[CHUNK_MAX_STATE] = { "UNBUILT", "QUEUED", "BUILDING", "PENDING", "READY", "FAILED"};
    return results[state % CHUNK_MAX_STATE];
}

static bool tChunkStateTransitionAllowed(ChunkBuildState oldState, ChunkBuildState newState)
{
    switch (oldState) {
        case CHUNK_UNBUILT:  return newState == CHUNK_QUEUED || newState == CHUNK_BUILDING;
        case CHUNK_QUEUED:   return newState == CHUNK_BUILDING;
        case CHUNK_BUILDING: return newState == CHUNK_QUEUED || newState == CHUNK_PENDING || newState == CHUNK_READY || newState == CHUNK_FAILED;
        case CHUNK_PENDING:  return newState == CHUNK_READY;
        case CHUNK_READY:    return newState == CHUNK_PENDING;
        case CHUNK_FAILED:   return newState == CHUNK_QUEUED || newState == CHUNK_BUILDING;
        default: return false;
    }
}

static void tSetChunkState(tChunk* chunk, ChunkBuildState newState)
{
    if (!chunk) return;
    ChunkBuildState oldState = chunk->buildState;
    if (oldState == newState) return;
    // queued -> ready
    if (!tChunkStateTransitionAllowed(oldState, newState)) {
        AX_WARN("invalid marching terrain chunk state transition: %s -> %s", tChunkStateName(oldState), tChunkStateName(newState));
    }
    chunk->buildState = newState;
    tColumnTouch(chunk);
    if (newState == CHUNK_READY) tQueueFoliage(chunk);
    if (newState != CHUNK_PENDING)
        chunk->pendingFrames = 0;
    if (newState == CHUNK_READY)
    {
        if (chunk->mesh.vertices.heapPtr && chunk->mesh.vertices.count >= 3u)
            chunk->physicsDirty = true;
        else {
            tDestroyChunkPhysics(chunk);
            chunk->physicsDirty = false;
        }
    }
    else if (newState == CHUNK_FAILED) {
        tDestroyChunkPhysics(chunk);
        chunk->physicsDirty = false;
    }
}

static void tSetChunkPending(tChunk* chunk, PendingMeshState pendingState)
{
    if (!chunk) return;
    chunk->pendingState = pendingState;
    chunk->pendingFrames = 2u;
    gMarchingTerrain.anyPending = true;
    tColumnTouch(chunk);
    tSetChunkState(chunk, CHUNK_PENDING);
}

static bool tAABBWithinRadius(float3 aabbMin, float3 aabbMax, f32 radius)
{
    float3 p = g_Camera.position;
    f32 cx = Clampf32(p.x, aabbMin.x, aabbMax.x);
    f32 cy = Clampf32(p.y, aabbMin.y, aabbMax.y);
    f32 cz = Clampf32(p.z, aabbMin.z, aabbMax.z);
    f32 dx = p.x - cx, dy = p.y - cy, dz = p.z - cz;
    return (dx * dx + dy * dy + dz * dz) <= (radius * radius);
}

// tAABBWithinRadius of a chunk without touching its tChunk
static bool tHotWithinRadius(const tChunkHot* hot, v128f camera, f32 radius)
{
    v128f chunkMin = VecLoad(hot->min); // w is the dirty flag, the dot leaves it out
    v128f nearest  = VecMin(VecMax(camera, chunkMin), VecAdd(chunkMin, VecSet1((f32)T_CHUNK_CELLS)));
    v128f d = VecSub(camera, nearest);
    return Vec3DotfV(d, d) <= radius * radius;
}

// true once the camera is within the requested radius of the chunk AABB
static bool tChunkWithinRadius(const tChunk* chunk, f32 radius)
{
    return tAABBWithinRadius(chunk->aabbMin, chunk->aabbMax, radius);
}

// true when the chunk projects small enough on screen to draw its lod 1 index set
static bool tChunkUsesLod(float3 aabbMin)
{
    float3 p = g_Camera.position;
    f32 dx = p.x - (aabbMin.x + 0.5f * (f32)T_CHUNK_CELLS);
    f32 dy = p.y - (aabbMin.y + 0.5f * (f32)T_CHUNK_CELLS);
    f32 dz = p.z - (aabbMin.z + 0.5f * (f32)T_CHUNK_CELLS);
    return dx * dx + dy * dy + dz * dz > gMarchingTerrain.lodDistanceSq;
}

static bool tChunkNearCameraForPhysics(const tChunk* chunk)
{
    return tChunkWithinRadius(chunk, T_PHYSICS_COLLIDER_RADIUS);
}

static void tSyncChunkPhysics(tChunk* chunk)
{
    if (!chunk || !chunk->mesh.vertices.heapPtr || chunk->mesh.vertices.count < 3u ||
        !chunk->mesh.physics.vertices || !chunk->mesh.physics.indices || chunk->mesh.physics.indexCount < 3u) {
        tDestroyChunkPhysics(chunk);
        return;
    }

    // owns its collider directly now (no shared slot pool/cap), so there's nothing to
    // acquire here - just create-or-update in place.
    if (!Physics_SyncTerrainChunkMesh(&chunk->physicsBody, &chunk->physicsMesh,
                                      chunk->mesh.physics.vertices, chunk->mesh.physics.vertexCount,
                                      chunk->mesh.physics.indices, chunk->mesh.physics.indexCount))
        tDestroyChunkPhysics(chunk);
}

void tInvalidatePhysics(void) {
    SDL_SetAtomicInt(&gMarchingTerrain.physicsInvalidated, 1);
}

static void BeginBuildJob(tBuildJob* job)
{
    job->mesh = (tMeshHandle){0};
    job->failed = false;
    job->buildVertices = NULL;
    job->buildVertexCount = 0;
    job->buildIndices = NULL;
    job->buildIndexCount = 0;
    job->lodIndexCount = 0;

    ArenaScratchBegin(&job->scratchArena);
}

static bool PrepareBuildScratch(tBuildJob* job)
{
    job->buildVertices = (tVertex*)ArenaPushGlobal(sizeof(tVertex) * T_MARCHING_VERTEX_CAP);
    job->buildIndices = (u16*)ArenaPushGlobal(sizeof(u16) * T_CHUNK_INDEX_CAP);
    if (!job->buildVertices || !job->buildIndices) {
        AX_WARN("marching terrain build scratch allocation failed");
        return false;
    }
    return true;
}

static bool GenerateChunkMesh(tBuildJob* job)
{
    u32 jobSlot = (u32)(job - gMarchingTerrain.buildJobs);
    s8* density = gMarchingTerrain.chunkDensity + (size_t)jobSlot * T_SAMPLES_TOTAL;
    tBuildDensity(job->min, density);
    if (!tMesherMesh(&gMarchingTerrain.generator, density, job)) {
        AX_WARN("marching cubes chunk mesh build failed");
        return false;
    }
    if (!tAppendMeshSlotTriangles(job)) return false;
    tBuildLodIndices(job);
    return true;
}

// colliders use the lod 1 index set when the chunk has one. only the vertices it references
// are copied, remapped to a dense range
static bool BuildPhysicsMesh(tBuildJob* job, u32 vertexCount, u32 indexCount)
{
    const u16* indices = job->buildIndices;
    if (job->lodIndexCount >= 3u)
    {
        indices = job->lodIndices;
        indexCount = job->lodIndexCount;
    }
    if (indexCount < 3u) return true;

    u32* remap = (u32*)ArenaPushGlobal(sizeof(u32) * vertexCount);
    MemSet(remap, 0xFF, sizeof(u32) * vertexCount);
    u32 usedCount = 0;
    for (u32 k = 0; k < indexCount; k++)
    {
        if (remap[indices[k]] == UINT32_MAX)
            remap[indices[k]] = usedCount++;
    }

    job->mesh.physics.vertexCount = usedCount;
    job->mesh.physics.indexCount = indexCount;
    job->mesh.physics.vertices = AllocTLSFArray(b3Vec3, usedCount);
    job->mesh.physics.indices = AllocTLSFArray(s32, indexCount);
    if (job->mesh.physics.vertices && job->mesh.physics.indices)
    {
        f32 chunkSize = (f32)(T_CHUNK_CELLS);
        v128f offset = VecI32ToF32(VeciLoad((const u32*)&job->min.x));
        for (u32 v = 0; v < vertexCount; v++) {
            if (remap[v] == UINT32_MAX) continue;
            v128f local = UnpackXY11Z10UnormFixed(job->buildVertices[v].position, chunkSize);
            v128f p = VecAdd(local, offset);
            job->mesh.physics.vertices[remap[v]] = (b3Vec3){ VecGetX(p), VecGetY(p), VecGetZ(p) };
        }
        for (u32 k = 0; k < indexCount; k++)
            job->mesh.physics.indices[k] = (s32)remap[indices[k]];
        return true;
    }

    AX_WARN("marching terrain physics mesh allocation failed");
    DeAllocTLSF(job->mesh.physics.vertices);
    DeAllocTLSF(job->mesh.physics.indices);
    job->mesh.physics = (PhysicsMesh){0};
    return true;
}

static bool UploadChunkMesh(tBuildJob* job)
{
    u32 vertexCount = job->buildVertexCount;
    u32 indexCount = job->buildIndexCount;
    if (vertexCount == 0 || indexCount == 0)
        return true;

    void* raw = NULL;
    u32 first = GeometryHeapAlloc(GeometryBuffer_TerrainVert, vertexCount, &raw);
    void* idxRaw = NULL;
    u32 idxFirst = GeometryHeapAlloc(GeometryBuffer_TerrainIndex, indexCount, &idxRaw);
    if (first == GEOMETRY_ALLOC_FAIL || idxFirst == GEOMETRY_ALLOC_FAIL)
    {
        AX_WARN("heap alloc failed");
        if (first != GEOMETRY_ALLOC_FAIL) GeometryHeapFree(GeometryBuffer_TerrainVert, raw);
        if (idxFirst != GEOMETRY_ALLOC_FAIL) GeometryHeapFree(GeometryBuffer_TerrainIndex, idxRaw);
        return false;
    }

    MemCopy((tVertex*)gGFX.TerrainVertexBuffer + first, job->buildVertices, vertexCount * sizeof(tVertex));
    Rendering_QueueGeometryUpload(GeometryBuffer_TerrainVert, first, first + vertexCount);
    MemCopy((u16*)gGFX.TerrainIndexBuffer + idxFirst, job->buildIndices, indexCount * sizeof(u16));
    Rendering_QueueGeometryUpload(GeometryBuffer_TerrainIndex, idxFirst, idxFirst + indexCount);
    job->mesh.vertices = (GeometryRange){ raw, first, vertexCount };
    job->mesh.indices = (GeometryRange){ idxRaw, idxFirst, indexCount };

    // the lod set is optional, a failed alloc just leaves the chunk at lod 0
    if (job->lodIndexCount >= 3u)
    {
        void* lodRaw = NULL;
        u32 lodFirst = GeometryHeapAlloc(GeometryBuffer_TerrainIndex, job->lodIndexCount, &lodRaw);
        if (lodFirst == GEOMETRY_ALLOC_FAIL)
            AX_WARN("terrain lod index heap alloc failed");
        else
        {
            MemCopy((u16*)gGFX.TerrainIndexBuffer + lodFirst, job->lodIndices, job->lodIndexCount * sizeof(u16));
            Rendering_QueueGeometryUpload(GeometryBuffer_TerrainIndex, lodFirst, lodFirst + job->lodIndexCount);
            job->mesh.lodIndices = (GeometryRange){ lodRaw, lodFirst, job->lodIndexCount };
        }
    }
    return BuildPhysicsMesh(job, vertexCount, indexCount);
}

static void FinishBuildJob(tBuildJob* job) {
    job->buildVertices = NULL;
    job->buildIndices = NULL;
    job->lodIndices = NULL;
    ArenaScratchEnd(&job->scratchArena);
}

static void FailBuildJob(tBuildJob* job) {
    job->failed = true;
    tFreeMeshHandle(&job->mesh);
}

// worker-side chunk build: density -> marching cubes mesh -> indexed terrain geometry ->
// parked heap ranges. touches only the job slot; shared systems synchronize internally.
static void RunBuildJob(void* userData)
{
    tBuildJob* job = (tBuildJob*)userData;
    BeginBuildJob(job);
    bool failed = !PrepareBuildScratch(job) ||
        !GenerateChunkMesh(job) ||
        !UploadChunkMesh(job);
    if (failed) FailBuildJob(job);
   
    FinishBuildJob(job);
}

// picks a free job slot and launches the chunk build on a worker. false when the
// per-frame cap is hit, every slot is busy, or the job queue is full; the chunk keeps
// its dirty flag in those cases and retries next frame
static bool ChunkBuildInFlight(u32 chunkIndex)
{
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++) {
        tBuildJob* job = &gMarchingTerrain.buildJobs[i];
        if (job->busy && job->chunkIndex == chunkIndex)
            return true;
    }
    return false;
}

static bool ScheduleChunkBuild(u32 chunkIndex, tChunk* chunk)
{
    if (gMarchingTerrain.builtThisFrame >= T_MAX_BUILDS_PER_FRAME) {
        if (chunk->buildState == CHUNK_UNBUILT || chunk->buildState == CHUNK_FAILED)
            tSetChunkState(chunk, CHUNK_QUEUED);
        return false;
    }
    tBuildJob* job = NULL;
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++) {
        if (!gMarchingTerrain.buildJobs[i].busy) {
            job = &gMarchingTerrain.buildJobs[i];
            break;
        }
    }

    if (!job) {
        // nothing more goes out this frame either: the rest of the walk asks no slot for tens of thousands of chunks
        gMarchingTerrain.builtThisFrame = T_MAX_BUILDS_PER_FRAME;
        if (chunk->buildState == CHUNK_UNBUILT || chunk->buildState == CHUNK_FAILED)
            tSetChunkState(chunk, CHUNK_QUEUED);
        return false;
    }

    job->chunkIndex = chunkIndex;
    job->min = chunk->min;
    job->busy = true;
    // dirty clears at schedule time: a sculpt landing while the job flies re-sets it
    // and the chunk reschedules after integration, so stale results self-heal
    tSetChunkDirty(chunk, false);
    if (!chunk->mesh.vertices.heapPtr && chunk->buildState != CHUNK_READY)
        tSetChunkState(chunk, CHUNK_BUILDING);
    job->handle = JobSystem_Execute(gMarchingTerrain.jobSystem, JobPriority_Low, RunBuildJob, job);
    if (job->handle == 0)
    {
        job->busy = false;
        tSetChunkDirty(chunk, true);
        if (chunk->buildState == CHUNK_BUILDING)
            tSetChunkState(chunk, CHUNK_QUEUED);
        AX_ERROR("couldn't execute abbari");
        return false;
    }
    gMarchingTerrain.builtThisFrame++;
    return true;
}

// main thread, once per frame before the pending promote: moves finished job results
// into the chunks' pending slots so they run through the usual 2-frame promote
static void IntegrateFinishedBuilds(void)
{
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++)
    {
        tBuildJob* job = &gMarchingTerrain.buildJobs[i];
        if (!job->busy || !JobSystem_IsJobDone(gMarchingTerrain.jobSystem, job->handle))
            continue;

        tChunk* chunk = &gMarchingTerrain.chunks[job->chunkIndex];
        job->busy = false;

        if (job->failed) {
            tFreeMeshHandle(&job->mesh);
            if (chunk->failCount < 512) {
                chunk->failCount++;
                tSetChunkDirty(chunk, true);
                AX_ERROR("terrain job failed 512 times!");
            }
            if (!chunk->mesh.vertices.heapPtr && chunk->pendingState == PENDING_NONE)
                tSetChunkState(chunk, CHUNK_FAILED);
            AX_WARN("terrain job failed!");
            continue;
        }
        
        chunk->failCount = 0;
        tFreePendingMesh(chunk);
        if (job->mesh.vertices.count == 0)
        {
            // no surface here - skip caching density below, foliage already skips
            // meshless chunks (TerrainFoliage.c) so nothing would ever read it
            if (chunk->mesh.vertices.heapPtr) {
                // genuinely empty now: retire the live mesh through the promote delay
                tSetChunkPending(chunk, PENDING_EMPTY);
            }
            else {
                tSetChunkState(chunk, CHUNK_READY);
            }
            gMarchingTerrain.emptyChunks++;
            continue;
        }

        // cache this build's density grid on the chunk (job slot i's scratch region,
        // still valid until job->busy clears) so foliage can read it instead of resampling
        {
            const s8* builtDensity = gMarchingTerrain.chunkDensity + (size_t)i * T_SAMPLES_TOTAL;
            if (!chunk->density) chunk->density = (s8*)AllocTLSF(T_SAMPLES_TOTAL);
            if (chunk->density) MemCopy(chunk->density, builtDensity, T_SAMPLES_TOTAL);
        }

        chunk->pendingMesh = job->mesh;
        tSetChunkPending(chunk, PENDING_MESH);
        job->mesh = (tMeshHandle){0};
    }
}

static void RunGrassJob(void* userData)
{
    tGrassJob* job = (tGrassJob*)userData;
    job->count = Terrain_BuildChunkGrass(job->min, job->density, job->foliage, job->numFoliage, job->instances, &job->aabbMin, &job->aabbMax);
}

static void tIntegrateGrassJobs(void)
{
    for (u32 i = 0; i < T_GRASS_MAX_JOBS; i++)
    {
        tGrassJob* job = &gMarchingTerrain.grassJobs[i];
        if (!job->busy || !JobSystem_IsJobDone(gMarchingTerrain.jobSystem, job->handle))
            continue;

        job->busy = false;
        tChunk* chunk = tFindChunkByMin(job->min);
        if (!chunk || !chunk->mesh.vertices.heapPtr)
            continue;

        TerrainGrass_FreeChunk(&gMarchingTerrain.grass, &chunk->grass);
        if (job->count == 0u)
            continue;

        chunk->grass.count   = job->count;
        chunk->grass.origin  = ToFloat3(job->min);
        chunk->grass.aabbMin = job->aabbMin;
        chunk->grass.aabbMax = job->aabbMax;
        if (!TerrainGrass_UploadChunk(&gMarchingTerrain.grass, &chunk->grass, job->instances))
        {
            AX_WARN("terrain grass slots exhausted");
            chunk->grassStale = true;
            continue;
        }
        gMarchingTerrain.grassOwner[chunk->grass.slot] = job->min;
        gMarchingTerrain.grassOwned[chunk->grass.slot] = true;
    }
}

static bool tGrassJobInFlight(int3 min)
{
    for (u32 i = 0; i < T_GRASS_MAX_JOBS; i++) {
        const tGrassJob* job = &gMarchingTerrain.grassJobs[i];
        if (job->busy && job->min.x == min.x && job->min.y == min.y && job->min.z == min.z)
            return true;
    }
    return false;
}

// true while the chunk or a neighbor still waits for its first foliage, blades would be placed under it
static bool tGrassWaitsForFoliage(int3 min)
{
    if (!Foliage_IsReady()) return false;
    for (s32 x = -1; x <= 1; x++)
    for (s32 y = -1; y <= 1; y++)
    for (s32 z = -1; z <= 1; z++)
    {
        const tChunk* chunk = tFindChunkByMin((int3){ min.x + x * T_CHUNK_CELLS, min.y + y * T_CHUNK_CELLS, min.z + z * T_CHUNK_CELLS });
        // the same chunks Foliage_Update places on
        if (chunk && !chunk->foliagePlaced && chunk->buildState == CHUNK_READY && chunk->mesh.vertices.heapPtr && chunk->density)
            return true;
    }
    return false;
}

static void tScheduleGrassJob(tChunk* chunk)
{
    if (!chunk->density || tGrassJobInFlight(chunk->min)) return;

    for (u32 i = 0; i < T_GRASS_MAX_JOBS; i++)
    {
        tGrassJob* job = &gMarchingTerrain.grassJobs[i];
        if (job->busy) continue;
        if (tGrassWaitsForFoliage(chunk->min)) return; // stays stale, tried again next frame

        job->min = chunk->min;
        job->numFoliage = Foliage_GatherGrassClears(chunk->min, job->foliage, T_GRASS_FOLIAGE_CLEARS);
        MemCopy(job->density, chunk->density, T_SAMPLES_TOTAL);
        job->busy = true;
        job->handle = JobSystem_Execute(gMarchingTerrain.jobSystem, JobPriority_Low, RunGrassJob, job);
        if (job->handle == 0) {
            AX_WARN("terrain grass job submit failed");
            job->busy = false;
            return;
        }
        chunk->grassStale = false;
        return;
    }
}

// nearest bands first, so the blades around the camera appear before the horizon
static void tScheduleGrassJobs(f32 viewDistance)
{
    const f32 bands[3] = { Minf32(T_GRASS_NEAR_DISTANCE, viewDistance), Minf32(T_GRASS_MID_DISTANCE, viewDistance), viewDistance };
    for (u32 b = 0; b < 3u; b++)
    for (u32 i = 0; i < gMarchingTerrain.numNearChunks; i++)
    {
        tChunk* chunk = &gMarchingTerrain.chunks[gMarchingTerrain.nearChunks[i]];
        if (!chunk->grassStale || !chunk->mesh.vertices.heapPtr || !tChunkWithinRadius(chunk, bands[b]))
            continue;
        // out of slots: only chunks that already own one can be replaced
        if (chunk->grass.slot == UINT32_MAX && gMarchingTerrain.grass.freeCount == 0u)
            continue;
        tScheduleGrassJob(chunk);
    }
}

// places grass on near chunks, releases far ones and records this frame's draws
static void tUpdateGrass(void)
{
    TerrainGrassState* grass = &gMarchingTerrain.grass;
    TerrainGrass_BeginFrame(grass, gMarchingTerrain.frustum);
    tIntegrateGrassJobs();
    f32 viewDistance = Clampf32(g_RenderSettings.grassDistance, 0.0f, TERRAIN_GRASS_MAX_DISTANCE);

    for (u32 slot = 0; slot < T_GRASS_MAX_SLOTS; slot++)
    {
        if (!gMarchingTerrain.grassOwned[slot]) continue;
        float3 ownerMin = ToFloat3(gMarchingTerrain.grassOwner[slot]);
        if (tAABBWithinRadius(ownerMin, F3AddF(ownerMin, (f32)T_CHUNK_CELLS), viewDistance + T_GRASS_KEEP_MARGIN)) continue;

        gMarchingTerrain.grassOwned[slot] = false;
        tChunk* chunk = tFindChunkByMin(gMarchingTerrain.grassOwner[slot]);
        if (!chunk || chunk->grass.slot != slot) continue; // the slot was freed since
        TerrainGrass_FreeChunk(grass, &chunk->grass);
        chunk->grassStale = true;
    }

    bool anyStale = false;
    for (u32 i = 0; i < gMarchingTerrain.numNearChunks; i++)
    {
        const tChunk* chunk = &gMarchingTerrain.chunks[gMarchingTerrain.nearChunks[i]];
        TerrainGrass_AppendDraw(grass, &chunk->grass);
        anyStale |= chunk->grassStale && chunk->mesh.vertices.heapPtr;
    }
    TerrainGrass_EndFrame(grass);
    if (anyStale) tScheduleGrassJobs(viewDistance);
}

// waits for every in-flight build and discards results that never got integrated;
// must run before anything invalidates chunk indices or tears the system down
static void tDrainBuildJobs(void)
{
    if (!gMarchingTerrain.jobSystem) return;
    JobSystem_WaitPriority(gMarchingTerrain.jobSystem, JobPriority_Low); // foliage and map jobs too
    for (u32 i = 0; i < T_GRASS_MAX_JOBS; i++)
        gMarchingTerrain.grassJobs[i].busy = false;
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++)
    {
        tBuildJob* job = &gMarchingTerrain.buildJobs[i];
        if (!job->busy) continue;
        tFreeMeshHandle(&job->mesh);
        job->busy = false;
        tChunk* chunk = &gMarchingTerrain.chunks[job->chunkIndex];
        if (chunk->buildState == CHUNK_BUILDING)
            tSetChunkState(chunk, CHUNK_QUEUED);
    }
}

static void tRemapBuildJobChunkIndex(u32 oldIndex, u32 newIndex)
{
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++)
    {
        tBuildJob* job = &gMarchingTerrain.buildJobs[i];
        if (job->busy && job->chunkIndex == oldIndex)
            job->chunkIndex = newIndex;
    }
}

static void tFreeChunkSlot(u32 index)
{
    tChunk* chunk = &gMarchingTerrain.chunks[index];
    tColumnTouch(chunk);
    tColumnDraw(chunk->min.x / T_CHUNK_CELLS, chunk->min.z / T_CHUNK_CELLS)->resident = 0u;
    HMErase(&gMarchingTerrain.chunkLookup, tChunkKey(chunk->min));
    tDestroyChunkPhysics(chunk);
    tFreeMeshHandle(&chunk->mesh);
    tFreePendingMesh(chunk);
    Foliage_DestroyChunkFoliage(chunk);
    TerrainGrass_FreeChunk(&gMarchingTerrain.grass, &chunk->grass);
    chunk->foliageCount = 0;
    DeAllocTLSF(chunk->density);

    u32 lastIndex = gMarchingTerrain.chunkCount - 1u;
    if (index != lastIndex)
    {
        gMarchingTerrain.chunks[index] = gMarchingTerrain.chunks[lastIndex];
        gMarchingTerrain.chunksHot[index] = gMarchingTerrain.chunksHot[lastIndex];

        u64 movedKey = tChunkKey(gMarchingTerrain.chunks[index].min);
        HMInsertOrAssign(&gMarchingTerrain.chunkLookup, movedKey, &index);

        // Chunk indices are compacted, so keep any in-flight terrain build on
        // the moved chunk pointed at its new slot.
        tRemapBuildJobChunkIndex(lastIndex, index);
    }

    if (index != lastIndex && BitsetGet(gMarchingTerrain.foliageQueue, (s32)lastIndex))
        BitsetSet(gMarchingTerrain.foliageQueue, (s32)index);
    else
        BitsetReset(gMarchingTerrain.foliageQueue, (s32)index);
    BitsetReset(gMarchingTerrain.foliageQueue, (s32)lastIndex);

    MemsetZero(&gMarchingTerrain.chunks[lastIndex], sizeof(gMarchingTerrain.chunks[lastIndex]));
    BitsetReset(gMarchingTerrain.occupiedChunksBitset, (s32)lastIndex);
    gMarchingTerrain.chunkCount--;

    if (gMarchingTerrain.physicsSyncCursor >= gMarchingTerrain.chunkCount)
        gMarchingTerrain.physicsSyncCursor = 0u;
}

// layers of a far column that can be seen: around the ground line, and where sculpt edits may have moved it
static void tColumnBand(s32 chunkX, s32 chunkZ, s32* outLo, s32* outHi)
{
    f32 reach;
    if (!TD_SurfaceReach(&reach)) { *outLo = INT16_MIN; *outHi = INT16_MAX; return; }

    const u32 mask = (1u << T_BAND_CACHE_BITS) - 1u;
    tColumnBandEntry* entry = &gMarchingTerrain.bandCache[(((u32)chunkZ & mask) << T_BAND_CACHE_BITS) | ((u32)chunkX & mask)];
    const u32 generation = gMarchingTerrain.bandGeneration + 1u;
    if (entry->generation != generation || entry->x != chunkX || entry->z != chunkZ)
    {
        f32 x0 = (f32)(chunkX * T_CHUNK_CELLS), z0 = (f32)(chunkZ * T_CHUNK_CELLS);
        f32 x1 = x0 + (f32)T_CHUNK_CELLS, z1 = z0 + (f32)T_CHUNK_CELLS;
        ALIGNSIMD f32 ground[4];
        VecStore(ground, TD_HeightV(VecSetR(x0, x1, x0, x1), VecSetR(z0, z0, z1, z1)));
        f32 lowest  = Minf32(Minf32(ground[0], ground[1]), Minf32(ground[2], ground[3]));
        f32 highest = Maxf32(Maxf32(ground[0], ground[1]), Maxf32(ground[2], ground[3]));
        *entry = (tColumnBandEntry){ chunkX, chunkZ,
                                     (s16)Floorf32((lowest - reach) / (f32)T_CHUNK_CELLS),
                                     (s16)Floorf32((highest + reach) / (f32)T_CHUNK_CELLS), generation };
    }
    *outLo = entry->lo;
    *outHi = entry->hi;

    int3 editMin, editMax;
    if (TerrainEdit_GetBounds(&editMin, &editMax) &&
        chunkX * T_CHUNK_CELLS <= editMax.x && (chunkX + 1) * T_CHUNK_CELLS >= editMin.x &&
        chunkZ * T_CHUNK_CELLS <= editMax.z && (chunkZ + 1) * T_CHUNK_CELLS >= editMin.z)
    {
        *outLo = Mins32(*outLo, (s32)Floorf32((f32)editMin.y / (f32)T_CHUNK_CELLS));
        *outHi = Maxs32(*outHi, (s32)Floorf32((f32)editMax.y / (f32)T_CHUNK_CELLS));
    }
}

// horizontal distance of the camera to a column is over range
static bool tColumnBeyond(f32 minX, f32 minZ, f32 range)
{
    f32 dx = g_Camera.position.x - Clampf32(g_Camera.position.x, minX, minX + (f32)T_CHUNK_CELLS);
    f32 dz = g_Camera.position.z - Clampf32(g_Camera.position.z, minZ, minZ + (f32)T_CHUNK_CELLS);
    return dx * dx + dz * dz > range * range;
}

// a chunk of a far column that is not around the ground line
static bool tChunkOutOfBand(const tChunkHot* hot)
{
    if (!tColumnBeyond(hot->min[0], hot->min[2], T_FULL_COLUMN_RANGE + T_FULL_COLUMN_MARGIN)) return false;
    s32 lo, hi;
    tColumnBand((s32)hot->min[0] / T_CHUNK_CELLS, (s32)hot->min[2] / T_CHUNK_CELLS, &lo, &hi);
    s32 y = (s32)hot->min[1] / T_CHUNK_CELLS;
    return y < lo || y > hi;
}

// Residency is distance-based, far columns keep only their ground line. A chunk currently being built is left
// resident until the job finishes, then removed on the next frame if still out of range.
static void tRemoveOutOfRangeChunks(void)
{
    u32 totalRemoved = 0;
    const v128f camera = Vec3Load(&g_Camera.position.x);
    const f32 radius = tDrawDistance();
    // a slice a frame, from the top down: a removal moves the last chunk, already checked or just added, into the hole
    u32 count = gMarchingTerrain.chunkCount;
    u32 slice = count / T_EVICT_SLICES + 1u;
    if (gMarchingTerrain.evictCursor == 0u || gMarchingTerrain.evictCursor > count) gMarchingTerrain.evictCursor = count;
    u32 end = gMarchingTerrain.evictCursor;
    u32 begin = end > slice ? end - slice : 0u;
    gMarchingTerrain.evictCursor = begin;
    for (u32 i = end; i-- > begin;)
    {
        const tChunkHot* hot = &gMarchingTerrain.chunksHot[i];
        if ((!tHotWithinRadius(hot, camera, radius) || tChunkOutOfBand(hot)) && !ChunkBuildInFlight(i))
        {
            tFreeChunkSlot(i);
            totalRemoved++;
        }
    }
    if (totalRemoved)
    {
        RenderSet_CompactEntities(&GetFoliageScene()->surfaceSet);
    }
}

// after this frame's removals and additions, the indices stay valid until the next ones
static void tGatherNearChunks(f32 radius)
{
    const v128f camera = Vec3Load(&g_Camera.position.x);
    u32 count = 0;
    for (u32 i = 0; i < gMarchingTerrain.chunkCount; i++)
    {
        gMarchingTerrain.nearChunks[count] = i;
        count += tHotWithinRadius(&gMarchingTerrain.chunksHot[i], camera, radius);
    }
    gMarchingTerrain.numNearChunks = count;
}

static u32 tAllocChunkSlot(void)
{
    if (gMarchingTerrain.chunkCount >= T_MAX_CHUNKS)
        return UINT32_MAX;

    s32 index = BitsetFindFirstEmpty(gMarchingTerrain.occupiedChunksBitset, (s32)T_MAX_CHUNKS);
    if (index < 0) return UINT32_MAX;

    BitsetSet(gMarchingTerrain.occupiedChunksBitset, index);
    gMarchingTerrain.chunkCount++;
    gMarchingTerrain.peakChunkCount = Maxu32(gMarchingTerrain.peakChunkCount, gMarchingTerrain.chunkCount);
    return (u32)index;
}

static void tClearChunks(void)
{
    AX_LOG("marching terrain chunks reset");
    tDrainBuildJobs();
    RendererSetTerrainChunkDraws(NULL, 0, 0);
    Foliage_ClearEntities();
    TerrainGrass_Clear(&gMarchingTerrain.grass);
    IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
        tChunk* chunk = &gMarchingTerrain.chunks[bitId];
        tDestroyChunkPhysics(chunk);
        tFreeMeshHandle(&chunk->mesh);
        tFreePendingMesh(chunk);
        DeAllocTLSF(chunk->density);
        chunk->density = NULL;
        Foliage_DestroyChunkFoliage(chunk);
    );

    gMarchingTerrain.chunkCount = 0;
    gMarchingTerrain.physicsSyncCursor = 0;
    gMarchingTerrain.bandGeneration++;
    MemsetZero(gMarchingTerrain.drawCache, sizeof(gMarchingTerrain.drawCache));
    MemsetZero(gMarchingTerrain.foliageQueue, sizeof(gMarchingTerrain.foliageQueue));
    MemsetZero(gMarchingTerrain.occupiedChunksBitset, T_CHUNK_BITSET_WORDS * sizeof(u64));
    HMClear(&gMarchingTerrain.chunkLookup);
}

static void tPromotePendingMeshes(void)
{
    if (!gMarchingTerrain.anyPending) return;
    gMarchingTerrain.anyPending = false;
    IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
    {
        tChunk* chunk = &gMarchingTerrain.chunks[bitId];
        if (chunk->pendingState == PENDING_NONE)
            continue;

        if (chunk->pendingFrames > 0u) {
            chunk->pendingFrames--;
            if (chunk->pendingFrames > 0u) {
                gMarchingTerrain.anyPending = true;
                continue;
            }
        }

        tFreeMeshHandle(&chunk->mesh);
        if (chunk->pendingState == PENDING_EMPTY) {
            TerrainGrass_FreeChunk(&gMarchingTerrain.grass, &chunk->grass);
            tClearChunkPending(chunk);
            tSetChunkState(chunk, CHUNK_READY);
            continue;
        }

        chunk->mesh = chunk->pendingMesh;
        chunk->pendingMesh = (tMeshHandle){0};
        chunk->grassStale = true;
        tClearChunkPending(chunk);
        tSetChunkState(chunk, CHUNK_READY);
    });
}

// colliders around one point are built first, ahead of the per frame budget (a loaded game waits for them)
static float3 gPhysicsPriorityPos;
static u32    gPhysicsPriorityFrames;
#define T_PHYSICS_PRIORITY_RADIUS 24.0f

void tPrioritizePhysics(float3 position)
{
    gPhysicsPriorityPos = position;
    gPhysicsPriorityFrames = 2u;
}

static void tSyncPriorityPhysics(void)
{
    if (!gPhysicsPriorityFrames) return;
    gPhysicsPriorityFrames--;
    const f32 r = T_PHYSICS_PRIORITY_RADIUS;
    float3 p = gPhysicsPriorityPos;
    IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
    {
        tChunk* chunk = &gMarchingTerrain.chunks[bitId];
        if (!chunk->physicsDirty) continue;
        if (chunk->aabbMax.x < p.x - r || chunk->aabbMin.x > p.x + r || chunk->aabbMax.z < p.z - r || chunk->aabbMin.z > p.z + r ||
            chunk->aabbMax.y < p.y - r * 2.0f || chunk->aabbMin.y > p.y + r) continue;
        tSyncChunkPhysics(chunk);
        chunk->physicsDirty = false;
    });
}

static void tSyncDirtyPhysics(void)
{
    if (SDL_GetAtomicInt(&gMarchingTerrain.physicsInvalidated) != 0)
    {
        SDL_SetAtomicInt(&gMarchingTerrain.physicsInvalidated, 0);
        IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
        {
            tChunk* chunk = &gMarchingTerrain.chunks[bitId];
            if (chunk->physicsBody != 0u || (chunk->mesh.vertices.heapPtr && chunk->mesh.vertices.count >= 3u))
                chunk->physicsDirty = true;
        });
    }

    if (gMarchingTerrain.chunkCount == 0u) return;
    tSyncPriorityPhysics();

    // the near list holds every chunk in collider reach, the sweep behind it finds far colliders to tear down
    u32 synced = 0u;
    u32 visited = 0u;
    const u32 numNear = gMarchingTerrain.numNearChunks;
    const u32 numVisits = numNear + Minu32(T_PHYSICS_SWEEP, gMarchingTerrain.chunkCount);
    while (visited < numVisits && synced < T_MAX_PHYSICS_SYNCS_PER_FRAME)
    {
        u32 i;
        if (visited < numNear)
            i = gMarchingTerrain.nearChunks[visited];
        else
        {
            i = gMarchingTerrain.physicsSyncCursor++;
            if (gMarchingTerrain.physicsSyncCursor >= gMarchingTerrain.chunkCount)
                gMarchingTerrain.physicsSyncCursor = 0u;
        }
        visited++;

        tChunk* chunk = &gMarchingTerrain.chunks[i];
        if (!chunk->physicsDirty) continue;

        // out of range: skip the box3d BVH build. tear down an existing collider, or
        // leave physicsDirty set so it's revisited once the camera gets close enough
        if (!tChunkNearCameraForPhysics(chunk)) {
            if (chunk->physicsBody != 0u) {
                tDestroyChunkPhysics(chunk);
                chunk->physicsDirty = false;
            }
            continue;
        }

        tSyncChunkPhysics(chunk);
        chunk->physicsDirty = false;
        synced++;
    }
}

// UINT32_MAX when the chunk is not resident
static u32 tFindChunkIndex(int3 min)
{
    const u32 xzMask = (1u << T_LOOKUP_XZ_BITS) - 1u, yMask = (1u << T_LOOKUP_Y_BITS) - 1u;
    u32 x = (u32)(min.x / T_CHUNK_CELLS) & xzMask;
    u32 y = (u32)(min.y / T_CHUNK_CELLS) & yMask;
    u32 z = (u32)(min.z / T_CHUNK_CELLS) & xzMask;
    u32* cached = &gMarchingTerrain.lookupCache[(((z << T_LOOKUP_XZ_BITS) | x) << T_LOOKUP_Y_BITS) | y];
    if (*cached < gMarchingTerrain.chunkCount)
    {
        const f32* hotMin = gMarchingTerrain.chunksHot[*cached].min;
        if (hotMin[0] == (f32)min.x && hotMin[1] == (f32)min.y && hotMin[2] == (f32)min.z) return *cached;
    }

    const u32* found = (const u32*)HMFind(&gMarchingTerrain.chunkLookup, tChunkKey(min));
    if (!found) return UINT32_MAX;
    *cached = *found;
    return *found;
}

// out: UINT32_MAX when there is no room
static u32 GetOrCreateChunk(int3 min)
{
    u32 index = tFindChunkIndex(min);
    tChunk* chunk;
    if (index != UINT32_MAX)
    {
        // past the cap this only marks the chunk queued, no need to search the jobs for it: tens of thousands are dirty while streaming
        if (gMarchingTerrain.chunksHot[index].dirty &&
            (gMarchingTerrain.builtThisFrame >= T_MAX_BUILDS_PER_FRAME || !ChunkBuildInFlight(index)))
        {
            chunk = &gMarchingTerrain.chunks[index];
            if (chunk->pendingState == PENDING_NONE) ScheduleChunkBuild(index, chunk);
        }
        return index;
    }

    index = tAllocChunkSlot();
    if (index == UINT32_MAX) {
        AX_WARN("marching terrain chunk allocation failed");
        return UINT32_MAX;
    }
    chunk = &gMarchingTerrain.chunks[index];
    *chunk = (tChunk){
        .min = min,
        .buildState = CHUNK_UNBUILT,
        .pendingState = PENDING_NONE,
        .grass = { .slot = UINT32_MAX }
    };
    chunk->aabbMin = ToFloat3(min);
    chunk->aabbMax = F3AddF(chunk->aabbMin, (f32)T_CHUNK_CELLS);
    f32 x0 = chunk->aabbMin.x, z0 = chunk->aabbMin.z, x1 = chunk->aabbMax.x, z1 = chunk->aabbMax.z;
    ALIGNSIMD f32 ground[4];
    VecStore(ground, TD_HeightV(VecSetR(x0, x1, x0, x1), VecSetR(z0, z0, z1, z1)));
    f32 lowest = Minf32(Minf32(ground[0], ground[1]), Minf32(ground[2], ground[3]));
    chunk->buried = chunk->aabbMax.y + TD_ROCK_REACH + 1.0f < lowest;
    HMInsert(&gMarchingTerrain.chunkLookup, tChunkKey(min), &index);
    gMarchingTerrain.chunksHot[index] = (tChunkHot){ { chunk->aabbMin.x, chunk->aabbMin.y, chunk->aabbMin.z }, 1u };
    ScheduleChunkBuild(index, chunk);
    return index;
}

static tDrawMesh tChunkDrawMesh(const tChunk* chunk)
{
    bool hasLod = chunk->mesh.lodIndices.heapPtr != NULL;
    return (tDrawMesh){
        .firstIndex    = chunk->mesh.indices.first,
        .indexCount    = chunk->mesh.indices.count,
        .lodFirstIndex = hasLod ? chunk->mesh.lodIndices.first : 0u,
        .lodIndexCount = hasLod ? chunk->mesh.lodIndices.count : 0u,
        .baseVertex    = chunk->mesh.vertices.first,
        .y             = (s16)(chunk->min.y / T_CHUNK_CELLS),
        .buried        = chunk->buried
    };
}

static bool tChunkHasMesh(const tChunk* chunk)
{
    return chunk->mesh.indices.count != 0 && chunk->mesh.vertices.heapPtr && chunk->mesh.indices.heapPtr;
}

// false when the draw list is full
static bool tEmitDraw(s32 chunkX, s32 chunkZ, const tDrawMesh* mesh)
{
    float3 aabbMin = { (f32)(chunkX * T_CHUNK_CELLS), (f32)(mesh->y * T_CHUNK_CELLS), (f32)(chunkZ * T_CHUNK_CELLS) };
    // cave walls far from an eye over the ground cannot be seen, not drawn and they cast no shadow
    if (mesh->buried && gMarchingTerrain.eyeAboveGround &&
        !tAABBWithinRadius(aabbMin, F3AddF(aabbMin, (f32)T_CHUNK_CELLS), g_RenderSettings.caveDrawDistance))
        return true;

    if (gMarchingTerrain.numChunkDraws >= MAX_TERRAIN_CHUNK_DRAWS)
    {
        AX_ERROR("max draw chunk");
        return false;
    }
    if (chunkX < INT16_MIN || chunkX > INT16_MAX || chunkZ < INT16_MIN || chunkZ > INT16_MAX)
    {
        AX_WARN("terrain chunk draw skipped: chunk coord out of s16 range");
        return true;
    }

    // Marching cubes emits an indexed mesh. Indirect commands address index heap
    // ranges; using vertex ranges here made every draw fetch unrelated indices.
    TerrainChunkDraw draw;
    bool useLod = mesh->lodIndexCount && tChunkUsesLod(aabbMin);
    draw.firstIndex = useLod ? mesh->lodFirstIndex : mesh->firstIndex;
    draw.indexCount = useLod ? mesh->lodIndexCount : mesh->indexCount;
    draw.baseVertex = (s32)mesh->baseVertex;
    draw.chunkXY    = (u32)(u16)(s16)chunkX | ((u32)(u16)mesh->y << 16);
    draw.chunkZ     = (u32)(u16)(s16)chunkZ;
    // shadows take the set the camera draws: a coarse caster under a full detail surface shadows itself in patches
    draw.shadowFirstIndex = draw.firstIndex;
    draw.shadowIndexCount = draw.indexCount;
    gMarchingTerrain.chunkDraws[gMarchingTerrain.numChunkDraws++] = draw;
    return true;
}

static bool tDrawChunk(const tChunk* chunk)
{
    if (!chunk || !tChunkHasMesh(chunk))
        return true;
    tDrawMesh mesh = tChunkDrawMesh(chunk);
    return tEmitDraw(chunk->min.x / T_CHUNK_CELLS, chunk->min.z / T_CHUNK_CELLS, &mesh);
}

static bool tChunkPresentable(const tChunk* chunk)
{
    if (!chunk) return false;
    if (chunk->mesh.vertices.heapPtr) return true;
    return chunk->buildState == CHUNK_READY && chunk->pendingState == PENDING_NONE;
}

f32 tLoadProgress(f32 radius)
{
    if (!tGetEnabled()) return 1.0f;
    if (!gMarchingTerrain.initialized) return 0.0f;
    u32 total = 0u, ready = 0u;
    IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
    {
        const tChunk* chunk = &gMarchingTerrain.chunks[bitId];
        if (!tChunkWithinRadius(chunk, radius)) continue;
        total++;
        ready += tChunkPresentable(chunk) && !tChunkIsDirty(chunk);
    });
    return total ? (f32)ready / (f32)total : 0.0f;
}

// vertical band of chunks that can hold surface geometry for the engine density field
// one place so every traversal query, floors the range identically
static void tChunkYRange(s32 step, s32* chunkYMin, s32* chunkYMax)
{
    f32 yMin, yMax;
    TD_GetYRange(&yMin, &yMax);
    *chunkYMin = (s32)Floorf32(yMin / (f32)step);
    *chunkYMax = (s32)Floorf32(yMax / (f32)step);
}

static bool tSubmitChunkColumn(s32 chunkX, s32 chunkZ, s32 chunkYMin, s32 chunkYMax, bool useFrustum)
{
    const s32 step = T_CHUNK_CELLS;
    const f32 radius = tDrawDistance();
    if (tColumnBeyond((f32)(chunkX * step), (f32)(chunkZ * step), radius)) return true;
    if (tColumnBeyond((f32)(chunkX * step), (f32)(chunkZ * step), T_FULL_COLUMN_RANGE))
    {
        s32 bandLo, bandHi;
        tColumnBand(chunkX, chunkZ, &bandLo, &bandHi);
        chunkYMin = Maxs32(chunkYMin, bandLo);
        chunkYMax = Mins32(chunkYMax, bandHi);
        if (chunkYMin > chunkYMax) return true;
    }
    float3 columnMin = { (f32)(chunkX * step), (f32)(chunkYMin * step), (f32)(chunkZ * step) };
    float3 columnMax = { columnMin.x + (f32)step, (f32)((chunkYMax + 1) * step), columnMin.z + (f32)step };
    if (!tAABBWithinRadius(columnMin, columnMax, radius)) return true;
    // most columns are behind the camera, one test instead of one per chunk
    bool columnVisible = !useFrustum || tAABBVisible(columnMin, columnMax, gMarchingTerrain.frustum);

    tColumnDrawEntry* cache = tColumnDraw(chunkX, chunkZ);
    if (cache->settled && cache->x == chunkX && cache->z == chunkZ && cache->lo == chunkYMin && cache->hi == chunkYMax)
    {
        if (!columnVisible) return true;
        for (u32 i = 0; i < cache->numMeshes; i++)
        {
            const tDrawMesh* mesh = &cache->meshes[i];
            float3 aabbMin = { columnMin.x, (f32)(mesh->y * step), columnMin.z };
            float3 aabbMax = F3AddF(aabbMin, (f32)step);
            if (!tAABBWithinRadius(aabbMin, aabbMax, radius) ||
                (useFrustum && !tAABBVisible(aabbMin, aabbMax, gMarchingTerrain.frustum)))
                continue;
            if (!tEmitDraw(chunkX, chunkZ, mesh))
                return false;
        }
        return true;
    }

    // off screen, nothing missing and no build left to hand out: nothing to do here this frame. a long view
    // distance streams for many frames, the walk would look up every resident chunk in each of them
    bool sameColumn = cache->x == chunkX && cache->z == chunkZ && cache->lo == chunkYMin && cache->hi == chunkYMax;
    if (!columnVisible && sameColumn && cache->resident && gMarchingTerrain.builtThisFrame >= T_MAX_BUILDS_PER_FRAME)
        return true;

    bool settled = true, resident = true;
    tColumnDrawEntry entry = { chunkX, chunkZ, (s16)chunkYMin, (s16)chunkYMax, 1u, 1u, 0u };
    for (s32 y = chunkYMin; y <= chunkYMax; y++)
    {
        int3 min = { chunkX * step, y * step, chunkZ * step };
        float3 aabbMin = ToFloat3(min);
        float3 aabbMax = F3AddF(aabbMin, (f32)step);

        // Distance controls residency. Frustum culling only controls drawing.
        if (!tAABBWithinRadius(aabbMin, aabbMax, radius))
        {
            settled = resident = false;
            continue;
        }

        u32 index = GetOrCreateChunk(min);
        if (index == UINT32_MAX)
        {
            settled = resident = false;
            continue;
        }

        if (settled)
        {
            const tChunk* built = &gMarchingTerrain.chunks[index];
            settled = !gMarchingTerrain.chunksHot[index].dirty && built->buildState == CHUNK_READY && built->pendingState == PENDING_NONE;
            if (settled && tChunkHasMesh(built))
            {
                settled = entry.numMeshes < T_COLUMN_DRAWS;
                if (settled) entry.meshes[entry.numMeshes++] = tChunkDrawMesh(built);
            }
        }

        if (!columnVisible || (useFrustum && !tAABBVisible(aabbMin, aabbMax, gMarchingTerrain.frustum)))
        {
            gMarchingTerrain.culledChunks++;
            continue;
        }

        const tChunk* chunk = &gMarchingTerrain.chunks[index];
        if (!tChunkPresentable(chunk))
            continue;
        if (!tDrawChunk(chunk))
            return false;
    }

    if (!settled)
        entry = (tColumnDrawEntry){ chunkX, chunkZ, (s16)chunkYMin, (s16)chunkYMax, 0u, (u8)resident, 0u };
    *cache = entry;
    return true;
}

static void tSubmitTerrain(bool useFrustum)
{
    s32 centerX = (s32)Floorf32(g_Camera.position.x / (f32)T_CHUNK_CELLS);
    s32 centerZ = (s32)Floorf32(g_Camera.position.z / (f32)T_CHUNK_CELLS);
    s32 radius = (s32)(tDrawDistance() / (f32)T_CHUNK_CELLS) + 1;
    s32 chunkYMin, chunkYMax;
    tChunkYRange(T_CHUNK_CELLS, &chunkYMin, &chunkYMax);

    // Near shells first so the build budget fills terrain around the camera.
    for (s32 shell = 0; shell <= radius; shell++)
    for (s32 z = -shell; z <= shell; z++)
    {
        // full rows at both ends of the shell, its two sides between them
        s32 xStep = Abss32(z) == shell ? 1 : 2 * shell;
        for (s32 x = -shell; x <= shell; x += xStep)
            if (!tSubmitChunkColumn(centerX + x, centerZ + z, chunkYMin, chunkYMax, useFrustum))
                return;
    }
}

// off screen chunks still cast into the view, append them after the visible draws
static void tSubmitShadowCasters(void)
{
    f32 casterRadius = g_RenderSettings.shadowMaxDistance * T_SHADOW_CASTER_RADIUS_SCALE;

    for (u32 i = 0; i < gMarchingTerrain.numNearChunks; i++)
    {
        const tChunk* chunk = &gMarchingTerrain.chunks[gMarchingTerrain.nearChunks[i]];
        if (!tChunkWithinRadius(chunk, casterRadius) ||
            tAABBVisible(chunk->aabbMin, chunk->aabbMax, gMarchingTerrain.frustum))
            continue;
        if (!tDrawChunk(chunk))
            return;
    }
}

u32 tPeakChunkCount(void)
{
    return gMarchingTerrain.peakChunkCount;
}

static void tLogStats(void)
{
#if defined(IS_WEB) && (defined(AX_ENABLE_LOGGING) || defined(_DEBUG) || defined(DEBUG))
    // web debug builds: memory budgets while the terrain streams in, see MemoryLogUsage
    static u64 lastMemoryTicks;
    if (SDL_GetTicks() - lastMemoryTicks > 10000u)
    {
        lastMemoryTicks = SDL_GetTicks();
        MemoryLogUsage("running");
        GeometryHeapLogUsage("running");
        AX_LOG("terrain chunks resident %u peak %u of %u", gMarchingTerrain.chunkCount, gMarchingTerrain.peakChunkCount, T_MAX_CHUNKS);
    }
#endif
    #if T_ENABLE_STATS
    u64 now = SDL_GetTicks();
    if (now - gMarchingTerrain.lastStatsTicks < 1000u)
        return;
    gMarchingTerrain.lastStatsTicks = now;
    AX_LOG("marching terrain : draws=%u built=%u resident=%u culled=%u empty=%u",
           gMarchingTerrain.numChunkDraws, gMarchingTerrain.builtThisFrame,
           gMarchingTerrain.chunkCount, gMarchingTerrain.culledChunks, gMarchingTerrain.emptyChunks);
    #endif
}

static void BeginTerrainFrame(void)
{
    float3 eye = g_Camera.position;
    gMarchingTerrain.eyeAboveGround = eye.y > VecGetX(TD_HeightV(VecSet1(eye.x), VecSet1(eye.z))) - 3.0f;
    gMarchingTerrain.numChunkDraws = 0;
    gMarchingTerrain.builtThisFrame = 0;
    gMarchingTerrain.culledChunks = 0;
    gMarchingTerrain.emptyChunks = 0;

    f32 viewportHeight = Maxf32((f32)g_Camera.viewportSize.y, 1.0f);
    f32 pixelsPerMeterAtOne = viewportHeight * 0.5f / SDL_tanf(g_Camera.verticalFOV * MATH_DegToRad * 0.5f);
    f32 lodPixelScale = T_LOD_CHUNK_DIAMETER * pixelsPerMeterAtOne / Maxf32(g_RenderSettings.terrainLodDistance, 0.001f);
    // the projected size, rounded down to T_LOD_PIXEL_QUANTUM, is at or under T_LOD_PIXEL_DIAMETER past this distance
    f32 lodDistance = lodPixelScale / (T_LOD_PIXEL_DIAMETER + T_LOD_PIXEL_QUANTUM);
    gMarchingTerrain.lodDistanceSq = lodDistance * lodDistance;
}

bool tMarchingInit(void)
{
    if (gMarchingTerrain.initialized)
        return true;
    MemSet(&gMarchingTerrain, 0, sizeof(gMarchingTerrain));

    gMarchingTerrain.jobSystem = JobSystem_Shared();
    if (!gMarchingTerrain.jobSystem)
    {
        AX_WARN("terrain has no job system!");
        return false;
    }

    gMarchingTerrain.generator.noise3D = tDensityNoise;
    gMarchingTerrain.generator.noise3DStrength = 1.0f;

    gMarchingTerrain.chunkDraws = AllocTLSFArray(TerrainChunkDraw, MAX_TERRAIN_CHUNK_DRAWS);
    gMarchingTerrain.occupiedChunksBitset = (u64*)AllocTLSF(T_CHUNK_BITSET_WORDS * sizeof(u64));
    gMarchingTerrain.chunkDensity = (s8*)AllocTLSF(sizeof(s8) * (size_t)T_SAMPLES_TOTAL * T_MAX_BUILD_JOBS);
    gMarchingTerrain.chunkLookup = HMCreate(T_MAX_CHUNKS, sizeof(u32));
    if (!gMarchingTerrain.chunkDraws || !gMarchingTerrain.occupiedChunksBitset || !gMarchingTerrain.chunkDensity)
    {
        AX_WARN("marching terrain allocation failed");
        tDestroy();
        return false;
    }
    MemsetZero(gMarchingTerrain.occupiedChunksBitset, T_CHUNK_BITSET_WORDS * sizeof(u64));

    // one scratch mesh container and bump arena per job slot so workers never share output
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++)
    {
        if (!tMeshDataInit(&gMarchingTerrain.buildJobs[i].scratchMesh)) { tDestroy(); return false; }
        if (!ArenaScratchCreate(&gMarchingTerrain.buildJobs[i].scratchArena, T_BUILD_SCRATCH_SIZE, "terrainChunkBuild")) { tDestroy(); return false; }
    }

    gMarchingTerrain.initialized = true;
    return true;
}

// warns with a per-section breakdown whenever a terrain frame exceeds this
#define T_STALL_LOG_THRESHOLD_US 2000ll

void tUpdate(void)
{
    if (!tMarchingInit() || !tGetEnabled()) {
        RendererSetTerrainChunkDraws(NULL, 0, 0);
        gMarchingTerrain.grass.drawCount = 0u;
        return;
    }

    Terrain_UpdateDigs();
    Terrain_UpdateLayers();

    s64 tBegin = TimeNow();
    u32 chunkCountBefore = gMarchingTerrain.chunkCount;

    ProfilerBegin(CpuZone_TerrainIntegrate);
    IntegrateFinishedBuilds();
    ProfilerEnd(CpuZone_TerrainIntegrate);
    s64 tIntegrate = TimeNow();
    ProfilerBegin(CpuZone_Foliage);
    Foliage_Update();
    ProfilerEnd(CpuZone_Foliage);
    s64 tFoliage = TimeNow();
    ProfilerBegin(CpuZone_TerrainResidency);
    tPromotePendingMeshes();
    s64 tPromote = TimeNow();

    BeginTerrainFrame();
    mat4x4 viewProj = M44Multiply(g_Camera.view, g_Camera.projection);
    FrustumPlanes frustum = CreateFrustumPlanesRevZ(viewProj);
    gMarchingTerrain.frustum = &frustum;

    tRemoveOutOfRangeChunks();
    ProfilerEnd(CpuZone_TerrainResidency);
    s64 tResidency = TimeNow();

    ProfilerBegin(CpuZone_TerrainSubmit);
    tSubmitTerrain(true);
    bool frustumCulled = gMarchingTerrain.numChunkDraws != 0;
    if (!frustumCulled) {
        tSubmitTerrain(false);
    }
    u32 numVisibleDraws = gMarchingTerrain.numChunkDraws;
    tGatherNearChunks(Maxf32(Maxf32(g_RenderSettings.shadowMaxDistance * T_SHADOW_CASTER_RADIUS_SCALE, T_PHYSICS_COLLIDER_RADIUS),
                             Clampf32(g_RenderSettings.grassDistance, 0.0f, TERRAIN_GRASS_MAX_DISTANCE) + T_GRASS_KEEP_MARGIN));
    if (frustumCulled) {
        tSubmitShadowCasters();
    }
    ProfilerEnd(CpuZone_TerrainSubmit);
    s64 tSubmit = TimeNow();
    ProfilerBegin(CpuZone_Grass);
    if (g_RenderSettings.terrainWireframe) // grass would hide the wires
        gMarchingTerrain.grass.drawCount = 0u;
    else
        tUpdateGrass();
    ProfilerEnd(CpuZone_Grass);

    ProfilerBegin(CpuZone_TerrainPhysics);
    tSyncDirtyPhysics();
    s64 tPhysics = TimeNow();
    ProfilerEnd(CpuZone_TerrainPhysics);
    tLogStats();
    RendererSetTerrainChunkDraws(gMarchingTerrain.chunkDraws, numVisibleDraws, gMarchingTerrain.numChunkDraws);
    RendererSetTerrainBrush(gMarchingTerrain.brushPos, gMarchingTerrain.brushActive ? gMarchingTerrain.brushRadius : 0.0f);
    s64 tEnd = TimeNow();

    s64 totalUs = TimeToMicroseconds(tEnd - tBegin);
    if (totalUs >= T_STALL_LOG_THRESHOLD_US)
    {
        // AX_WARN("terrain frame stall %lldus [integrate=%lld foliage=%lld promote=%lld residency=%lld "
        //         "submit=%lld physics=%lld upload=%lld] newChunks=%u chunkCount=%u draws=%u",
        //         (long long)totalUs,
        //         (long long)TimeToMicroseconds(tIntegrate - tBegin),
        //         (long long)TimeToMicroseconds(tFoliage - tIntegrate),
        //         (long long)TimeToMicroseconds(tPromote - tFoliage),
        //         (long long)TimeToMicroseconds(tResidency - tPromote),
        //         (long long)TimeToMicroseconds(tSubmit - tResidency),
        //         (long long)TimeToMicroseconds(tPhysics - tSubmit),
        //         (long long)TimeToMicroseconds(tEnd - tPhysics),
        //         gMarchingTerrain.chunkCount - chunkCountBefore,
        //         gMarchingTerrain.chunkCount, gMarchingTerrain.numChunkDraws);
    }
}

// benchmark hooks of the profiler. the job slot with the heaviest built chunk, nothing is uploaded
void* ProfilerTerrainAcquireJob(u32* outIndexCount)
{
    if (!gMarchingTerrain.initialized) return NULL;
    tDrainBuildJobs();

    const tChunk* heaviest = NULL;
    for (u32 i = 0; i < gMarchingTerrain.chunkCount; i++)
    {
        const tChunk* chunk = &gMarchingTerrain.chunks[i];
        if (!heaviest || chunk->mesh.indices.count > heaviest->mesh.indices.count) heaviest = chunk;
    }
    if (!heaviest || heaviest->mesh.indices.count == 0u) return NULL;

    tBuildJob* job = &gMarchingTerrain.buildJobs[0];
    job->min = heaviest->min;
    *outIndexCount = heaviest->mesh.indices.count;
    return job;
}

void ProfilerTerrainBuildChunk(void* userData)
{
    tBuildJob* job = (tBuildJob*)userData;
    BeginBuildJob(job);
    if (!PrepareBuildScratch(job) || !GenerateChunkMesh(job))
        AX_WARN("profiler chunk build failed");
    FinishBuildJob(job);
}

void tInvalidateAll(void)
{
    if (gMarchingTerrain.initialized)
        tClearChunks();
}

void tInvalidateRegion(float3 mn, float3 mx)
{
    if (!gMarchingTerrain.initialized)
        return;

    IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
    {
        tChunk* chunk = &gMarchingTerrain.chunks[bitId];
        // the chunk's 19^3 sample grid reaches one voxel below aabbMin and two above
        // aabbMax, and gradients read one more; pad like TerrainRemeshRegion does
        f32 pad = 2.0f;
        if (mx.x < chunk->aabbMin.x - pad || mn.x > chunk->aabbMax.x + pad ||
            mx.y < chunk->aabbMin.y - pad || mn.y > chunk->aabbMax.y + pad ||
            mx.z < chunk->aabbMin.z - pad || mn.z > chunk->aabbMax.z + pad)
        {
            continue;
        }

        tSetChunkDirty(chunk, true);
    });
}

static void tStaleGrass(tChunk* chunk, float3 mn, float3 mx)
{
    f32 pad = 1.0f; // blades reach this far from their root
    if (mx.x < chunk->aabbMin.x - pad || mn.x > chunk->aabbMax.x + pad ||
        mx.y < chunk->aabbMin.y - pad || mn.y > chunk->aabbMax.y + pad ||
        mx.z < chunk->aabbMin.z - pad || mn.z > chunk->aabbMax.z + pad)
        return;
    chunk->grassStale = true;
}

void tInvalidateGrass(float3 mn, float3 mx)
{
    if (!gMarchingTerrain.initialized)
        return;

    // the chunks the box can reach are looked up: every chunk that gets foliage calls this, a walk over all of them
    // cost ms a frame while a long view distance streamed
    const f32 size = (f32)T_CHUNK_CELLS;
    s32 x0 = (s32)Floorf32((mn.x - 1.0f) / size), x1 = (s32)Floorf32((mx.x + 1.0f) / size);
    s32 y0 = (s32)Floorf32((mn.y - 1.0f) / size), y1 = (s32)Floorf32((mx.y + 1.0f) / size);
    s32 z0 = (s32)Floorf32((mn.z - 1.0f) / size), z1 = (s32)Floorf32((mx.z + 1.0f) / size);

    if ((u64)(x1 - x0 + 1) * (u64)(y1 - y0 + 1) * (u64)(z1 - z0 + 1) > (u64)gMarchingTerrain.chunkCount)
    {
        IterateSetBits(gMarchingTerrain.occupiedChunksBitset, T_MAX_CHUNKS,
        {
            tStaleGrass(&gMarchingTerrain.chunks[bitId], mn, mx);
        });
        return;
    }

    // one chunk past the range on each side, the test above takes boxes that only touch
    for (s32 x = x0 - 1; x <= x1; x++)
    for (s32 y = y0 - 1; y <= y1; y++)
    for (s32 z = z0 - 1; z <= z1; z++)
    {
        u32 index = tFindChunkIndex((int3){ x * T_CHUNK_CELLS, y * T_CHUNK_CELLS, z * T_CHUNK_CELLS });
        if (index != UINT32_MAX) tStaleGrass(&gMarchingTerrain.chunks[index], mn, mx);
    }
}

void tSetBrushCursor(float3 position, f32 radius, bool active)
{
    gMarchingTerrain.brushPos = position;
    gMarchingTerrain.brushRadius = radius;
    gMarchingTerrain.brushActive = active && radius > 0.0f;
}

void tMarchingDestroy()
{
    if (!gMarchingTerrain.initialized && !gMarchingTerrain.jobSystem && !gMarchingTerrain.chunkDraws &&
        !gMarchingTerrain.occupiedChunksBitset && !gMarchingTerrain.chunkLookup.keys) {
        return;
    }

    RendererSetTerrainChunkDraws(NULL, 0, 0);
    tClearChunks(); // drains in-flight builds first
    TerrainGrass_Destroy(&gMarchingTerrain.grass);
    HMDestroy(&gMarchingTerrain.chunkLookup);
    DeAllocTLSF(gMarchingTerrain.chunkDraws);
    DeAllocTLSF(gMarchingTerrain.occupiedChunksBitset);
    DeAllocTLSF(gMarchingTerrain.chunkDensity);
    for (u32 i = 0; i < T_MAX_BUILD_JOBS; i++) {
        tMeshDataDestroy(&gMarchingTerrain.buildJobs[i].scratchMesh);
        ArenaScratchDestroy(&gMarchingTerrain.buildJobs[i].scratchArena);
    }
    MemSet(&gMarchingTerrain, 0, sizeof(gMarchingTerrain));
}
