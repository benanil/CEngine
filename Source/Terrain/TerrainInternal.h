#ifndef TERRAIN_INTERNAL_H
#define TERRAIN_INTERNAL_H

#include "Include/Graphics.h"
#include "Include/Memory.h"
#include "Include/JobSystem.h"
#include "Include/Scene.h"
#include "Include/Terrain.h"
#include "Math/Vec3Wide.h"

#define GRASS_PER_METER        4
#define GRASS_PER_CHUNK        (2 * GRASS_PER_METER * T_CHUNK_CELLS * T_CHUNK_CELLS) // 2048, slot size
// element COUNT (not bytes) of the shared grass instance heap. only near lod0 chunks
// grow grass, so a fraction of MAX_CHUNKS * GRASS_PER_CHUNK is plenty. ~2M * 8B = 16 MB, 1024 slots
#define T_MAX_GRASS      (1u << 21)
#define T_GRASS_MAX_SLOTS (T_MAX_GRASS / GRASS_PER_CHUNK)
#define T_GRASS_MAX_DRAWS 4096u
#define T_GRASS_DRY_BIT   (1u << 31) // of GrassInstance.xzSlope
#define T_GRASS_RANK_SHIFT 19u       // of GrassInstance.ySlopeRankSlot, 3 bits
#define T_GRASS_SLOT_SHIFT 22u       // 10 bits
#ifdef IS_MOBILE
#define T_GRASS_NEAR_DISTANCE   22.0f  // all tufts and blades, phones are vertex and fill bound on the blades
#define T_GRASS_MID_DISTANCE    40.0f  // half of the tufts with GRASS_BLADES_MID blades, a quarter with GRASS_BLADES_FAR past this
#else
#define T_GRASS_NEAR_DISTANCE   40.0f  // all tufts and blades
#define T_GRASS_MID_DISTANCE    80.0f  // half of the tufts with GRASS_BLADES_MID blades, a quarter with GRASS_BLADES_FAR past this
#endif
#define GRASS_BLADE_INDICES   (GRASS_BLADE_TRIANGLES * 3u)
#define GRASS_NEAR_INDICES    (GRASS_BLADES_NEAR * GRASS_BLADE_INDICES) // the mid lod draws a prefix of them
#define GRASS_FAR_INDICES     (GRASS_BLADES_FAR * 3u) // one triangle a blade, stored after the near ones
#define T_GRASS_KEEP_MARGIN     15.0f  // hysteresis, slots are freed past view distance + this
#define T_GRASS_MAX_JOBS        4u     // also the most chunk uploads a frame can hold
// one staged chunk: its tufts followed by its TerrainGrassChunkInfo
#define T_GRASS_STAGE_STRIDE    (GRASS_PER_CHUNK * sizeof(GrassInstance) + sizeof(TerrainGrassChunkInfo))

// chunk grid: 16^3 cells, 17^3 cell corners, one extra sample on every side for
// central difference gradients -> 19^3 samples. sample (x,y,z) maps to corner (x-1,y-1,z-1)
#define T_SAMPLES_AXIS   19
#define T_VOXEL_SIZE     1.0f   // meters per cell at lod 0
#define T_SAMPLES_TOTAL  (T_SAMPLES_AXIS * T_SAMPLES_AXIS * T_SAMPLES_AXIS)

// world y of the solid bedrock floor. The visible floor surface is half a voxel above
// this so integer lattice samples at the protected bottom stay solid instead of zero.
#define TERRAIN_BEDROCK_Y      (-60.0f)
#define TERRAIN_BEDROCK_SURFACE_Y (TERRAIN_BEDROCK_Y + 0.5f)

