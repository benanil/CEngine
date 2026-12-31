#ifndef TERRAIN_H
#define TERRAIN_H

#include "Common.h"
#include "Camera.h"
#include "Raycast.h"
#include "Entity.h"
#include <SDL3/SDL_gpu.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define TERRAIN_FIXED_WORLD_MIN_SIZE     16u
#define TERRAIN_FIXED_WORLD_DEFAULT_SIZE 128u
#define TERRAIN_FIXED_WORLD_MAX_SIZE     512u

#define TERRAIN_MAX_LAYERS 13u

// streamed voxel terrain meshed with the Transvoxel algorithm (https://transvoxel.org/).
// chunks generate on worker threads from a procedural density field and render through
// a dedicated pipeline, independent from the scene render sets

// procedural generation settings, the .terrain file stores these instead of meshes.
// chunks regenerate from them plus the sparse sculpt/paint edits
typedef struct TerrainGenParams_
{
    u32  seed;           // offsets the noise domain, 0 keeps the legacy field
    f32  seaLevel;       // world y reference for the island mask
    f32  baseHeight;
    f32  landFreq;
    f32  carveAmplitude;
    f32  carveFreq;  // 3d term, gives overhangs
    bool island;         // fade terrain to a flat sea-level plane outside the island radius
    f32  islandRadius;
    f32  islandFalloff;
    bool fixedArea;      // freeze the chunk rings where they were created, no streaming
    f32  offsetX, offsetZ;
    f32  caveRadius;     // meters, half the width of the cave tunnels. 0: no caves, as in worlds from before them
} TerrainGenParams;

#define TERRAIN_CAVE_RADIUS 6.5f // of a new game's caves, a world keeps the radius it was made with

typedef struct TerrainStats_
{
    u32 liveChunks;     // chunks holding a mesh or known empty
    u32 emptyChunks;    // chunks with no surface crossing
    u32 queuedChunks;   // waiting for a worker
    u32 jobsInFlight;
    u32 drawnChunks;    // after frustum culling, last g-buffer pass
    u32 numVertices;    // resident in the terrain vertex heap
    u32 numIndices;
} TerrainStats;

// discrete procedural foliage (trees/rocks/props): one entity per placement, built by
// worker jobs and attached to the resident terrain chunks. TerrainFoliage.c owns this.
typedef struct tFoliageParams_
{
    f32 density;      // meters between placement grid samples, smaller = denser
    f32 rarity;       // 0..1, higher = sparser (noise gate threshold)
    f32 size;         // uniform scale multiplier, 1.0 = native mesh size
    f32 groupIndex;   // we can group trees, ferns that'll look better instead of uniformly scattering
    f32 frequency;    // default value is 1.0 cant be 0
    s32 enabled;
    s32 sizeVariance;   // +-30% random scale spread on top of size, when enabled
    f32 colliderEntity; // the all other entities will stick to this
    u32 colliderType;   // mesh, sphere, capsule
    f32 colliderRadius;
} FoliageParams;

// what a tool can do with a thing, see Harvest.c for the per target rules
typedef enum HarvestTarget_
{
    HarvestTarget_None,
    HarvestTarget_Rock,
    HarvestTarget_Wood,
    HarvestTarget_Terrain,
    HarvestTarget_Pickup, // taken by hand, tools pass it by (Pickups.c)
    HarvestTarget_Deadwood, // a fallen log or driftwood, an axe breaks it into logs
    HarvestTarget_Cactus,   // any tool bursts it into pieces
    HarvestTarget_Bush,     // no collider. berries are taken by hand and grow again, any tool breaks the bush
    HarvestTarget_Count
} HarvestTarget;

// what a rock is made of. chosen from the rock's key and the biome it stands in, every machine finds the same
typedef enum RockOre_
{
    RockOre_None, // plain stone
    RockOre_Coal,
    RockOre_Copper,
    RockOre_Tin,
    RockOre_Iron,
    RockOre_Count
} RockOre;