// resident chunk slots, sized for TERRAIN_DRAW_DISTANCE_MAX (~15 vertical chunks per column)
#if defined(IS_MOBILE)
#define T_MAX_CHUNKS                 16384u
#elif defined(IS_WEB)
#define T_MAX_CHUNKS                 24576u
#else
#define T_MAX_CHUNKS                 229376u // ~162k resident at 2000 m
#endif
#define T_CHUNK_BITSET_WORDS        ((T_MAX_CHUNKS + 63ull) / 64ull)
#define T_CHUNK_CELLS_PER_VOLUME (T_CHUNK_CELLS * T_CHUNK_CELLS * T_CHUNK_CELLS)
// Regular cells: max 12 edge vertices/cell before sharing. Shared-grid edge count is lower,
// but this keeps cap simple and safe. Transition slots add more.
#define T_CHUNK_VERTEX_CAP (T_CHUNK_CELLS_PER_VOLUME * 8u)
// MC regular cells can emit up to 5 triangles/cell. Transitions add some slack.
#define T_CHUNK_INDEX_CAP  (T_CHUNK_CELLS_PER_VOLUME * 24u)
// Non-indexed Marching Cubes needs one vertex for every triangle index.
#define T_MARCHING_VERTEX_CAP (T_CHUNK_INDEX_CAP * 2u / 3u)
// lod 1: meshopt simplify of the lod 0 index set over the same vertices (none added or moved),
// chunk border locked so every neighbor matches without cracks
#define T_LOD_TARGET_RATIO   0.20f // wanted index count relative to lod 0
#define T_LOD_MAX_ERROR      1.0f // meters, simplify stops here even above the target
#define T_LOD_MAX_KEEP_RATIO 0.8f  // no lod when simplify keeps more than this of lod 0
#define T_LOD_MIN_INDICES    192u  // smaller meshes are mostly locked border
// lod 1 is picked from the projected chunk size in pixels. RenderSettings.terrainLodDistance
// scales the distance (higher = lod 1 sooner, quality presets: low 3.0, ultra 0.5), lod 1 at or under T_LOD_PIXEL_DIAMETER (quantized to T_LOD_PIXEL_QUANTUM)
#define T_LOD_PIXEL_DIAMETER 128.0f
#define T_LOD_PIXEL_QUANTUM  8.0f
#define T_LOD_CHUNK_DIAMETER (1.5f * (f32)T_CHUNK_CELLS) // typical projected extent of a chunk cube
#if defined(IS_MOBILE) || defined(IS_WEB)
#define T_MAX_BUILDS_PER_FRAME        32u
#else
// a chunk takes well under a ms and the long view distances stream by this cap: 64 kept about 5 of 8 cores busy, 128
// fills them and 192 loads no faster
#define T_MAX_BUILDS_PER_FRAME        128u
#endif
// bump buffer for buildVertices + buildIndices + mesher edgeCache; scales ~cubically
// with T_CHUNK_CELLS. undersizing spills to the slow TLSF fallback (AX_WARN "arena spilled")
// one per build job: a build takes under 1.5 MB, 2 keeps the desktop's 128 jobs at 256 MB
#if defined(IS_MOBILE) || defined(IS_WEB)
#define T_BUILD_SCRATCH_SIZE         (4ull * 1024ull * 1024ull)
#else
#define T_BUILD_SCRATCH_SIZE         (2ull * 1024ull * 1024ull)
#endif
#define T_MAX_PHYSICS_SYNCS_PER_FRAME 2u
// max concurrent chunk builds (job system thread pool auto-sizes to core count, but only
// this many can be in-flight); too small causes bursty main-thread integration -> stutter
#define T_MAX_BUILD_JOBS T_MAX_BUILDS_PER_FRAME
#define T_ENABLE_STATS 0

// densities are clamped signed distance in meters, negative inside the solid, scaled so
// that +-TERRAIN_SDF_CLAMP maps to +-127. the scale is world fixed (NOT per lod): the
// transvoxel transition cells are only crack free when a coarse sample equals the fine
// sample at the same world position, which per lod scaling would break
#define TERRAIN_SDF_CLAMP      4.0f
// meters to the s8 samples of the density grid and the sculpt deltas, and back
#define T_SDF_ENCODE           (127.0f / TERRAIN_SDF_CLAMP)
#define T_SDF_DECODE           (TERRAIN_SDF_CLAMP / 127.0f)

// chunk density array storage: source samples already are s8 (+-127), so the mesher
// array stores them unchanged (1 byte/sample) and decodes to meters on read
#define T_DENSITY_DECODE_SCALE (-(TERRAIN_SDF_CLAMP) / 127.0f)

#define T_LAYER_COUNT 14u
#define T_GRASS_LAYER 0u
#define T_DIRT_LAYER  1u      // brown mud and leaves, grows dry blades
#define T_DESERT_SAND_LAYER 4u
#define T_DESERT_ROCK_LAYER 5u
#define T_MOUNTAIN_ROCK_LAYER 6u
#define T_MOUNTAIN_GROUND_LAYER 7u
#define T_ORE_LAYER   8u      // coal, copper, tin, iron, in RockOre order (Scripts/GenerateOreTextures.py)
#define T_TILLED_LAYER 12u    // hoed earth (Scripts/GenerateSoilTexture.py), painted by Terrain_MarkTilled
#define T_TILLED_PAINT (T_TILLED_LAYER + 1u) // paint 0 is the untouched ground
#define T_MEADOW_LAYER 13u    // rocky ground with green growth, patches of the grass ground
// a vertex's materials: layer a 4 bits, ore 3, underground 1, layer b 4, ore amount 4, weight of a 8, desert 4, mountain 4
#define T_LAYER_MASK  0x0Fu
#define T_UNDERGROUND_BIT 0x80u // dug or cave ground: no high rock over it

// biomes are cells of a jittered grid (cellular noise), one biome each, and every cell has its own terrain
// frequency and height. the borders are bent with noise and BLEND meters around them mix the neighbours
#define T_BIOME_CELL        1620.0f // meters between cell centers
#define T_BIOME_BLEND       130.0f // meters of the mix between two cells
#define T_BIOME_WARP        45.0f  // how far noise bends the borders
#define T_BIOME_AMP_MAX     1.25f  // largest height multiplier of a cell
#define T_GROVE_CELL        220.0f // meters between the centers of the tree cells of the green land
#define T_GROVE_BLEND       40.0f  // meters where oak and ash mix
#define T_GROVE_WARP        25.0f  // how far noise bends the grove borders
#define TD_ROCK_REACH       5.0f   // meters the rock erosion can move the surface
// meters the 3D carve can move the surface at most: its first octave is 1, carveAmplitude scales the second
purefn f32 TD_CarveReach(f32 carveAmplitude) { return 1.0f + carveAmplitude; }
#define T_MOUNTAIN_FLAT     0.82f  // mountain ground at least this level (normal y) grows grass blades

// biome weights of four points, temperate is what desert and mountain leave
typedef struct TDBiome_
{
    v128f desert;
    v128f mountain;
} TDBiome;

#define T_FOLIAGE_MAX_PER_CHUNK 256u

// one tuft of grass blades, 8 bytes, fed to the grass draw as an instance-rate vertex attribute.
// positions are chunk-relative, 12 bits over the 16 m chunk (4 mm); the shader adds chunks[slot].origin.
// blade directions, sizes and phases are hashed from the position, so no random needs storing.
typedef struct GrassInstance_
{
    u32 xzSlope;        // x 12 bits | z 12 | ground rise along x 7 | dry 1
    u32 ySlopeRankSlot; // y 12 bits | ground rise along z 7 | rank in the chunk in eighths 3 | terrain chunk slot 10
} GrassInstance;

typedef struct TerrainGrassChunk_
{
    u32 slot;
    u32 count;
    float3 origin;
    float3 aabbMin;
    float3 aabbMax;
} TerrainGrassChunk;