// ore is in veins everywhere under the ground. deposits are richer columns of one ore, at most one in every square of TERRAIN_MINE_CELL meters. a pure function of the seed
// and thread safe: the terrain mesher paints them, the foliage puts rocks of their ore over them, the game gives ore to
// who digs. iron deposits are in the mountains only
#define TERRAIN_MINE_CELL   96.0f
#define TERRAIN_MINE_RADIUS 14.0f // the largest, a deposit lies inside its square
#define TERRAIN_MINE_ROCKS  5u    // standing over every deposit
typedef struct TerrainMine_ { f32 x, z, radius; u32 ore; } TerrainMine; // ore: RockOre
bool Terrain_MineOfCell(s32 cellX, s32 cellZ, TerrainMine* out); // false: the square has none
// 0..1 how much ore the ground has at four points, from their depth below the generated surface (digs do not count).
// ores: what it is, set where there is ore, RockOre_None elsewhere
v128f VCALL Terrain_OreAt(v128f x, v128f y, v128f z, v128u* ores);

// snapshot of one placed foliage object, invalid after the next foliage change
#define DEBRIS_INVALID_SET (~0u) // FoliageInstance.debrisSet of a type that cannot shatter

typedef struct FoliageInstance_
{
    Entity entity;
    u32    key;       // stable across chunk rebuilds, derived from the placement
    u32    target;    // HarvestTarget
    u32    debrisSet; // DEBRIS_INVALID_SET when the type cannot shatter
    u32    bundleIdx; // foliage scene bundle of the object
    u32    typeIndex; // foliage type
    int3   chunkMin;  // owning chunk, its array index is not stable
    u32    sparseIdx;
    u32    berry;     // FoliageBerry, what grows on a berry bush
    u32    ore;       // RockOre of a rock
} FoliageInstance;

// a berry bush is picked with FoliagePickup_Berry, this tells the two kinds apart
typedef enum FoliageBerry_
{
    FoliageBerry_None,
    FoliageBerry_Red,
    FoliageBerry_Blue
} FoliageBerry;

// what a foliage object gives when picked by hand
typedef enum FoliagePickup_
{
    FoliagePickup_None,
    FoliagePickup_Stone,
    FoliagePickup_Stick,
    FoliagePickup_Branch,
    FoliagePickup_Plant,
    FoliagePickup_Berry,
    FoliagePickup_Bush, // nothing to take by hand: a bush without berries, or one that was picked
    FoliagePickup_Driftwood, // an axe breaks it too
    FoliagePickup_Carrot,    // wild vegetables of the green land
    FoliagePickup_Potato,
    FoliagePickup_Beet,
    FoliagePickup_Pumpkin
} FoliagePickup;

typedef struct FoliagePickable_
{
    FoliageInstance instance; // for Foliage_RemoveInstance
    float3 position;
    u32    pickup;            // FoliagePickup
    f32    radius;            // of a bush, from its position on the ground
} FoliagePickable;

// a tree variant split for the axe (TreeCutInfo has the details): the bundle of the stump, the wedge pieces around
// the cut and the rest of the tree, and the log bundle. lengths are at scale 1
typedef struct FoliageTreeCut_
{
    u32    treeBundle;
    u32    logBundle;
    f32    bandLow, bandHigh;
    float3 axis;
    float3 pivot;
    f32    radius;
    f32    baseRadius; // of the whole tree collider, wider than radius at the cut because the trunk tapers
    f32    topRadius;
    f32    trunkLength;
    f32    upperHeight;
    u32    numStumpParts;
    u32    numPieceParts;
    u32    numUpperParts;
} FoliageTreeCut;

typedef struct TerrainLayerDesc_
{
    bool enabled;
    char albedo[256];
    char normal[256];
    char metallicRoughness[256];
    char height[256]; // displacement map, packed into the alpha of the AO / rough / metal array
} TerrainLayerDesc;

// authoring metadata persisted in the .terrain file alongside the gen params. the
// runtime does not consume the paint layers or grass yet (the terrain textures are
// still the hardcoded set loaded in Terrain.c), but the editor edits these and
// Terrain_SaveWorld/Terrain_LoadWorld round-trip them so nothing is lost on reload.
typedef struct TerrainAuthoring_
{
    TerrainLayerDesc layers[TERRAIN_MAX_LAYERS];
} TerrainAuthoring;

// after the layer paths of Terrain_GetAuthoring changed: compresses them in the background and loads them when
// done. false when there is nothing to do or a bake is running
bool Terrain_ApplyLayers(void);
bool Terrain_LayersBaking(void);
void Terrain_UpdateLayers(void); // tUpdate calls it

// mutable authoring settings owned by the terrain; the editor UI binds directly to
// this and Terrain_SaveWorld/LoadWorld are the single owners of its serialization
TerrainAuthoring* Terrain_GetAuthoring(void);