typedef struct TerrainFoliageState_
{
    SDL_GPUGraphicsPipeline* pipeline;
    SDL_GPUGraphicsPipeline* depthPipeline;
    SDL_GPUSampleCount sampleCount; // msaa count the pipeline was built with
    SDL_GPUBuffer* grassBuffer;
    SDL_GPUBuffer* chunkBuffer;
    SDL_GPUBuffer* indirectBuffer;
    SDL_GPUBuffer* indexBuffer; // the triangles of one tuft, see TerrainGrassCreateIndices
    SDL_GPUTransferBuffer* transfer; // T_GRASS_MAX_JOBS staged chunks, then the draw commands
    u8* mapped;                      // non null while chunks are staged
    u16 stagedSlots[T_GRASS_MAX_JOBS];
    u16 stagedCounts[T_GRASS_MAX_JOBS];
    u32 numStaged;
    FrustumPlanes frustum;
    SDL_GPUIndexedIndirectDrawCommand draws[T_GRASS_MAX_DRAWS];
    u16 freeSlots[T_GRASS_MAX_SLOTS];
    u32 drawCount;
    u32 freeCount;
    bool initialized;
} TerrainGrassState;

typedef struct MaterialBlend_
{
    u8 primary;
    u8 secondary;
    u8 primaryWeight;
} MaterialBlend;

typedef struct MaterialBlendW_
{
    v128u primary;
    v128u secondary;
    v128u primaryWeight;
} MaterialBlendW;


// 20 oct, 8 material index, 4 weight
typedef struct tMeshData_
{
    tVertex*  vertices;      // fixed-capacity ranges in the terrain geometry heaps
    u16*      indices;       // chunk-relative, values always < T_MARCHING_VERTEX_CAP
	s32 numIndices;
	s32 numVertices;
	s32 vertexCapacity;          // pushes beyond capacity are dropped (heaps are shared,
	s32 indexCapacity;           // an overrun would corrupt other chunks' meshes)
	s32 secondaryCapacity;
} tMeshData;

typedef struct GeometryRange_
{
    void* heapPtr;
    u32   first;
    u32   count;
} GeometryRange;

typedef struct PhysicsMesh_
{
    struct b3Vec3* vertices;
    s32*    indices;
    u32     vertexCount;
    u32     indexCount;
} PhysicsMesh;

typedef struct tMeshHandle_
{
    GeometryRange vertices;
    GeometryRange indices;
    GeometryRange lodIndices; // coarse index set over the same vertices, empty when the chunk has no lod
    PhysicsMesh   physics;
} tMeshHandle;

typedef enum ChunkBuildState_
{
    // Valid lifecycle transitions:
    // UNBUILT  -> QUEUED -> BUILDING -> PENDING -> READY
    // UNBUILT  -> BUILDING
    // BUILDING -> QUEUED    (job submit/drain failed; retry later)
    // BUILDING -> READY     (build produced an empty, presentable chunk)
    // BUILDING -> FAILED    (first build failed and no live/pending mesh exists)
    // READY    -> PENDING   (background rebuild finished; old mesh stays visible until promote)
    // FAILED   -> QUEUED/BUILDING
    // READY can also have a rebuild in flight without changing state; ChunkBuildInFlight
    // tracks that so the existing mesh/empty chunk remains presentable.
    CHUNK_UNBUILT,
    CHUNK_QUEUED,
    CHUNK_BUILDING,
    CHUNK_PENDING,
    CHUNK_READY,
    CHUNK_FAILED,
    CHUNK_MAX_STATE
} ChunkBuildState;

typedef enum PendingMeshState_
{
    PENDING_NONE,
    PENDING_MESH,
    PENDING_EMPTY
} PendingMeshState;

// an area without grass blades: building pieces, patches and the footprints of foliage
typedef struct GrassClear_
{
    float2 center;
    f32    halfX, halfZ, sinA, cosA;
    f32    soft;
    f32    reach;  // distance from the center that can be affected
    u32    shape;  // 0 free slot, 1 box, 2 disc
} GrassClear;

#define T_GRASS_FOLIAGE_CLEARS 256u // foliage footprints near one chunk

typedef struct FoliageEntity_
{
    Range range;
    u32 typeIndex;
    u32 key; // placement hash, identifies broken objects across rebuilds
} FoliageEntity;