TerrainGenParams Terrain_DefaultGenParams(void);
// rebuilds the whole terrain with new generation settings: all chunks evict and
// regenerate. in flight worker jobs are discarded safely. cheap params reads
// happen on workers, only call this from the main thread
void Terrain_ApplyGenParams(const TerrainGenParams* params);
const TerrainGenParams* Terrain_GetGenParams(void);
// height of the generated surface at x, z from the noise field alone: no sculpt edits and no overhangs, but the same for
// a seed whether the chunks are resident or not. world generation that must repeat (creature placement) uses it
f32 Terrain_FieldHeight(f32 x, f32 z);

// how much of each biome is at world x, z, the four add up to 1. a pure function of the seed and thread safe.
// the temperate green land is green (oak groves) + ash (ash groves)
typedef struct TerrainBiome_ { f32 green, desert, mountain, ash; } TerrainBiome;
TerrainBiome Terrain_BiomeAt(f32 x, f32 z);

// editor entry points: create applies the params and enables drawing/streaming,
// delete disables and frees every resident chunk
void Terrain_CreateWorld(const TerrainGenParams* params);
void Terrain_DeleteWorld(void);

// editor brush. the cursor whitens the surface around the hit point while active.
// sculpt adds/removes density (strength in meters, sign raises/lowers), paint stamps
// a texture layer index. both queue remeshes for the affected chunks; edits persist
// into the terrain's sibling .chunks file
void Terrain_SetBrushCursor(float3 position, f32 radius, bool active);
void Terrain_SculptSphere(float3 center, f32 radius, f32 strength, f32 softness);
// a sculpt downwards by depth meters that sinks over a fraction of a second (the first part applies at once).
// foliage and grass follow the ground
// rounds off creases and stairs in the sphere, strength 0..1. Terrain_Dig does it on its own
void Terrain_Smooth(float3 center, f32 radius, f32 strength);
// takes Terrain_MarkSoil, Terrain_MarkTilled and Terrain_ClearGrassPatch back: grass grows there again
void Terrain_RestoreGround(float3 center, f32 radius);
void Terrain_RemoveGrassPatches(float3 center, f32 radius);
void Terrain_Dig(float3 center, f32 radius, f32 depth, f32 softness);
void Terrain_UpdateDigs(void); // tUpdate calls it
// opens the ground in a ball at once, however deep it is. the bedrock stays
void Terrain_Blast(float3 center, f32 radius);
// a place to stand in the nearest cave at most distance meters away sideways, feet on its floor. false: there is none
bool Terrain_FindCave(float3 from, f32 distance, float3* outFloor);
// levels the ground inside radius toward the world height, strength 0..1 of the gap per call
void Terrain_Flatten(float3 center, f32 radius, f32 height, f32 strength, f32 softness);
// paint accumulates pressure into the voxels' two-slot blend weight, strength is
// weight units (0..255) per apply, call every frame while the brush drags
void Terrain_PaintSphere(float3 center, f32 radius, u32 layer, f32 strength, f32 softness);

// worked ground: writes dirt into the painted material of the voxels, so it is saved with the edits and has no limit of
// its own. the meshes do not read the paint, nothing looks different and nothing is built again
void Terrain_MarkSoil(float3 center, f32 radius);
// hoed ground: its own layer over every biome, soil as dug ground is
void Terrain_MarkTilled(float3 center, f32 radius);
bool Terrain_IsSoil(float3 position); // on the ground

// edited-region persistence for .chunks files. Save/Load store one binary record per
// sculpted/painted 16m region; apply gen params afterwards so chunks remesh with edits.
u32  Terrain_NumEditedRegions(void);
bool Terrain_SaveEditChunks(const char* path);
// the .chunks file image in memory, for save games. sculpt deltas are 8 bit in the image (a chunk
// scale of 1 is exact, 2 is off by at most one field step, 4 / 127 = 0.0315 m), the grid in memory keeps 16 bit.
// bound: most Terrain_SerializeEdits can write now. serialize returns the size, 0 on failure.
// deserialize replaces every edit, call Terrain_ApplyGenParams afterwards so the chunks remesh
u64  Terrain_EditsBound(void);
u64  Terrain_SerializeEdits(void* dst, u64 capacity);
bool Terrain_DeserializeEdits(const void* data, u64 size);
// forgets every sculpt and paint edit (a new world), the chunks remesh with the next Terrain_ApplyGenParams
void Terrain_ClearEdits(void);
bool Terrain_LoadEditChunks(const char* path);
bool Terrain_SaveWorld(const char* path);
void Terrain_LoadWorld(const char* path);