typedef struct tChunk_
{
    int3   min;
    float3 aabbMin;
    float3 aabbMax;
    // chunk mesh lives in the tVertexData geometry heap; the GPU mirror draws it
    // without any per-frame copy
    tMeshHandle mesh;
    tMeshHandle pendingMesh;
    // cached 19^3 density grid backing the last successful build, TLSF-owned, T_SAMPLES_TOTAL
    // bytes, same [x][y][z] transposed layout tBuildDensity feeds the mesher (see
    // MarchingTerrain.c IntegrateFinishedBuilds). Foliage placement reads this directly
    // instead of resampling the field (noise + edit overlay), which is expensive.
    s8*   density;
    // procedural foliage instances for this chunk, T_FOLIAGE_MAX_PER_CHUNK, TLSF-owned, NULL until it places one; rebuilt whenever a
    // foliage type's params change (see tFoliageType.paramsDirty in TerrainFoliage.c)
    FoliageEntity* foliageEntities;

    u32   lastTouchedFrame;
    // intrusive residency LRU (MarchingTerrain.c), T_CHUNK_LRU_NONE-terminated; lets
    // eviction pick the true least-recently-touched chunk without scanning the array
    u32   lruPrev, lruNext;
    u16   foliageCount;
    u16   failCount;
    // false until Foliage_Update has scheduled at least one job for this chunk (zero
    // placements is a valid outcome and still sets this - it means "decided", not "has
    // foliage"). Lets newly streamed-in chunks get an initial placement pass even on a
    // frame where no foliage type's params changed; MemsetZero on chunk reuse resets it.
    bool  foliageBuilt;
    bool  foliagePlaced; // the first placement is in the scene, grass waits for it
    u64   foliageDirtyGroups; // changed foliage groups this chunk still has to rebuild
    u8    pendingFrames;
    // terrain collider owned directly by this chunk (no shared slot pool/cap anymore).
    // physicsBody is a stored b3BodyId (b3StoreBodyId/b3LoadBodyId), 0 = none.
    TerrainGrassChunk grass;
    bool  grassStale; // live mesh changed, blades need placing again
    u64   physicsBody;
    struct b3MeshData* physicsMesh;
    ChunkBuildState  buildState;
    PendingMeshState pendingState;
    bool  physicsDirty;
    bool  buried; // all of it well under the ground line, only cave and dig walls are in it
} tChunk;

// resident chunk accessors for TerrainFoliage.c (MarchingTerrain.c owns the array;
// indices are NOT stable across evictions, callers must re-resolve by position after
// yielding a frame - tFindChunkByMin is the stable lookup)
tChunk* tGetChunkByIndex(u32 index);
tChunk* tFindChunkByMin(int3 min);
JobSystem* tGetTerrainJobSystem(void);
// bit i set means chunks[i] is resident. T_CHUNK_BITSET_WORDS words, index space matches
// tGetChunkByIndex exactly (tAllocChunkSlot hands out the chunk's storage slot from this
// same bitset). Lets callers walk residents by scanning set bits instead of trusting
// chunkCount to stay a dense [0, count) prefix.
const u64* tGetOccupiedChunksBitset(void);
bool tChunkIsDirty(const tChunk* chunk); // its mesh is out of date and waits for a build
u64* tFoliageQueue(void);                 // T_CHUNK_BITSET_WORDS, chunk indices Foliage_Update has to look at
void tQueueFoliage(const tChunk* chunk);

// called by MarchingTerrain.c before a chunk slot is wiped/reused (eviction, cache
// clear, shutdown): frees the chunk's render entities, colliders and instance array
void Foliage_DestroyChunkFoliage(tChunk* chunk);
// per-frame: integrates the finished batch of worker jobs and schedules the next one for stale
// resident chunks. never waits, foliage shows up a few frames after its chunk. called once from tUpdate
void Foliage_Update(void);
// around a terrain edit: standing objects and their colliders move with the ground
void Foliage_SnapBegin(float3 center, f32 radius);
void Foliage_SnapEnd(void);
// false while the types are still streaming in, grass does not wait for foliage then
bool Foliage_IsReady(void);
// footprints of the foliage standing on or reaching into a chunk, for its grass job. main thread only
u32  Foliage_GatherGrassClears(int3 chunkMin, GrassClear* out, u32 capacity);
// placement noises over an axis*axis grid of world meters starting at (chunkX, chunkZ),
// indexed [x * axis + z]. axis must be a multiple of 4, outputs SIMD aligned. thread safe
void Foliage_GetExistance(s32 chunkX, s32 chunkZ, s32 axis, f32 frequency, u32 seed, f32* cx);
void Foliage_GetRarityGate(s32 chunkX, s32 chunkZ, s32 axis, f32 rarity, f32* r, u32 seed);

// one in-flight chunk build on a JobSystem worker. the main thread fills the inputs,
// launches the job and reads the outputs after JobSystem_IsJobDone; exactly one job
// ever touches a chunk, so no locks on chunk state are needed
typedef struct tBuildJob_
{
    // inputs, main thread
    u32          chunkIndex;
    int3         min;
    // per-slot scratch, initialized once (ranges in the TerrainVertNew/Second/Index2 heaps)
    tMeshData    scratchMesh;
    ArenaScratch scratchArena;
    // worker-local append state, valid only while the job runs (thread scratch arena)
    tVertex*     buildVertices;
    u32          buildVertexCount;
    u16*         buildIndices;    // chunk-relative, values always < T_MARCHING_VERTEX_CAP
    u32          buildIndexCount;
    u16*         lodIndices;      // arena, indexes buildVertices, count 0 when the chunk stays lod 0
    u32          lodIndexCount;
    // output, worker; mesh ranges are zero when empty or failed
    tMeshHandle  mesh;
    JobHandle    handle;
    bool         failed;
    bool         busy;
} tBuildJob;

typedef f32 (*tNoise2DFn)(f32 x, f32 z, void* userData);
typedef f32 (*tNoise3DFn)(f32 x, f32 y, f32 z, void* userData);

typedef struct tDensityGenerator_
{
    tNoise2DFn heightMapNoise;
    void*      heightMapUserData;
    tNoise3DFn noise3D;
    void*      noise3DUserData;
    f32        heightMapStrength;
    f32        noise3DStrength;
} tDensityGenerator;

extern const char* const tAlbedoPaths[T_LAYER_COUNT];
extern const char* const tNormalPaths[T_LAYER_COUNT];
extern const char* const tMetallicRoughnessPaths[T_LAYER_COUNT];
extern const char* const tHeightPaths[T_LAYER_COUNT]; // "" for a layer without one

// tChunkPositionKey packs the position into bits 3..63
void TerrainMap_Destroy(void); // TerrainMap.c

purefn u64 tChunkKey(int3 position)
{
	return ((u64)((u32)(position.x + 0x100000) & 0x1FFFFFu) << 40)
		| ((u64)((u32)(position.y + 0x8000)   & 0xFFFFu)   << 24)
		| ((u64)((u32)(position.z + 0x100000) & 0x1FFFFFu) << 3);
}

inline void tCoordsFromKey(u64 key, s32* x, s32* y, s32* z)
{
    *x = (s32)((key >> 40) & 0x1FFFFF) - 0x100000;
    *y = (s32)((key >> 24) & 0xFFFF) - 0x8000;
    *z = (s32)((key >> 3) & 0x1FFFFF) - 0x100000;
}

void TerrainInitMaterialTextures(void);

v128u VCALL tTerrainMaterial(Vec3W worldPos, Vec3W normal, v128f seaLevelNoise);
// the layers alone, of ground on the surface: no biomes, ore or underground
v128u VCALL tTerrainLayers(Vec3W worldPos, Vec3W normal, v128f seaLevelNoise);
v128f VCALL tTerrainSeaLevelNoise(v128f x, v128f z);
// true when the ground drawn at this surface point is rock. desert and mountain are the biome
// weights at the point (TD_BiomeV). pure and thread safe
bool tTerrainIsRock(float3 position, float3 normal, f32 desert, f32 mountain);