void Foliage_Init();
void Foliage_Destroy();
// regenerates the procedural tree meshes from the saved .tree files and places foliage again
void Foliage_ReloadTrees(void);
void Foliage_SetSeed(u32 seed);
Scene* GetFoliageScene();

// the scene foliage entities render into (separate from g_ActiveScene, drawn by an
// explicit extra pass in RenderDepth/RenderSceneForward). NULL only before Foliage_Init
struct Scene_* Foliage_GetScene(void);

u32 Foliage_NumTypes(void);
// one folliage type per mesh discovered under Assets/Foliage. index is stable for the
// process lifetime (load order), used by the editor to bind per-type UI and params
// display label for the editor: file name without directory/extension
const char* Foliage_TypeName(u32 index);
bool Foliage_GetParams(u32 index, FoliageParams* out);
// bumps the type's generation: every resident chunk rebuilds its foliage set (not its
// terrain mesh) over the next few frames, throttled the same way chunk streaming is
void Foliage_SetParams(u32 index, const FoliageParams* params);
// randomizes density and rarity for every type while preserving all other settings
void Foliage_RandomizeParams(void);
s32  Foliage_BaseTypeOfGroup(s32 group);
void Foliage_ClearEntities();
// sparseIdx: root sparse id inside the foliage surface set
bool Foliage_FindInstance(u32 sparseIdx, FoliageInstance* out);
// rewrites the rendered position and scale, the collider is not moved. false when the object is gone
bool Foliage_SetInstanceTransform(const FoliageInstance* instance, v128f position, v128f scale);
// removes the object and keeps it gone for the rest of the session
void Foliage_RemoveInstance(const FoliageInstance* instance);
// removes the object with this key (another player harvested it). true when it was loaded, position: where it stood
bool Foliage_BreakKey(u32 key, float3* position);
bool Foliage_IsBroken(u32 key);
// the loaded object with this key, false when its chunk is not loaded or it is gone
bool Foliage_FindKey(u32 key, FoliageInstance* out);
// what the rock with this key that stands at world x, z is made of (RockOre), RockOre_Count when no rock there has the
// key. works for chunks that are not loaded and for broken rocks, a host checks clients with it. main thread only
u32  Foliage_RockOreAt(u32 key, f32 x, f32 z);
// keys of the removed objects, for save games. keys depend on the seed. Foliage_SetBroken replaces the list and
// the objects come back when a chunk builds its foliage again (Terrain_ApplyGenParams does for every chunk)
u32  Foliage_GetBroken(u32* out, u32 capacity);
void Foliage_SetBroken(const u32* keys, u32 count);
// hand pickable objects whose origin is within radius of center, returns how many were written
u32 Foliage_GatherPickups(float3 center, f32 radius, FoliagePickable* out, u32 capacity);
// berries of a bush: picked ones are not drawn and Foliage_GatherPickups gives the bush as FoliagePickup_Bush. the game
// decides when they are back. keys as for the broken objects
#define FOLIAGE_MAX_PICKED 1024u
void Foliage_SetPicked(u32 key, bool picked);
bool Foliage_IsPicked(u32 key);
void Foliage_ClearPicked(void);

// what a player can plant. grown plants stand in the world like the generated ones: they are cut, picked and broken alike
typedef enum FoliagePlant_
{
    FoliagePlant_BushRed, FoliagePlant_BushBlue,
    FoliagePlant_Oak, FoliagePlant_Ash, FoliagePlant_Spruce,
    FoliagePlant_Count
} FoliagePlant;
typedef struct FoliagePlanted_
{
    float3 position; // on the ground
    f32    yaw;
    u32    key;      // not 0, a broken key stays gone
    u32    plant;    // FoliagePlant
} FoliagePlanted;
#define FOLIAGE_MAX_PLANTED 256u
// replaces the list, only the chunks where something came or went place their foliage again
void Foliage_SetPlanted(const FoliagePlanted* list, u32 count);
// foliage scene bundle of a plant for Scene_Spawn, the key picks the look. INVALID_BUNDLE until loaded
u32  Foliage_PlantBundle(u32 plant, u32 key);
// hides or shows the berries of a bush spawned from Foliage_PlantBundle
void Foliage_ShowBerries(u32 firstSparse, u32 count, u32 plant, u32 key, bool show);
// foliage scene bundle of a small item model (ItemProp in AssetManager.h) for Scene_Spawn, INVALID_BUNDLE until loaded
u32 Foliage_ItemBundle(u32 prop);
// meshes for chopping a tree. the first request of a tree type starts building them on a worker thread and returns
// false until they are in the scene. false for objects without a trunk
bool Foliage_GetTreeCut(const FoliageInstance* instance, FoliageTreeCut* out);
// puts finished tree cut meshes into the foliage scene, once per frame on the main thread
void Foliage_UpdateTreeCuts(void);
     