// procedural density field, pure and thread safe (TerrainDensity.c)
void TD_SampleChunk(s32 cx, s32 cy, s32 cz, s8* out /*19^3*/);
// world vertical band that can contain surface, chunks outside it are never created
void TD_GetYRange(f32* outMin, f32* outMax);

// analytic column surface height (heightfield term, before the 3D carve)
v128f TD_HeightV(v128f x, v128f z);
// TD_HeightV and the biome weights it was mixed with
v128f TD_GroundV(v128f x, v128f z, TDBiome* biome);
// 0..1 ore of the ground at four points that lie depth meters under the ground line. ores: RockOre, set where there is
v128f VCALL TD_OreV(v128f x, v128f y, v128f z, v128f depth, v128u* ores);
// meters the ground surface can be above or below TD_HeightV. false when the ground line does not bound it
bool  TD_SurfaceReach(f32* outReach);
// meters the temperate rock line is moved at x, z. pure and thread safe
v128f TD_RockLineV(v128f x, v128f z);
// biome weights at x, z. pure and thread safe
TDBiome TD_BiomeV(v128f x, v128f z);
// 0 where the green land grows oak, 1 where it grows ash
v128f TD_AshV(v128f x, v128f z);
// island falloff mask 0..1: 0 on the island proper, ramping to 1 out on the open sea
// plane (always 0 when island mode is off). lets grass stay on the island, off the beach.
v128f TD_IslandFadeV(v128f x, v128f z);
f32   TD_SampleDensity(const s8* density, float3 localPos);
// the highest floor of a chunk column at or below fromY (chunk local), under a ceiling too
bool  TD_ColumnFloor(const s8* density, f32 x, f32 z, f32 fromY, f32* outY);
bool  TD_ColumnSurface(const s8* density, f32 x, f32 z, f32* outY, float3* outNormal);
// 0..1 how much a surface point belongs to a cave: walls, ceiling and floor under the ground line. pure and thread safe
v128f TD_UndergroundV(v128f x, v128f y, v128f z);
f32   TD_Underground(f32 x, f32 y, f32 z);
// the highest cave floor of a column with room for a player over it, sculpt edits included
bool  TD_CaveFloor(f32 x, f32 z, float3* outFloor);
// signed field at a world point, sculpt edits included: > 0 air, < 0 solid, 0 = surface.
f32  TD_At(f32 x, f32 y, f32 z);
// highest ground at or below startY in the column at x, z, where the mesh of the field has it: bilinear over the 1m
// lattice, sculpt edits included, chunks need not be built. looks depth meters down, false when startY is buried
bool TD_GroundHeight(f32 x, f32 z, f32 startY, f32 depth, f32* outY);

struct TerrainGenParams_;
void TD_SetParams(const struct TerrainGenParams_* params);

bool tMeshDataInit(tMeshData* data);
void tMeshDataDestroy(tMeshData* data);
void tMeshDataClear(tMeshData* data);
bool tMeshDataPushVertex(tMeshData* data, tVertex vertex);
bool tMeshDataPushIndex(tMeshData* data, u32 index);
bool tMesherMesh(const tDensityGenerator* generator, const s8* density, tBuildJob* job);

// ---------------------------------------------------------------------------------
// sparse sculpt/paint edits (TerrainEdit.c): 16^3 grids of s8 density deltas and u8
// material indices on the world fixed voxel lattice, keyed by chunk coords.
// thread safe: workers overlay while the main thread sculpts, a mutex guards the map
// ---------------------------------------------------------------------------------

#define TERRAIN_EDIT_CELLS T_CHUNK_CELLS  // grid axis, == T_CHUNK_CELLS

void TerrainEdit_Init(void);
void TerrainEdit_Destroy(void);
void TerrainEdit_Clear(void);
u32  TerrainEdit_NumChunks(void);
// world meter bounds of every edit, false when there is none. main thread
bool TerrainEdit_GetBounds(int3* outMin, int3* outMax);

// adds the quantized density deltas of every edited region intersecting the chunk's
// 19^3 sample grid, and clamps. called from worker jobs inside SampleChunk
void TerrainEdit_OverlayChunk(s32 cx, s32 cy, s32 cz, s8* samples);

// packed paint value of a voxel: layerA | layerB<<4 | blendWeight<<8.
// 0 = untouched procedural default
u16 TerrainEdit_MaterialAt(s32 wx, s32 wy, s32 wz);
// 0..1 share of a paint in the ground at pos, the surface runs between the voxels
f32 TerrainEdit_PaintShare(float3 pos, u32 paint);

// sculpted sdf offset in meters a voxel, 0 when untouched
f32 TerrainEdit_DeltaAt(s32 wx, s32 wy, s32 wz);

// splits the containing voxel's paint into the two TerrainVertex.spare slots:
// indices A/B plus weights with wA + wB == 255 (index 0 = procedural)
void TerrainEdit_MaterialWeights(float3 pos, u8 outIndex[2], u8 outWeight[2]);

// brush writes from the main thread, both return the touched world AABB so the
// caller can remesh intersecting chunks. strength in sdf meters per apply
void TerrainEdit_Flatten(float3 center, f32 radius, f32 height, f32 strength, f32 softness,
                         float3* outMin, float3* outMax);
void TerrainEdit_Smooth(float3 center, f32 radius, f32 strength, float3* outMin, float3* outMax);
void TerrainEdit_Unpaint(float3 center, f32 radius, u32 paintA, u32 paintB, float3* outMin, float3* outMax);
void TerrainEdit_SculptSphere(float3 center, f32 radius, f32 strength, f32 softness,
                              float3* outMin, float3* outMax);
// strength is blend weight units (0..255) pushed into the voxels per apply
void TerrainEdit_PaintSphere(float3 center, f32 radius, u8 material, f32 strength, f32 softness,
                             float3* outMin, float3* outMax);

// persistence: binary .chunks files store one record per edited region, each with
// 16^3 s8 density deltas and 16^3 u16 packed material values.
bool TerrainEdit_SaveChunks(const char* path);
bool TerrainEdit_LoadChunks(const char* path);
// the same file image in memory (Terrain_SerializeEdits)
u64  TerrainEdit_SerializeBound(void);
u64  TerrainEdit_Serialize(void* dst, u64 capacity);
bool TerrainEdit_Deserialize(const void* data, u64 size);

// density-driven grass helpers. Transvoxel owns the state and chunk lifetime;
// this file owns only placement, GPU upload, draw submission, and shader binding.
u32  Terrain_BuildChunkGrass(int3 chunkMin, const s8* density, const GrassClear* foliage, u32 numFoliage,
                             GrassInstance* out, float3* outMin, float3* outMax);
bool TerrainGrass_Init(TerrainGrassState* tf);
// the grass draw with the caller's blade, chunk origin and indirect buffers (world map tiles)
void TerrainGrass_DrawBuffers(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, SDL_GPUBuffer* blades,
                              SDL_GPUBuffer* chunks, SDL_GPUBuffer* draws, u32 drawCount);
void TerrainGrass_BeginFrame(TerrainGrassState* tf, const FrustumPlanes* frustum);
bool TerrainGrass_UploadChunk(TerrainGrassState* tf, TerrainGrassChunk* chunk, const GrassInstance* src);
void TerrainGrass_FreeChunk(TerrainGrassState* tf, TerrainGrassChunk* chunk);
void TerrainGrass_AppendDraw(TerrainGrassState* tf, const TerrainGrassChunk* chunk);
void TerrainGrass_EndFrame(TerrainGrassState* tf);
void TerrainGrass_Clear(TerrainGrassState* tf);
void TerrainGrass_Destroy(TerrainGrassState* tf);
// most marching terrain chunks resident at once since startup, of T_MAX_CHUNKS
u32  tPeakChunkCount(void);

#endif // TERRAIN_INTERNAL_H