// .mat materials of a type's mesh, saved with Foliage_Save
#define FOLIAGE_MATERIALS 4u
u32  Foliage_NumMaterials(u32 type);
const char* Foliage_MaterialPath(u32 type, u32 local); // "": the mesh's own
void Foliage_SetMaterial(u32 type, u32 local, const char* path); // NULL: back to the mesh's own
u32  Foliage_MaterialSlot(u32 type, u32 local); // in the foliage scene, UINT32_MAX when there is none
// the type and material index behind a material slot of the foliage scene
bool Foliage_FindMaterialSlot(u32 slot, u32* type, u32* local);
void Foliage_RefreshMaterial(const char* path); // the .mat file changed, NULL: all of them

void Foliage_Save(const char* path);
void Foliage_Load(const char* path);

void tUpdate(void);
void tInvalidateAll(void);
void tInvalidateRegion(float3 mn, float3 mx);
// places the grass of the chunks in the box again, without touching their meshes
void tInvalidateGrass(float3 mn, float3 mx);
void tSetBrushCursor(float3 position, f32 radius, bool active);

void tInit(void);     // after RendererInit + InitBuffers, gpu device must exist
void tDestroy(void);
bool tMarchingInit();
void tMarchingDestroy();

void tSetEnabled(bool enabled);
bool tGetEnabled(void);

// re-creates every live terrain chunk collider on the next terrain update. call after
// anything that destroys the scene's terrain physics bodies wholesale (the async
// static-collider rebuild on scene load does), otherwise the wiped colliders stay gone.
// safe from any thread
void tInvalidatePhysics(void);
// builds the colliders within 24 m of the point right away (the next two terrain updates), not 2 a frame. call every
// frame while something waits for the ground to be solid
void tPrioritizePhysics(float3 position);

// sphere-traces the analytic density field (noise + sculpt edits) instead of the
// meshes: works at any distance, approximate within ~half a coarse cell of the
// rendered surface. entityID is INVALID_ENTITY and scene is NULL
s32 tRaycastField(float3 origin, float3 dir, f32 maxDist, SceneHit* hit);

// topmost ground at or below startY in the column at (x, z), read from the resident chunks' cached
// density (TD_ColumnSurface) instead of marching the field: a few hash lookups. false when no
// resident chunk in the searched range holds a surface there (not streamed in, or open sea)
bool tColumnHeight(f32 x, f32 z, f32 startY, f32* outY);
TerrainStats tGetStats(void);
// 0..1: the chunks within radius of the camera that are built and show their last edit, for a loading screen
f32 tLoadProgress(f32 radius);

// grass multidraw for the port terrain path, called inside the forward pass right
// after the port terrain surface; no-op until the grass system is initialized
void tRenderGrass(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass);
// its own pass, after the forward one: adds the blades to the single sampled depth that fog and dof read
void tRenderGrassDepth(SDL_GPUCommandBuffer* cmd, const SDL_GPUColorTargetInfo* color, const SDL_GPUDepthStencilTargetInfo* depth);

// bare ground: grass is left out inside these areas, whenever a chunk makes its blades. soft: width in meters of
// the band outside the edge where the blades thin out, 0 is a hard edge.
// a box of half sizes halfX, halfZ turned by yaw (radians) about y. returns a handle for Terrain_RestoreGrass, 0 when
// all of the 768 slots are used. the blades come back where it is restored
u32  Terrain_ClearGrass(float3 center, f32 halfX, f32 halfZ, f32 yaw, f32 soft);
void Terrain_RestoreGrass(u32 handle);
// a disc for the places that were dug or levelled, the newest 128 count, older ones grow over
void Terrain_ClearGrassPatch(float3 center, f32 radius, f32 soft);
// every area is gone, call when the world or the buildings are
void Terrain_RestoreAllGrass(void);

// the discs of Terrain_ClearGrassPatch, oldest first, for save games. Terrain_SetGrassPatches replaces all of them
// (building areas are not part of it, buildings clear their own)
typedef struct TerrainGrassPatch_ { float3 center; f32 radius, soft; } TerrainGrassPatch;
#define TERRAIN_GRASS_MAX_PATCHES 128u
u32  Terrain_GetGrassPatches(TerrainGrassPatch* out, u32 capacity);
void Terrain_SetGrassPatches(const TerrainGrassPatch* patches, u32 count);

// world map tiles (TerrainMap.c): TERRAIN_MAP_CHUNKS^2 chunk columns seen from above, RGBA8, +x right, +z down,
// alpha 0 where there is no ground. tile x, z covers [x, x + 1] * TERRAIN_MAP_METERS
#define TERRAIN_MAP_CHUNKS 4
#define TERRAIN_MAP_METERS 64.0f
#define TERRAIN_MAP_PIXELS 128u
typedef enum TerrainMapResult_
{
    TerrainMapResult_None, TerrainMapResult_Pending, TerrainMapResult_Ready
} TerrainMapResult;

// 0 while the tile's chunks are not all built (or are too far), else a value that changes when a mesh changes
u32  Terrain_MapSignature(s32 tileX, s32 tileZ);
// asks the renderer for a tile (the real scene through an orthographic camera, drawn in the next Render), one at a
// time. false when busy or not ready
bool Terrain_MapCapture(s32 tileX, s32 tileZ);
// Ready once: rgba receives TERRAIN_MAP_PIXELS^2 pixels, alpha is the height of the highest thing under the pixel:
// TERRAIN_MAP_HEIGHT_MIN + (alpha - 1) * TERRAIN_MAP_HEIGHT_STEP, 0 where there is nothing
TerrainMapResult Terrain_MapCaptureResult(u32* rgba);

#define TERRAIN_MAP_HEIGHT_MIN  (-16.0f)
#define TERRAIN_MAP_HEIGHT_STEP 0.75f
#define TERRAIN_MAP_LOOKUP      128u // tiles per side of the lookup texture of a view

// the map as shown (Shaders/TerrainMap.hlsl): hillshade and shadows from the heights, fog clouds where no tile is.
// atlas: tiles of TERRAIN_MAP_PIXELS, atlasTiles a side, alpha is the height. lookup: one RGBA8 texel a tile from
// lookupX, lookupZ, r + g * 256 the slot in the atlas, a 255 where the tile exists
typedef struct TerrainMapView_
{
    SDL_GPUTexture* atlas;
    SDL_GPUTexture* lookup;
    u32 atlasTiles, tilePixels; // tiles a side, pixels a side of one
    s32 lookupX, lookupZ;
    f32 centerX, centerZ; // world position in the middle of the target
    f32 metersPerPixel;
    f32 time;             // seconds, the clouds drift
    u32 width, height;    // of the target
} TerrainMapView;

// draws the view into an RGBA8 color target, in its own command buffer
void Terrain_MapCompose(const TerrainMapView* view, SDL_GPUTexture* target);

#define TERRAIN_GRASS_MAX_DISTANCE 200.0f // more needs more grass slots

// terrain view distance (RenderSettings.terrainDrawDistance) in meters. residency grows with its square, so the max is
// what the fixed budgets hold: T_MAX_CHUNKS, T_MAX_VERTICES and MAX_TERRAIN_CHUNK_DRAWS
#define TERRAIN_DRAW_DISTANCE_MIN 100.0f
#if defined(IS_MOBILE)
#define TERRAIN_DRAW_DISTANCE_MAX     220.0f
#define TERRAIN_DRAW_DISTANCE_DEFAULT 150.0f
#elif defined(IS_WEB)
#define TERRAIN_DRAW_DISTANCE_MAX     300.0f
#define TERRAIN_DRAW_DISTANCE_DEFAULT 250.0f
#else
#define TERRAIN_DRAW_DISTANCE_MAX     2000.0f // past the Ultra preset's 1200 only by setting it
#define TERRAIN_DRAW_DISTANCE_DEFAULT 800.0f
#endif
#define TERRAIN_GRASS_MAX_PUSHERS  8u

// spheres that bend the grass away this frame: xyz world position, w radius
void tSetGrassPushers(const v128f* pushers, u32 count);
void TerrainGrass_ReloadShaders(void); // creates the grass pipelines again after a shader hot reload
bool tGetMaterialTextures(SDL_GPUTexture** albedo, SDL_GPUTexture** normal, SDL_GPUTexture** arm);

#if defined(__cplusplus)
}
#endif

#endif // TERRAIN_H
