#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/RenderSet.h"
#include "Include/FileSystem.h"
#include "Include/CTex.h"
#include "Include/Platform.h"
#include "Include/Graphics.h"
#include "Include/JobSystem.h"
#include "Include/Rendering.h"
#include "Include/ParallelFor.h"
#include "Include/TextureSystem.h"
#include "Include/Memory.h"
#include "Include/Scene.h"
#include "Include/SceneBundleCache.h"
#include "Include/Terrain.h"
#include "Include/Material.h"
#include "Include/Random.h"
#include "Include/Algorithm.h"
#include "Include/Script.h"
#include "Source/Terrain/TerrainInternal.h"
#include "Include/Profiler.h"

#include "Math/Noise.h"
#include "Math/Noise8.h"
#include "Math/Color.h"
#include "Math/Quaternion.h"
#include "Math/Bitpack.h"


#include <box3d/box3d.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_timer.h>

// discrete procedural foliage: one entity per placement, placed by worker jobs and
// attached to the chunk that owns it. renders through gFoliage.scene's own render sets
// (not merged into the game scene); colliders attach to the global physics world instead.

#define T_MAX_FOLIAGE_SCENE     64u
#define T_FOLIAGE_MAX_PATH      512
#define T_FOLIAGE_NAME_LEN      64
#define T_MAX_FOLIAGE_GROUPS    64 // WARNING used with bitset if you go above 64 be aware
#define T_FOLIAGE_GROUND_SNAP_OFFSET 0.1f
#define T_ROCK_VARIANTS 4u
#define T_ROCK_PIECES   8u
#define T_ROCK_MODELS   (T_ROCK_VARIANTS + RockOre_Count - RockOre_Copper) // the metal ores have a model each
#define T_TREE_SPECIES  4u // procedural plants: three trees and a bush
#define T_TREE_VARIANTS 3u // seeds of one species, they share a foliage group
#define T_BROKEN_CAPACITY 16384u // power of two, open addressing, 0 is empty
#define T_ROCK_HULL_VERTS 40 // box3d stops at 128 edges, 48 verts went over it
#define T_FOLIAGE_BATCH 32u // chunks per batch, bounds the main thread integration cost of a frame

#define T_MIN_DENSITY 0.25f
#define T_NOISE_AXIS_MAX (int)(T_CHUNK_CELLS * (1.0f / T_MIN_DENSITY)) 

// where a type grows, bits. zeroed types are green: everywhere but the desert
enum FoliageBiome_
{
    FoliageBiome_Oak      = 1, // groves of the green land growing oak
    FoliageBiome_Ash      = 2,
    FoliageBiome_Mountain = 4,
    FoliageBiome_Desert   = 8,
    FoliageBiome_Green    = FoliageBiome_Oak | FoliageBiome_Ash | FoliageBiome_Mountain,
    FoliageBiome_Any      = FoliageBiome_Green | FoliageBiome_Desert
};

typedef struct tFoliageType_
{
    char  path[T_FOLIAGE_MAX_PATH];
    char  name[T_FOLIAGE_NAME_LEN]; // display label: file name, no directory/extension
    u32   bundleSlot; // foliage scene slot: Scene_* calls, debris
    u32   renderIdx;  // surfaceSet bundle index: RenderSet calls (CountNumEntities, AddBundleAsScene)
    u32   numEntities;   // num nodes, CountNumEntities
    f32   localBaseY;    // lowest local-space point across all primitive groups
    f32   normalAlign;   // terrain-normal tilt amount; slender meshes stay mostly upright
    b3HullData* hull;    // native-scale convex hull, built lazily on first collider request
    FoliageParams params;
    u32   harvestTarget; // HarvestTarget
    u32   debrisSet;
    u32   pickup;        // FoliagePickup
    u32   berry;         // FoliageBerry
    u32   ore;           // RockOre
    u8    biome;         // FoliageBiome bits, 0 = green
    f32   keep;          // share of its places that get it, 0: all
    bool  placableOnRock; // may stand on rock ground, everything else stays off it
    // ground this type keeps free of grass, local units before the instance scale
    f32   clearHalfX, clearHalfZ, clearCenterX, clearCenterZ;
    u8    clearShape;    // as GrassClear.shape, 0 lets grass through
    char material[FOLIAGE_MATERIALS][MATERIAL_PATH_SIZE]; // .mat files over the mesh's own, "" for none
} FoliageType;


typedef struct tFoliagePlacement_
{
    u64 localPos;    // Pack16x4Fixed chunk-relative position
    u64 rotation;    // packed final terrain-aligned rotation
    f32 scale;       // final uniform scale (size * variance), pre-multiplied on the worker
    u32 typeIndex;
    u32 key;         // identifies the object across rebuilds, never depends on the ground height
} tFoliagePlacement;

typedef struct tFoliageJob_
{
    int3        chunkMin;
    s8          density[T_SAMPLES_TOTAL]; // copy, the chunk may be evicted while the job runs
    u64         changedGroups;
    JobHandle   handle;
    // true for a chunk that has never had foliage decided (see tChunk.foliageBuilt): place
    // every currently-enabled type for it, not just the ones flagged paramsDirty this round.
    bool        placeAllEnabled;
    u32         count;
    tFoliagePlacement placements[T_FOLIAGE_MAX_PER_CHUNK];
} tFoliageJob;

// A resolved placement awaiting batching into AddBundleAsScene.
// Transform is computed once per placement; physicsBody attaches only to render group 0.
typedef struct tFoliageBatchItem_
{
    tChunk* chunk;
    v128f   position;
    u64     rotation;
    u64     scale;
} tFoliageBatchItem;

#define T_TREE_CUT_BUNDLES  2u                  // the split tree and the log
#define T_TREE_CUT_ARENA    (96ull * 1024 * 1024)  // generator scratch of one cut
#define T_TREE_CUT_SCRATCH  (32ull * 1024 * 1024)  // mesh bake scratch

enum TreeCutState_ { T_CUT_NONE, T_CUT_READY, T_CUT_FAILED, T_CUT_PENDING };

typedef struct TreeCutJob_
{
    TreeDesc         desc;
    TreeCutBundles   cut;
    SceneBundleStage stages[T_TREE_CUT_BUNDLES];
    bool             staged[T_TREE_CUT_BUNDLES];
    SDL_AtomicInt    done;
    bool             ok;
    char             name[32];
} TreeCutJob;

typedef struct tFoliageState_
{
    Scene scene;
    u32   numTypes;
    PCG   pcg;
    u32   seed;
    u64   changedGroups;
    u32   numBroken;
    u32   broken[T_BROKEN_CAPACITY]; // keys of harvested objects, session only
    u32   numPicked;
    u32   picked[FOLIAGE_MAX_PICKED]; // keys of bushes without their berries
    u32   numPlanted;
    FoliagePlanted planted[FOLIAGE_MAX_PLANTED];

    FoliageType types[T_MAX_FOLIAGE_SCENE];
    u32          firstTreeType; // 0 when trees are not registered
    u32          firstRockType;
    u32          oreTypes[RockOre_Count]; // of the metal ores, 0 when there is none
    u32          itemBundles[ItemProp_Count];
    SceneBundle* treeBundles[T_TREE_SPECIES * T_TREE_VARIANTS];
    SceneBundle* retiredTreeBundles[T_TREE_SPECIES * T_TREE_VARIANTS]; // freed on the next reload
    TreeCutBundles cutBundles[T_TREE_SPECIES * T_TREE_VARIANTS];        // axe pieces, made on the first cut
    TreeCutBundles retiredCuts[T_TREE_SPECIES * T_TREE_VARIANTS];
    FoliageTreeCut cutInfo[T_TREE_SPECIES * T_TREE_VARIANTS];           // scene bundle ids of cutBundles
    u8             cutState[T_TREE_SPECIES * T_TREE_VARIANTS];          // TreeCutState
    TreeCutJob     cutJobs[T_TREE_SPECIES * T_TREE_VARIANTS];
    u32          numPending;        // jobs of the batch in flight, 0 when idle
    tFoliageJob  jobs[T_FOLIAGE_BATCH];
} tFoliageState;

static tFoliageState gFoliage = {0};

static void FinishTreeCutJob(u32 tree, bool discard);
static void WaitTreeCutJob(u32 tree);
static void PregenerateTreeCuts(void);
static const f32 densityNoiseScale = 1.0f / T_CHUNK_CELLS; 
static const f32 densityVary = 0.5f;
static const f32 rarityNoiseScale = 1.0f / (T_CHUNK_CELLS * 4.0f);
static const f32 rarityVary = 0.1f;

Scene* GetFoliageScene() {
    return &gFoliage.scene;
}

TerrainBiome Terrain_BiomeAt(f32 x, f32 z)
{
    TDBiome biome = TD_BiomeV(VecSet1(x), VecSet1(z));
    f32 desert = VecGetX(biome.desert), mountain = VecGetX(biome.mountain);
    f32 temperate = Maxf32(1.0f - desert - mountain, 0.0f);
    f32 ash = temperate * VecGetX(TD_AshV(VecSet1(x), VecSet1(z)));
    return (TerrainBiome){ temperate - ash, desert, mountain, ash };
}

static void VisitFile(const char* path, void* data)
{
    (void)data;
    int pathLen = StringLength(path);
    u8 isMesh = FileHasExtension(path, pathLen, ".fbx") || FileHasExtension(path, pathLen, ".gltf") ||
                FileHasExtension(path, pathLen, ".obj") || FileHasExtension(path, pathLen, ".glb");

    // a published game ships the .abm alone. the type keeps the .gltf path, saves refer to it and the loader reads the .abm
    char source[T_FOLIAGE_MAX_PATH];
    if (FileHasExtension(path, pathLen, ".abm") && pathLen + 2 < T_FOLIAGE_MAX_PATH)
    {
        static const char* const sources[4] = { "glb", "fbx", "obj", "gltf" }; // gltf last, it stays in source
        for (u32 i = 0u; i < 4u; i++)
        {
            MemCopy(source, path, pathLen + 1);
            pathLen = ChangeExtension(source, pathLen, sources[i]);
            if (FileExist(source)) return; // the source is visited itself
            pathLen = StringLength(path);
        }
        path = source;
        pathLen = StringLength(source);
        isMesh = 1u;
    }
    if (!isMesh) return;

    if (gFoliage.numTypes >= T_MAX_FOLIAGE_SCENE || pathLen <= 0 || pathLen >= T_FOLIAGE_MAX_PATH) {
        AX_WARN("foliage path invalid");
        return;
    }

    FoliageType* type = &gFoliage.types[gFoliage.numTypes++];
    MemSet(type, 0, sizeof(*type));
    NormalizePath(path, type->path, T_FOLIAGE_MAX_PATH);
    GetFileNameNoExt(type->path, type->name);
    type->bundleSlot = INVALID_BUNDLE;
    type->renderIdx  = INVALID_BUNDLE;
    type->debrisSet = DEBRIS_INVALID_SET;
    type->params = (FoliageParams){
        .density      = RepeatMinMaxF32(PCGNext(&gFoliage.pcg), 7.5f, 10.0),
        .rarity       = RepeatMinMaxF32(PCGNext(&gFoliage.pcg), 0.8f, 0.9),
        .size         = 1.0f,
        .frequency    = 0.5,
        .groupIndex   = 0u,
        .enabled      = true, // off by default until placement/visuals are verified per type
        .colliderEntity = false,
        .sizeVariance = true,
    };
}

static inline f32 NormalAlignFromBounds(v128f localBoundsMin, v128f localBoundsMax)
{
    v128f size = VecSub(localBoundsMax, localBoundsMin);
    f32 widthX = VecGetX(size);
    f32 widthZ = VecGetZ(size);
    f32 horizontal = Sqrtf(widthX * widthX + widthZ * widthZ);
    f32 aspect = VecGetY(size) / Maxf32(horizontal, 1.0e-3f);
    f32 tallness = Maxf32(aspect, 1.0f);
    return Clampf32(1.0f / (tallness * tallness * tallness), 0.03f, 0.75f);
}

// publishes the visual and the fractured pieces of one rock model, each model has its own
// pbr material (albedo, normal, metallic roughness), its pieces reuse it.
// the first T_ROCK_VARIANTS are the rocks placement mixes, the metal ores after them replace some (CellOre)
static bool PrepareRockVariant(u32 variant, u32 groupIndex)
{
    static const char* visualNames[T_ROCK_MODELS] = { "ProcRock0", "ProcRock1", "ProcRock2", "ProcRock3", "OreCopper", "OreTin", "OreIron" };
    static const char* pieceNames[T_ROCK_MODELS]  = { "ProcRockPieces0", "ProcRockPieces1", "ProcRockPieces2", "ProcRockPieces3",
                                                      "OreCopperPieces", "OreTinPieces", "OreIronPieces" };
    static const u32 ores[T_ROCK_MODELS]          = { RockOre_None, RockOre_None, RockOre_Coal, RockOre_None, RockOre_Copper, RockOre_Tin, RockOre_Iron };
    static const u32 seeds[T_ROCK_MODELS]         = { 47952u, 1337u, 90210u, 5081u, 7411u, 60493u, 24007u };
    static const f32 roughness[T_ROCK_MODELS]     = { 0.35f, 0.45f, 0.28f, 0.40f, 0.38f, 0.42f, 0.30f };
    static const f32 frequency[T_ROCK_MODELS]     = { 1.0f, 1.3f, 0.8f, 2.0f, 1.2f, 1.7f, 0.9f };
    // heavy low shapes: round boulder, flat slab, faceted block, lumpy elongated, then boulder, long lump, blunt block
    static const float3 stretch[T_ROCK_MODELS]    = { { 1.0f, 0.75f, 1.0f }, { 1.2f, 0.45f, 0.95f }, { 0.85f, 0.7f, 0.8f }, { 1.4f, 0.6f, 0.7f },
                                                      { 1.0f, 0.75f, 0.9f }, { 1.25f, 0.65f, 0.8f }, { 0.95f, 0.75f, 0.9f } };
    static const u32 cuts[T_ROCK_MODELS]          = { 0u, 3u, 5u, 0u, 2u, 1u, 4u };
    static const f32 cutDepth[T_ROCK_MODELS]      = { 0.8f, 0.8f, 0.72f, 0.8f, 0.8f, 0.8f, 0.78f };
    static const f32 taper[T_ROCK_MODELS]         = { 0.35f, 0.25f, 0.45f, 0.3f, 0.35f, 0.3f, 0.3f };
    static const f32 baseCut[T_ROCK_MODELS]       = { 0.55f, 0.6f, 0.5f, 0.55f, 0.55f, 0.55f, 0.55f };
    // generated by Scripts/GenerateRockAssets.py. the ores are veins in the granite and share its normal map
    #define ROCK_SET(name, normal) { "Assets/Foliage/Textures/" name "_Albedo.png", "Assets/Foliage/Textures/" normal "_Normal.png", \
                                     "Assets/Foliage/Textures/" name "_MR.png" }
    static const char* texNames[T_ROCK_MODELS][3] = {
        ROCK_SET("RockGranite", "RockGranite"), ROCK_SET("RockSandstone", "RockSandstone"),
        ROCK_SET("RockBasalt", "RockBasalt"),   ROCK_SET("RockGranite", "RockGranite"),
        ROCK_SET("OreCopper", "RockGranite"),   ROCK_SET("OreTin", "RockGranite"), ROCK_SET("OreIron", "RockGranite")
    };
    #undef ROCK_SET

    if (gFoliage.numTypes >= T_MAX_FOLIAGE_SCENE - 1u) {
        AX_WARN("no free foliage type for rocks");
        return false;
    }
    RockDesc rockDesc = RockDescDefault();
    rockDesc.seed       = seeds[variant];
    rockDesc.roughness  = roughness[variant];
    rockDesc.frequency  = frequency[variant];
    rockDesc.pieceCount = T_ROCK_PIECES;
    rockDesc.stretch    = stretch[variant];
    rockDesc.cuts       = cuts[variant];
    rockDesc.cutDepth   = cutDepth[variant];
    rockDesc.taper      = taper[variant];
    rockDesc.baseCut    = baseCut[variant];
    RockMeshes meshes = GenerateRock(&rockDesc);
    SceneBundle* bundle = meshes.visual.bundle;
    RenderSet* set = &gFoliage.scene.surfaceSet;

    {
        MaterialDesc desc = MaterialDesc_Default();
        desc.baseColorTexture         = SceneBundle_AddImageFile(bundle, texNames[variant][0]);
        desc.normalTexture            = SceneBundle_AddImageFile(bundle, texNames[variant][1]);
        desc.metallicRoughnessTexture = SceneBundle_AddImageFile(bundle, texNames[variant][2]);
        desc.roughness = 1.0f; // scales the texture's green channel
        desc.metallic  = ores[variant] >= RockOre_Copper ? 1.0f : 0.0f; // the veins shine, the other rocks are dull
        SceneBundle_SetMaterial(bundle, SceneBundle_AddMaterial(bundle, &desc));
    }
    u32 bundleSlot = Scene_AddRuntimeBundle(&gFoliage.scene, bundle, visualNames[variant]);
    u32 bundleIdx  = Scene_BundleRenderIdx(&gFoliage.scene, bundleSlot);
    if (bundleIdx == INVALID_BUNDLE) {
        AX_WARN("rock bundle add failed");
        return false;
    }
    Range range = set->bundlePrimRange[bundleIdx];
    u16 material = set->primitiveGroups[range.start].materialIndex;

    u32 debrisSet = DEBRIS_INVALID_SET;
    u32 piecesIdx = meshes.pieceCount ? Scene_AddRuntimeBundle(&gFoliage.scene, meshes.pieces[0].bundle, pieceNames[variant])
                                      : INVALID_BUNDLE;
    if (piecesIdx != INVALID_BUNDLE)
    {
        // pieces reuse the visual's material so the texture is only loaded once
        Range pieceRange = set->bundlePrimRange[Scene_BundleRenderIdx(&gFoliage.scene, piecesIdx)];
        for (u32 g = pieceRange.start; g < pieceRange.start + pieceRange.count; g++)
            set->primitiveGroups[g].materialIndex = material;
        debrisSet = Gameplay_RegisterDebrisSet(piecesIdx, meshes.pieces, meshes.pieceCount);
    }
    else AX_WARN("rock pieces add failed");

    if (ores[variant] >= RockOre_Copper) gFoliage.oreTypes[ores[variant]] = gFoliage.numTypes;
    FoliageType* rock = &gFoliage.types[gFoliage.numTypes++];
    MemSet(rock, 0, sizeof(*rock));
    SDL_strlcpy(rock->path, visualNames[variant], sizeof(rock->path));
    SDL_strlcpy(rock->name, visualNames[variant], sizeof(rock->name));
    rock->bundleSlot    = bundleSlot;
    rock->renderIdx     = bundleIdx;
    rock->harvestTarget = HarvestTarget_Rock;
    rock->ore           = ores[variant];
    rock->hull          = b3CreateHull((const b3Vec3*)meshes.visual.positions, meshes.visual.primitive->numVertices, T_ROCK_HULL_VERTS);
    if (!rock->hull) AX_WARN("rock hull failed, using box collider");
    rock->debrisSet     = debrisSet;
    rock->biome         = FoliageBiome_Any;
    rock->placableOnRock = true;
    rock->params = (FoliageParams){
        .density        = 6.0f,
        .rarity         = 0.9f,
        .size           = 1.0f,
        .groupIndex     = (f32)groupIndex,
        .frequency      = 0.5f,
        .enabled        = true,
        .sizeVariance   = true,
        .colliderEntity = 0,
        .colliderType   = b3_hullShape,
        .colliderRadius = 1.0f
    };
    rock->numEntities = CountNumEntities(set, bundleIdx, 1, NULL, false);

    const PrimitiveGroup* pg = &set->primitiveGroups[range.start];
    rock->localBaseY = VecGetY(pg->aabbMin);
    rock->normalAlign = NormalAlignFromBounds(pg->aabbMin, pg->aabbMax);
    return true;
}

// all variants share one group so placement mixes them
static void PrepareRocks()
{
    u32 groupIndex = gFoliage.numTypes + 1u;
    gFoliage.firstRockType = gFoliage.numTypes;
    for (u32 variant = 0; variant < T_ROCK_VARIANTS; variant++)
        if (!PrepareRockVariant(variant, groupIndex)) return;
}

// an ore stands where a rock was placed, so it belongs to the group of the rocks and shares what the group shares
static void SyncOreParams(void)
{
    const FoliageParams* rock = &gFoliage.types[gFoliage.firstRockType].params;
    for (u32 ore = 0; ore < RockOre_Count; ore++)
    {
        if (!gFoliage.oreTypes[ore]) continue;
        FoliageParams* params = &gFoliage.types[gFoliage.oreTypes[ore]].params;
        params->groupIndex = rock->groupIndex;
        params->density    = rock->density;
        params->rarity     = rock->rarity;
        params->frequency  = rock->frequency;
    }
}

// call after every other type is registered: the group index of a type comes from its place in the table and is part of
// the keys of its objects, types in between would change every tree of an old save
static void PrepareOres(void)
{
    if (gFoliage.numTypes <= gFoliage.firstRockType) { AX_WARN("no rocks to put ore in"); return; }
    u32 groupIndex = (u32)gFoliage.types[gFoliage.firstRockType].params.groupIndex;
    for (u32 variant = T_ROCK_VARIANTS; variant < T_ROCK_MODELS; variant++)
        if (!PrepareRockVariant(variant, groupIndex)) return;
}


// procedural trees (TreeGen.c): each species is a group of seed variants so placement mixes them
static const TreePreset treeSpecies[T_TREE_SPECIES] = { TreePreset_Oak, TreePreset_Ash, TreePreset_Spruce, TreePreset_Bush };

static const char* treeNames[T_TREE_SPECIES * T_TREE_VARIANTS] = {
    "TreeOak0", "TreeOak1", "TreeOak2",
    "TreeAsh0", "TreeAsh1", "TreeAsh2",
    "TreeSpruce0", "TreeSpruce1", "TreeSpruce2",
    "Bush0", "Bush1", "Bush2"
};

// the seed variants of the bush: red berries, blue berries, and leaves only
static const u32 bushBerry[T_TREE_VARIANTS] = { FoliageBerry_Red, FoliageBerry_Blue, FoliageBerry_None };

static TreeDesc TreeDescOfVariant(u32 tree)
{
    TreeDesc desc = TreeDescLoad(treeSpecies[tree / T_TREE_VARIANTS]);
    desc.seed += (tree % T_TREE_VARIANTS) * 7919u;
    if (treeSpecies[tree / T_TREE_VARIANTS] == TreePreset_Bush)
    {
        const u32 colors[3] = { 0u, PackColorToUint(200, 22, 28, 255), PackColorToUint(52, 66, 190, 255) };
        desc.berryColor = colors[bushBerry[tree % T_TREE_VARIANTS]];
    }
    return desc;
}

// solid footprint: trunks only for trees, so grass stays under the canopy
static void SetGrassFootprint(FoliageType* type)
{
    type->clearShape = 0u;
    type->clearCenterX = type->clearCenterZ = 0.0f;
    if (type->renderIdx == INVALID_BUNDLE || SDL_strncmp(type->name, "Loose", 5) == 0) return; // grass hides loose items

    bool trunk = type->harvestTarget == HarvestTarget_Wood;
    bool stem = type->biome == FoliageBiome_Desert && type->params.colliderType == b3_capsuleShape; // cacti, dead trees
    if (trunk || stem)
    {
        type->clearShape = 2u;
        type->clearHalfX = type->clearHalfZ = type->params.colliderRadius + (trunk ? 0.4f : 0.2f); // roots
        return;
    }

    const RenderSet* set = &gFoliage.scene.surfaceSet;
    Range range = set->bundlePrimRange[type->renderIdx];
    if (range.count == 0u) return;
    v128f mn = set->primitiveGroups[range.start].aabbMin;
    v128f mx = set->primitiveGroups[range.start].aabbMax;
    for (u32 g = range.start + 1u; g < range.start + range.count; g++)
    {
        mn = VecMin(mn, set->primitiveGroups[g].aabbMin);
        mx = VecMax(mx, set->primitiveGroups[g].aabbMax);
    }
    float3 lo = Vec3Get(mn), hi = Vec3Get(mx);
    f32 halfX = (hi.x - lo.x) * 0.5f, halfZ = (hi.z - lo.z) * 0.5f;
    type->clearCenterX = (lo.x + hi.x) * 0.5f;
    type->clearCenterZ = (lo.z + hi.z) * 0.5f;

    if (type->harvestTarget == HarvestTarget_Rock || type->harvestTarget == HarvestTarget_Deadwood)
    {
        type->clearShape = 1u;
        type->clearHalfX = halfX * 0.85f;
        type->clearHalfZ = halfZ * 0.85f;
        return;
    }
    type->clearShape = 2u; // leaves reach further than the plant covers the ground
    type->clearHalfX = type->clearHalfZ = (halfX + halfZ) * 0.5f * 0.7f;
}

// generates the mesh of one variant and points the foliage type at it
static bool BuildTreeType(u32 index, u32 tree)
{
    const char** names = treeNames;
    TreeDesc desc = TreeDescOfVariant(tree);

    FoliageType* type = &gFoliage.types[index];
    SceneBundle* bundle = GenerateTree(&desc, names[tree]);
    type->bundleSlot = bundle ? Scene_AddRuntimeBundle(&gFoliage.scene, bundle, names[tree]) : INVALID_BUNDLE;
    type->renderIdx  = Scene_BundleRenderIdx(&gFoliage.scene, type->bundleSlot);
    SDL_strlcpy(type->path, names[tree], sizeof(type->path));
    SDL_strlcpy(type->name, names[tree], sizeof(type->name));
    if (type->renderIdx == INVALID_BUNDLE) {
        AX_WARN("tree bundle add failed: %s", names[tree]);
        return false;
    }
    gFoliage.treeBundles[tree] = bundle;
    type->numEntities = CountNumEntities(&gFoliage.scene.surfaceSet, type->renderIdx, 1, NULL, false);
    type->params.colliderType   = desc.createTrunk ? b3_capsuleShape : b3_shapeTypeCount;
    type->params.colliderRadius = desc.trunk.radiusBottom * desc.scale;
    type->harvestTarget         = desc.createTrunk ? HarvestTarget_Wood : HarvestTarget_Bush;
    bool bush = treeSpecies[tree / T_TREE_VARIANTS] == TreePreset_Bush;
    type->berry                 = bush ? bushBerry[tree % T_TREE_VARIANTS] : FoliageBerry_None;
    type->pickup                = desc.createTrunk ? FoliagePickup_None
                                : (type->berry ? FoliagePickup_Berry : FoliagePickup_Bush);
    SetGrassFootprint(type);
    return true;
}

static void PrepareTrees()
{
    if (gFoliage.numTypes + T_TREE_SPECIES * T_TREE_VARIANTS >= T_MAX_FOLIAGE_SCENE) {
        AX_WARN("no free foliage type for trees");
        return;
    }
    gFoliage.firstTreeType = gFoliage.numTypes;
    u32 groupIndex = 0u;
    for (u32 tree = 0; tree < T_TREE_SPECIES * T_TREE_VARIANTS; tree++)
    {
        if (tree % T_TREE_VARIANTS == 0u) groupIndex = gFoliage.numTypes + 1u;
        u32 index = gFoliage.numTypes++; // failed ones stay, so indices keep matching the variants
        FoliageType* type = &gFoliage.types[index];
        bool bush = treeSpecies[tree / T_TREE_VARIANTS] == TreePreset_Bush;
        MemSet(type, 0, sizeof(*type));
        // oak and ash keep to their own groves, spruce is the only mountain tree
        static const u8 speciesBiome[T_TREE_SPECIES] = { FoliageBiome_Oak, FoliageBiome_Ash, FoliageBiome_Mountain, FoliageBiome_Green };
        type->biome       = speciesBiome[tree / T_TREE_VARIANTS];
        type->debrisSet   = DEBRIS_INVALID_SET;
        type->localBaseY  = 0.0f; // origin is the ground, sunk trunks, roots and hanging leaves go below
        type->normalAlign = 0.05f;
        type->params = (FoliageParams){
            .density      = bush ? 6.0f : 15.0f,
            .rarity       = bush ? 0.85f : 0.92f,
            .size         = 1.0f,
            .groupIndex   = (f32)groupIndex,
            .frequency    = bush ? 0.5f : 0.2f,
            .enabled      = true,
            .sizeVariance = true
        };
        BuildTreeType(index, tree);
    }
}

// fallen logs and driftwood (PropGen.c). they share group 0 with the plants
static void PrepareDeadwood(void)
{
    static const char* names[Deadwood_Count] = { "ProcLog", "ProcDriftwood" };
    RenderSet* set = &gFoliage.scene.surfaceSet;
    for (u32 kind = 0; kind < Deadwood_Count; kind++)
    {
        if (gFoliage.numTypes >= T_MAX_FOLIAGE_SCENE) { AX_WARN("no free foliage type for dead wood"); return; }
        SceneBundle* bundle = GenerateDeadwood(kind);
        u32 bundleSlot = bundle ? Scene_AddRuntimeBundle(&gFoliage.scene, bundle, names[kind]) : INVALID_BUNDLE;
        u32 bundleIdx = Scene_BundleRenderIdx(&gFoliage.scene, bundleSlot);
        if (bundleIdx == INVALID_BUNDLE) { AX_WARN("dead wood add failed: %s", names[kind]); continue; }

        Range range = set->bundlePrimRange[bundleIdx];
        v128f mn = set->primitiveGroups[range.start].aabbMin;
        v128f mx = set->primitiveGroups[range.start].aabbMax;
        for (u32 g = range.start + 1u; g < range.start + range.count; g++)
        {
            mn = VecMin(mn, set->primitiveGroups[g].aabbMin);
            mx = VecMax(mx, set->primitiveGroups[g].aabbMax);
        }

        FoliageType* type = &gFoliage.types[gFoliage.numTypes++];
        MemSet(type, 0, sizeof(*type));
        SDL_strlcpy(type->path, names[kind], sizeof(type->path));
        SDL_strlcpy(type->name, names[kind], sizeof(type->name));
        type->bundleSlot  = bundleSlot;
        type->renderIdx   = bundleIdx;
        type->numEntities = CountNumEntities(set, bundleIdx, 1, NULL, false);
        type->localBaseY  = VecGetY(mn);
        type->normalAlign = NormalAlignFromBounds(mn, mx);
        type->debrisSet   = DEBRIS_INVALID_SET;
        // a collider so the axe can hit it, the hull is a box pulled in at the sides
        float3 lo = Vec3Get(mn), hi = Vec3Get(mx);
        b3Vec3 points[8];
        for (u32 c = 0; c < 8u; c++)
            points[c] = (b3Vec3){ (c & 1u) ? hi.x : lo.x, (c & 2u) ? hi.y * 0.8f : lo.y, (c & 4u) ? hi.z * 0.6f : lo.z * 0.6f };
        type->hull = b3CreateHull(points, 8, T_ROCK_HULL_VERTS);
        type->harvestTarget = HarvestTarget_Deadwood;
        type->pickup        = kind == Deadwood_Driftwood ? FoliagePickup_Driftwood : FoliagePickup_None;
        type->biome         = kind == Deadwood_Driftwood ? FoliageBiome_Any : FoliageBiome_Green;
        type->params = (FoliageParams){
            .density        = 9.0f,
            .rarity         = 0.85f,
            .size           = 1.0f,
            .groupIndex     = 0.0f,
            .frequency      = 0.5f,
            .enabled        = true,
            .sizeVariance   = true,
            .colliderType   = b3_hullShape,
            .colliderRadius = 1.0f
        };
    }
}

// the pieces a cactus bursts into, skin pieces reuse the plant's material so the textures are only loaded once
static u32 RegisterCactusDebris(u32 kind, u16 skin)
{
    MeshBuilder pieces[CACTUS_MAX_PIECES];
    u32 count = 0u, skinCount = 0u;
    SceneBundle* bundle = GenerateCactusPieces(kind, pieces, &count, &skinCount);
    RenderSet* set = &gFoliage.scene.surfaceSet;
    u32 slot = bundle ? Scene_AddRuntimeBundle(&gFoliage.scene, bundle, "CactusPieces") : INVALID_BUNDLE;
    if (slot == INVALID_BUNDLE) { AX_WARN("cactus pieces add failed"); return DEBRIS_INVALID_SET; }
    Range range = set->bundlePrimRange[Scene_BundleRenderIdx(&gFoliage.scene, slot)];
    for (u32 g = range.start; g < range.start + skinCount; g++)
        set->primitiveGroups[g].materialIndex = skin;
    return Gameplay_RegisterDebrisSet(slot, pieces, count);
}

// cacti, dead trees and dry shrubs (PropGen.c), they only grow in the desert
static void PrepareDesertPlants(void)
{
    // entries with the same group mix, collider radius 0 is walked through
    static const struct { const char* name; u32 group; f32 density, rarity, radius; } plants[DesertPlant_Count] = {
        [DesertPlant_Saguaro]     = { "Saguaro",      0u, 11.0f, 0.80f, 0.6f },
        [DesertPlant_SaguaroTall] = { "SaguaroTall",  0u, 11.0f, 0.80f, 0.6f },
        [DesertPlant_Barrel]      = { "BarrelCactus", 1u,  7.0f, 0.82f, 0.7f },
        [DesertPlant_DeadTree]    = { "DeadTree",     2u, 15.0f, 0.90f, 0.45f },
        [DesertPlant_DryShrub]    = { "DryShrub",     3u,  4.0f, 0.72f, 0.0f }
    };
    RenderSet* set = &gFoliage.scene.surfaceSet;
    u32 groupIndices[DesertPlant_Count] = {0};
    for (u32 kind = 0; kind < DesertPlant_Count; kind++)
    {
        if (gFoliage.numTypes >= T_MAX_FOLIAGE_SCENE) { AX_WARN("no free foliage type for desert plants"); return; }
        SceneBundle* bundle = GenerateDesertPlant(kind);
        u32 bundleSlot = bundle ? Scene_AddRuntimeBundle(&gFoliage.scene, bundle, plants[kind].name) : INVALID_BUNDLE;
        u32 bundleIdx = Scene_BundleRenderIdx(&gFoliage.scene, bundleSlot);
        if (bundleIdx == INVALID_BUNDLE) { AX_WARN("desert plant add failed: %s", plants[kind].name); continue; }

        u32 group = plants[kind].group;
        if (!groupIndices[group]) groupIndices[group] = gFoliage.numTypes + 1u;
        FoliageType* type = &gFoliage.types[gFoliage.numTypes++];
        MemSet(type, 0, sizeof(*type));
        SDL_strlcpy(type->path, plants[kind].name, sizeof(type->path));
        SDL_strlcpy(type->name, plants[kind].name, sizeof(type->name));
        type->bundleSlot  = bundleSlot;
        type->renderIdx   = bundleIdx;
        type->numEntities = CountNumEntities(set, bundleIdx, 1, NULL, false);
        type->localBaseY  = 0.0f; // the origin is the ground, stems start below it
        type->normalAlign = 0.05f;
        type->debrisSet   = DEBRIS_INVALID_SET;
        type->biome       = FoliageBiome_Desert;
        if (kind <= DesertPlant_Barrel)
        {
            type->harvestTarget = HarvestTarget_Cactus;
            type->debrisSet     = RegisterCactusDebris(kind, set->primitiveGroups[set->bundlePrimRange[bundleIdx].start].materialIndex);
        }
        if (kind == DesertPlant_DryShrub)
        {
            type->harvestTarget = HarvestTarget_Pickup;
            type->pickup        = FoliagePickup_Branch;
        }
        type->params = (FoliageParams){
            .density        = plants[kind].density,
            .rarity         = plants[kind].rarity,
            .size           = 1.0f,
            .groupIndex     = (f32)groupIndices[group],
            .frequency      = 0.5f,
            .enabled        = true,
            .sizeVariance   = true,
            .colliderType   = plants[kind].radius > 0.0f ? b3_capsuleShape : b3_shapeTypeCount,
            .colliderRadius = plants[kind].radius
        };
    }
}

static bool sFoliageTypesLoaded; // defined with the loading below

// the item models, and the loose stones, sticks and branches scattered over the ground
static void PrepareItems(void)
{
    RenderSet* set = &gFoliage.scene.surfaceSet;
    for (u32 prop = 0; prop < ItemProp_Count; prop++)
    {
        static const char* names[ItemProp_Count] = {
            "ItemStone", "ItemStick", "ItemBranch", "ItemWood", "ItemClay", "ItemBerries", "ItemFiber", "ItemSack",
            "ItemCarrotPlant", "ItemPotatoPlant", "ItemBeetPlant", "ItemPumpkinPlant"
        };
        SceneBundle* bundle = GenerateItemProp(prop);
        gFoliage.itemBundles[prop] = bundle ? Scene_AddRuntimeBundle(&gFoliage.scene, bundle, names[prop]) : INVALID_BUNDLE;
        if (gFoliage.itemBundles[prop] == INVALID_BUNDLE) AX_WARN("item model add failed: %s", names[prop]);
    }

    // the wild carrots and potatoes only grow in the green land, each in a group of its own. an old world gets them as
    // its chunks load: the placement of every group is a function of the seed and the group alone, nothing else moves
    // keep: share of the found places that get the thing, crops are a find and not a carpet
    static const struct { const char* name; u32 prop, pickup; f32 density, rarity; u8 biome; f32 keep; } loose[] = {
        { "LooseStone",  ItemProp_Stone,  FoliagePickup_Stone,  7.0f, 0.86f, FoliageBiome_Any,   1.0f },
        { "LooseStick",  ItemProp_Stick,  FoliagePickup_Stick,  7.0f, 0.84f, FoliageBiome_Any,   1.0f },
        { "LooseBranch", ItemProp_Branch, FoliagePickup_Branch, 8.0f, 0.84f, FoliageBiome_Any,   1.0f },
        { "WildCarrot",  ItemProp_CarrotPlant, FoliagePickup_Carrot, 6.0f, 0.93f, FoliageBiome_Green },
        { "WildPotato",  ItemProp_PotatoPlant, FoliagePickup_Potato, 6.0f, 0.94f, FoliageBiome_Green },
        { "WildBeet",    ItemProp_BeetPlant,   FoliagePickup_Beet,   5.0f, 0.95f, FoliageBiome_Green },
        { "WildPumpkin", ItemProp_PumpkinPlant, FoliagePickup_Pumpkin, 4.0f, 0.96f, FoliageBiome_Green }
    };
    for (u32 i = 0; i < ARRAY_SIZE(loose); i++)
    {
        u32 bundleSlot = gFoliage.itemBundles[loose[i].prop];
        if (bundleSlot == INVALID_BUNDLE || gFoliage.numTypes >= T_MAX_FOLIAGE_SCENE) { AX_WARN("no loose item: %s", loose[i].name); continue; }
        u32 groupIndex = gFoliage.numTypes + 1u;
        if (groupIndex >= 63u) { AX_WARN("no free foliage group for %s: the groups are a 64 bit mask", loose[i].name); continue; }
        FoliageType* type = &gFoliage.types[gFoliage.numTypes++];
        MemSet(type, 0, sizeof(*type));
        SDL_strlcpy(type->path, loose[i].name, sizeof(type->path));
        SDL_strlcpy(type->name, loose[i].name, sizeof(type->name));
        type->bundleSlot    = bundleSlot;
        type->renderIdx     = Scene_BundleRenderIdx(&gFoliage.scene, bundleSlot);
        type->numEntities   = CountNumEntities(set, type->renderIdx, 1, NULL, false);
        type->localBaseY    = -T_FOLIAGE_GROUND_SNAP_OFFSET; // lies on the ground, not sunk like plants
        type->normalAlign   = 0.75f;
        type->harvestTarget = HarvestTarget_Pickup;
        type->pickup        = loose[i].pickup;
        type->debrisSet     = DEBRIS_INVALID_SET;
        type->biome         = loose[i].biome;
        type->keep          = loose[i].keep;
        type->params = (FoliageParams){
            .density        = loose[i].density,
            .rarity         = loose[i].rarity,
            .size           = 1.0f,
            .groupIndex     = (f32)groupIndex,
            .frequency      = 1.0f,
            .enabled        = true,
            .sizeVariance   = true,
            .colliderType   = b3_shapeTypeCount
        };
    }
}

u32 Foliage_ItemBundle(u32 prop)
{
    return sFoliageTypesLoaded && prop < ItemProp_Count ? gFoliage.itemBundles[prop] : INVALID_BUNDLE;
}

u32 Foliage_GatherPickups(float3 center, f32 radius, FoliagePickable* out, u32 capacity)
{
    const RenderSet* set = &gFoliage.scene.surfaceSet;
    u32 count = 0u;
    // an object may sit a little outside the chunk that placed it, so the search box is a meter wider
    const f32 reach = radius + 1.0f, size = (f32)T_CHUNK_CELLS;
    int3 lo = { (s32)Floorf32((center.x - reach) / size), (s32)Floorf32((center.y - reach) / size), (s32)Floorf32((center.z - reach) / size) };
    int3 hi = { (s32)Floorf32((center.x + reach) / size), (s32)Floorf32((center.y + reach) / size), (s32)Floorf32((center.z + reach) / size) };
    for (s32 x = lo.x; x <= hi.x; x++)
    for (s32 y = lo.y; y <= hi.y; y++)
    for (s32 z = lo.z; z <= hi.z; z++)
    {
        const tChunk* chunk = tFindChunkByMin((int3){ x * T_CHUNK_CELLS, y * T_CHUNK_CELLS, z * T_CHUNK_CELLS });
        for (u32 j = 0; chunk && j < chunk->foliageCount && count < capacity; j++)
        {
            const FoliageEntity* foliage = &chunk->foliageEntities[j];
            const FoliageType* type = &gFoliage.types[foliage->typeIndex];
            if (type->pickup == FoliagePickup_None) continue;
            const Entity* entity = &set->entities[set->sparseData[foliage->range.start].id];
            float3 position = EntityGetPos(entity);
            float3 d = F3Sub(position, center);
            if (F3Dot(d, d) > radius * radius) continue;

            FoliagePickable* pick = &out[count++];
            bool picked = type->pickup == FoliagePickup_Berry && Foliage_IsPicked(foliage->key);
            pick->position = position;
            pick->pickup = picked ? FoliagePickup_Bush : type->pickup;
            // the footprint is 0.7 of the bounds (SetGrassFootprint)
            pick->radius = type->harvestTarget == HarvestTarget_Bush ? type->clearHalfX * EntityGetScale(entity).x : 0.0f;
            pick->instance = (FoliageInstance){
                .entity    = *entity,
                .key       = foliage->key,
                .target    = type->harvestTarget,
                .debrisSet = type->debrisSet,
                .bundleIdx = type->bundleSlot,
                .typeIndex = foliage->typeIndex,
                .chunkMin  = chunk->min,
                .sparseIdx = foliage->range.start,
                .berry     = picked ? FoliageBerry_None : type->berry,
                .ore       = type->ore
            };
        }
    }
    return count;
}

void Foliage_ReloadTrees(void)
{
    if (!gFoliage.firstTreeType) { AX_WARN("trees are not registered"); return; }

    // drop every placement, resident chunks place again with the new meshes
    Foliage_ClearEntities();

    for (u32 tree = 0; tree < T_TREE_SPECIES * T_TREE_VARIANTS; tree++)
    {
        u32 index = gFoliage.firstTreeType + tree;
        if (gFoliage.types[index].bundleSlot != INVALID_BUNDLE)
            Scene_RemoveBundle(&gFoliage.scene, gFoliage.types[index].bundleSlot);
        FreeRuntimeBundle(gFoliage.retiredTreeBundles[tree]);
        gFoliage.retiredTreeBundles[tree] = gFoliage.treeBundles[tree];
        gFoliage.treeBundles[tree] = NULL;

        // axe pieces are made again on the next cut
        WaitTreeCutJob(tree);
        if (gFoliage.cutState[tree] == T_CUT_PENDING) FinishTreeCutJob(tree, true);
        if (gFoliage.cutState[tree] == T_CUT_READY)
        {
            Scene_RemoveBundle(&gFoliage.scene, gFoliage.cutInfo[tree].treeBundle);
            Scene_RemoveBundle(&gFoliage.scene, gFoliage.cutInfo[tree].logBundle);
        }
        FreeTreeCut(&gFoliage.retiredCuts[tree]);
        gFoliage.retiredCuts[tree] = gFoliage.cutBundles[tree];
        gFoliage.cutBundles[tree] = (TreeCutBundles){ 0 };
        gFoliage.cutState[tree] = T_CUT_NONE;
        BuildTreeType(index, tree);
    }
    Foliage_RefreshMaterial(NULL); // the new bundles have the meshes' materials
    PregenerateTreeCuts();
    gFoliage.changedGroups = ~0ull;
    gFoliage.scene.renderDataDirty = true;
}

// the web build can stream Assets/Foliage after the first frame (Web/assets.txt "stream" lines). the package's
// last file is this marker: until it exists the foliage scene stays empty and the types load later
#define FOLIAGE_STREAM_MARKER "Assets/Foliage/web_stream.ready"

static bool sFoliageTypesLoaded;
static char sFoliagePendingParams[512]; // Foliage_Load before the types existed

static void Foliage_LoadTypes(void);

void Foliage_Init()
{
    MemSet(&gFoliage, 0, sizeof(gFoliage));
    sFoliageTypesLoaded = false;
    sFoliagePendingParams[0] = '\0';
    gFoliage.pcg = (PCG){ 0x853c49e6748fea9bULL, 0xda3e39cb94b95bdbULL };
    Scene_Init(&gFoliage.scene);
    gFoliage.scene.isFoliageScene = true;
    gFoliage.scene.leafShading = true;
    // foliage objects needs more light for faking outdoor GI
    gFoliage.scene.ambientBoost = 2.0f;
    gFoliage.scene.surfaceSet.lodDistanceScale = 0.75f;
    #if defined(IS_WEB) || defined(IS_MOBILE)
    gFoliage.scene.surfaceSet.lodDistanceScale = 1.0f; // dense, it switches to the cheaper lods sooner
    #endif
    RendererAddExtraScene(&gFoliage.scene);

#ifdef IS_WEB
    if (!FileExist(FOLIAGE_STREAM_MARKER))
    {
        AX_LOG("foliage waits for its streamed data");
        return; // Foliage_Update loads the types once the package is in
    }
#endif
    Foliage_LoadTypes();
}

// bundles, procedural rocks and trees, and the params a scene asked for while they were missing
static void Foliage_LoadTypes(void)
{
    sFoliageTypesLoaded = true;
    if (VisitFolder("Assets/Foliage", VisitFile, NULL, true) == 0) {
        AX_WARN("foliage file traverse failed!");
        return;
    }
    // Stage every foliage bundle's mesh+texture load across worker threads via ParallelFor.
    // Finalize (RenderSet/TextureSystem/AnimationSystem mutation) still runs serially on the
    // main thread afterwards, same as the rest of Scene_Init's callers.
    SceneBundleStage* stages = CAllocTLSFArray(SceneBundleStage, T_MAX_FOLIAGE_SCENE);
    for (u32 i = 0; i < gFoliage.numTypes; i++)
    {
        BundleDesc desc = { .path = gFoliage.types[i].path };
        SceneBundleStage_Init(&stages[i], &desc);
    }
    ParallelFor(gFoliage.numTypes, 1u, SceneStageRange, stages);
    RenderSet* set = &gFoliage.scene.surfaceSet;

    for (u32 i = 0; i < gFoliage.numTypes; i++)
    {
        FoliageType* type = &gFoliage.types[i];
        AX_LOG("foliage: %s", type->path);
        type->bundleSlot = Scene_PublishBundle(&gFoliage.scene, &stages[i]);
        u32 bundleIdx = Scene_BundleRenderIdx(&gFoliage.scene, type->bundleSlot);
        type->renderIdx = bundleIdx;
        if (bundleIdx == INVALID_BUNDLE) continue;

        type->params.colliderRadius = 1.0f;
        type->params.colliderType   = b3_shapeTypeCount;
        type->params.colliderEntity = 0;
        type->numEntities = CountNumEntities(set, bundleIdx, 1, NULL, false);
        Range range = set->bundlePrimRange[bundleIdx];
        if (range.count == 0u) continue;
        
        const PrimitiveGroup* firstGroup = &set->primitiveGroups[range.start];
        v128f localBoundsMin = firstGroup->aabbMin;
        v128f localBoundsMax = firstGroup->aabbMax;
        for (u32 g = range.start + 1; g < range.start + range.count; g++)
        {
            const PrimitiveGroup* group = &set->primitiveGroups[g];
            localBoundsMin = VecMin(localBoundsMin, group->aabbMin);
            localBoundsMax = VecMax(localBoundsMax, group->aabbMax);
        }
        type->localBaseY = VecGetY(localBoundsMin);
        type->normalAlign = NormalAlignFromBounds(localBoundsMin, localBoundsMax);
        if (SDL_strstr(type->path, "/Plants/"))
        {
            type->harvestTarget = HarvestTarget_Pickup;
            type->pickup = FoliagePickup_Plant; // only the bushes with berries on them give berries
        }
    }
    gFoliage.changedGroups = ~0ull;
    DeAllocTLSF(stages);
    PrepareDeadwood();
    PrepareRocks();
    PrepareTrees();
    PrepareItems();
    PrepareDesertPlants();
    PrepareOres();
    PregenerateTreeCuts();
    if (sFoliagePendingParams[0])
    {
        Foliage_Load(sFoliagePendingParams);
        sFoliagePendingParams[0] = '\0';
    }
    for (u32 i = 0; i < gFoliage.numTypes; i++)
        SetGrassFootprint(&gFoliage.types[i]);
    MemoryLogUsage("after foliage");
    GeometryHeapLogUsage("after foliage");
    AX_LOG("terrain chunks resident peak %u of %u", tPeakChunkCount(), T_MAX_CHUNKS);
}

void Foliage_Destroy()
{
    // the cut worker may still be baking, it must not outlive the scene
    for (u32 tree = 0; tree < T_TREE_SPECIES * T_TREE_VARIANTS; tree++)
    {
        WaitTreeCutJob(tree);
        if (gFoliage.cutState[tree] == T_CUT_PENDING) FinishTreeCutJob(tree, true);
    }
    for (u32 i = 0; i < gFoliage.numTypes; i++)
        if (gFoliage.types[i].hull) b3DestroyHull(gFoliage.types[i].hull);
    Gameplay_DestroyDebris();
    RendererRemoveExtraScene(&gFoliage.scene);
    Scene_Destroy(&gFoliage.scene);
    MemSet(&gFoliage, 0, sizeof(gFoliage));
}

void Foliage_SetSeed(u32 seed){
    gFoliage.seed = seed;
}

Scene* Foliage_GetScene(void) { return &gFoliage.scene; }

u32 Foliage_NumTypes(void) { return gFoliage.numTypes; }

const char* Foliage_TypeName(u32 index)
{
    return index < gFoliage.numTypes ? gFoliage.types[index].name : "noname-prop";
}

bool Foliage_GetParams(u32 index, FoliageParams* out)
{
    if (!out || index >= gFoliage.numTypes) return false;
    *out = gFoliage.types[index].params;
    return true;
}

s32 Foliage_BaseTypeOfGroup(s32 group)
{
    // first encounter is base group
    for (s32 i = 0; i < gFoliage.numTypes; i++)
        if (gFoliage.types[i].params.groupIndex == group)
            return i;
    return 0;
}

void Foliage_SetParams(u32 index, const FoliageParams* params)
{
    if (!params || index >= gFoliage.numTypes) return;
    FoliageType* type = &gFoliage.types[index];
    type->params = *params;
    BitsetSet(&gFoliage.changedGroups, params->groupIndex);
    bool isBaseType = Foliage_BaseTypeOfGroup(params->groupIndex) == (s32)index;
    if (!isBaseType) return;

    for (int i = 0; i < gFoliage.numTypes; i++)
    {
        if (gFoliage.types[i].params.groupIndex == params->groupIndex)
        {
            // these are shared properties, not all values has to be shared
            gFoliage.types[i].params.density   = params->density;
            gFoliage.types[i].params.rarity    = params->rarity;
            gFoliage.types[i].params.frequency = params->frequency;
        }
    }
    SyncOreParams();
}
#define FOLIAGE_FILE_VERSION 1

//------------------------------------------------------------------------
// materials of the types, saved with the foliage params

static const SceneBundleRef* TypeBundle(u32 type)
{
    if (type >= gFoliage.numTypes || gFoliage.types[type].bundleSlot == INVALID_BUNDLE) return NULL;
    const SceneBundleRef* ref = Scene_Bundle(&gFoliage.scene, gFoliage.types[type].bundleSlot);
    return ref && ref->bundle ? ref : NULL;
}

u32 Foliage_NumMaterials(u32 type)
{
    const SceneBundleRef* ref = TypeBundle(type);
    return ref ? Minu32((u32)Maxs32(ref->bundle->numMaterials, 0), FOLIAGE_MATERIALS) : 0u;
}

const char* Foliage_MaterialPath(u32 type, u32 local)
{
    return type < gFoliage.numTypes && local < FOLIAGE_MATERIALS ? gFoliage.types[type].material[local] : "";
}

void Foliage_SetMaterial(u32 type, u32 local, const char* path)
{
    if (local >= Foliage_NumMaterials(type)) { AX_WARN("no material %u on foliage type %u", local, type); return; }
    u32 slot = TypeBundle(type)->materialOffset + local;
    char* stored = gFoliage.types[type].material[local];
    if (!path || !path[0])
    {
        stored[0] = '\0';
        Scene_ResetMaterial(&gFoliage.scene, slot);
    }
    else if (Scene_AssignMaterial(&gFoliage.scene, slot, path))
    {
        if (stored != path) StringCopy(path, stored, MATERIAL_PATH_SIZE);
    }
}

u32 Foliage_MaterialSlot(u32 type, u32 local)
{
    return local < Foliage_NumMaterials(type) ? TypeBundle(type)->materialOffset + local : UINT32_MAX;
}

bool Foliage_FindMaterialSlot(u32 slot, u32* type, u32* local)
{
    for (u32 t = 0; t < gFoliage.numTypes; t++)
    {
        const SceneBundleRef* ref = TypeBundle(t);
        if (!ref || slot < ref->materialOffset || slot >= ref->materialOffset + Foliage_NumMaterials(t)) continue;
        *type = t;
        *local = slot - ref->materialOffset;
        return true;
    }
    return false;
}

void Foliage_RefreshMaterial(const char* path)
{
    for (u32 t = 0; t < gFoliage.numTypes; t++)
        for (u32 m = 0; m < Foliage_NumMaterials(t); m++)
            if (gFoliage.types[t].material[m][0] && (!path || SDL_strcmp(gFoliage.types[t].material[m], path) == 0))
                Foliage_SetMaterial(t, m, gFoliage.types[t].material[m]);
}

void Foliage_Save(const char* path)
{
    CTexWriter w;
    if (!CTexWriterBegin(&w, path, "foliage", FOLIAGE_FILE_VERSION)) return;
    CTexPushKey(&w, "types");
    CTexPushInt(&w, (s64)gFoliage.numTypes);
    for (u32 i = 0; i < gFoliage.numTypes; i++)
    {
        const FoliageType* type = &gFoliage.types[i];
        const FoliageParams* params = &type->params;
        CTexPushKey(&w, "type");
        CTexPushStr(&w, type->path);
        CTexPushF32Named(&w, "density"       , params->density);
        CTexPushF32Named(&w, "rarity"        , params->rarity);
        CTexPushF32Named(&w, "size"          , params->size);
        CTexPushF32Named(&w, "groupIndex"    , params->groupIndex);
        CTexPushF32Named(&w, "frequency"     , params->frequency);
        CTexPushIntNamed(&w, "enabled"       , params->enabled);
        CTexPushIntNamed(&w, "collider"      , (s64)params->colliderType);
        CTexPushIntNamed(&w, "sizeVariance"  , params->sizeVariance);
        CTexPushF32Named(&w, "colliderEntity", params->colliderEntity);
        CTexPushF32Named(&w, "colliderRadius", params->colliderRadius);
    }

    u32 numMaterials = 0;
    for (u32 i = 0; i < gFoliage.numTypes; i++)
        for (u32 m = 0; m < FOLIAGE_MATERIALS; m++) numMaterials += gFoliage.types[i].material[m][0] != '\0';
    CTexPushKey(&w, "materials");
    CTexPushInt(&w, (s64)numMaterials);
    for (u32 i = 0; i < gFoliage.numTypes; i++)
    {
        for (u32 m = 0; m < FOLIAGE_MATERIALS; m++)
        {
            if (!gFoliage.types[i].material[m][0]) continue;
            CTexPushKey(&w, "material");
            CTexPushStr(&w, gFoliage.types[i].path);
            CTexPushInt(&w, (s64)m);
            CTexPushStr(&w, gFoliage.types[i].material[m]);
        }
    }
    CTexWriterEnd(&w);
}

void Foliage_Load(const char* filePath)
{
    if (!sFoliageTypesLoaded) // types still streaming in, apply the params when they arrive
    {
        StringCopy(filePath, sFoliagePendingParams, sizeof(sFoliagePendingParams));
        return;
    }
    CTexReader r;
    if (!CTexReaderOpen(&r, filePath, "foliage", FOLIAGE_FILE_VERSION)) { CTexReaderClose(&r); return; }

    u32 numTypes = CTexReadCount(&r, "types", T_MAX_FOLIAGE_SCENE);
    for (u32 i = 0; i < numTypes && CTexReadLine(&r, "type"); i++)
    {
        char path[T_FOLIAGE_MAX_PATH];
        CTexReadStr(&r, path, sizeof(path));
        // match with the live foliage types, params of missing ones are dropped
        FoliageParams* params = NULL;
        for (u32 t = 0; t < gFoliage.numTypes && !params; t++)
            if (SDL_strcmp(gFoliage.types[t].path, path) == 0) // whole string, bytes after the terminator differ
                params = &gFoliage.types[t].params;
        if (!params) { AX_WARN("foliage type not found: %s", path); continue; }

        s64 iv;
        CTexReadF32Named(&r, "density"       , &params->density);
        CTexReadF32Named(&r, "rarity"        , &params->rarity);
        CTexReadF32Named(&r, "size"          , &params->size);
        CTexReadF32Named(&r, "groupIndex"    , &params->groupIndex);
        CTexReadF32Named(&r, "frequency"     , &params->frequency);
        if (CTexReadIntNamed(&r, "enabled"     , &iv)) params->enabled      = (s32)iv;
        if (CTexReadIntNamed(&r, "collider"    , &iv)) params->colliderType = (u32)iv;
        if (CTexReadIntNamed(&r, "sizeVariance", &iv)) params->sizeVariance = (s32)iv;
        CTexReadF32Named(&r, "colliderEntity", &params->colliderEntity);
        CTexReadF32Named(&r, "colliderRadius", &params->colliderRadius);
    }
    // the file says which materials differ, everything else shows its own again
    for (u32 t = 0; t < gFoliage.numTypes; t++)
        for (u32 m = 0; m < Foliage_NumMaterials(t); m++)
            if (gFoliage.types[t].material[m][0]) Foliage_SetMaterial(t, m, NULL);
    if (!r.failed && CTexNextLine(&r) && CTexKeyIs(&r, "materials"))
    {
        u32 count = Minu32(CTexReadU32(&r), T_MAX_FOLIAGE_SCENE * FOLIAGE_MATERIALS);
        for (u32 i = 0; i < count && CTexReadLine(&r, "material"); i++)
        {
            char path[T_FOLIAGE_MAX_PATH], material[MATERIAL_PATH_SIZE];
            CTexReadStr(&r, path, sizeof(path));
            u32 local = CTexReadU32(&r);
            CTexReadStr(&r, material, sizeof(material));
            for (u32 t = 0; t < gFoliage.numTypes; t++)
                if (SDL_strcmp(gFoliage.types[t].path, path) == 0) { Foliage_SetMaterial(t, local, material); break; }
        }
    }
    if (r.failed) AX_WARN("foliage params partially loaded: %s", filePath);
    CTexReaderClose(&r);
    SyncOreParams(); // files from before the ores have no rows for them
    gFoliage.changedGroups = ~0ull; // chunks placed with the old params place again
}

void Foliage_RandomizeParams(void)
{
    for (u32 i = 0; i < gFoliage.numTypes; i++)
    {
        FoliageType* type = &gFoliage.types[i];
        type->params.density = RepeatMinMaxF32(PCGNext(&gFoliage.pcg), 3.5f, 8.0f);
        type->params.rarity = RepeatMinMaxF32(PCGNext(&gFoliage.pcg), 0.85f, 0.95f);
    }
    SyncOreParams();
    gFoliage.changedGroups = ~0ull;
}

// inverse of TerrainDensity_Quantize (>0 air, <0 solid). NOT T_DENSITY_DECODE_SCALE -
// that's negated on purpose for MarchingMesher's own flipped internal convention
// shared column march plus the foliage only rejects: thin shells and steep slopes
static bool tFoliageFindSurfaceY(const s8* density, f32 x, f32 z, f32* outY, float3* outNormal)
{
    if (!TD_ColumnSurface(density, x, z, outY, outNormal)) return false;
    if (TD_SampleDensity(density, (float3){ x, *outY - 0.75f, z }) >= 0.0f) return false; // thin/floating shell
    return outNormal->y >= 0.6f; // too steep
}

// fills rnd[0..count) with a chained WangHashx4 stream, 4 lanes/store. count must be a
// multiple of 4 (noiseAxis is forced to one, and noiseAxis*noiseAxis*4 stays one too).
static void GetRandom(u32 s, s32 count, f32* rnd)
{
    v128u seed = VeciMul(VeciSet1(s), VeciSetR(1, 234097, 12345, 314159265));
    for (s32 i = 0; i < count; i += 4) {
        seed = WangHashx4(seed);
        VecStore(rnd + i, VecNextFloat(seed));
    }
}

void Foliage_GetExistance(s32 chunkX, s32 chunkZ, s32 axis, f32 frequency, u32 seed, f32* cx)
{
    u32 hash = WangHash(seed ^ 0xA511E9B3U);
    f32 offsetX = (f32)(hash & 0xFFFFu) * 0.481632f;
    f32 offsetZ = (f32)(hash >> 16) * 0.34579f;
    for (s32 x = 0; x < axis; x++)
    {
        v128f worldX = VecSet1(chunkX + x + offsetX);
        for (s32 z = 0; z < axis; z += 4)
        {
            v128f worldZ = VecAdd(VecSet1(chunkZ + z + offsetZ), Vec0123());
            Vec2W worldXZ = (Vec2W){ worldX, worldZ };
            v128f p = PerlinDistinct2FBM8(worldXZ, frequency, 0.0f, seed ^ 0xFDA548Eu); // bit identical, AVX2 pairs the octaves
            VecStore(cx + x * axis + z, p);
        }
    }
}

static void GetDensityPerlin(s32 chunkX, s32 chunkZ, v128f density, s32 axis, u32 seed, f32* dpx, f32* dpz)
{
    v128f densityVaryV = VecMulf(density, densityVary);
    for (s32 i = 0; i < axis; i += 4)
    {
        v128f worldX = VecMulf(VecAdd(VecSet1(chunkX + i), Vec0123()), densityNoiseScale);
        v128f worldZ = VecMulf(VecAdd(VecSet1(chunkZ + i), Vec0123()), densityNoiseScale);
        v128f px = Perlin1(worldX, VeciSet1(seed));
        v128f pz = Perlin1(worldZ, VeciSet1(seed + 123u));
        px = VecClampf(VecFmadd(px, densityVaryV, density), T_MIN_DENSITY, T_CHUNK_CELLS-1.0f);
        pz = VecClampf(VecFmadd(pz, densityVaryV, density), T_MIN_DENSITY, T_CHUNK_CELLS-1.0f);
        VecStore(dpx + i, VecLerp(px, pz, 0.25f)); // make x,z densities a bit closer
        VecStore(dpz + i, VecLerp(pz, px, 0.25f));
    }
}

void Foliage_GetRarityGate(s32 chunkX, s32 chunkZ, s32 axis, f32 rarity, f32* r, u32 seed)
{
    for (s32 x = 0; x < axis; x++)
    {
        v128f worldX = VecMulf(VecSet1(chunkX + x), rarityNoiseScale);
        for (s32 z = 0; z < axis; z += 4)
        {
            v128f worldZ = VecMulf(VecAdd(VecSet1(chunkZ + z), Vec0123()), rarityNoiseScale);
            v128f sr = Perlin2FBM(Vec2WFromV(worldX, worldZ), 2, 0.5f, 2.0f, seed);
            sr = VecFmadd(sr, VecSet1(rarityVary), VecSet1(rarity));
            VecStore(r + x * axis + z, VecClamp01(sr));
        }
    }
}

static Quaternion CreateFoliageRotation(float3 normal, f32 yaw, f32 normalAlign)
{
    float3 up = F3Up();
    float3 axis = F3Cross(up, normal);
    f32 upDot = Clampf32(F3Dot(up, normal), -1.0f, 1.0f);
    f32 axisLength = F3Dot(axis, axis);
    Quaternion tilt = QIdentity();
    if (axisLength > 1.0e-6f)
        tilt = QFromAxisAngle(F3NormSafe(axis), Minf32(ACos(upDot) * normalAlign, MATH_PI * 0.25f));

    Quaternion aroundUp = QFromAxisAngle(up, yaw);
    return QNormEst(QMul(aroundUp, tilt));
}

static u8 GetFoliageGroups(u8 group, u8 foliages[T_MAX_FOLIAGE_SCENE])
{
    u8 activeGroups = 0;
    for (u32 t = 0; t < gFoliage.numTypes; t++)
    {
        const FoliageType* type = &gFoliage.types[t];
        if (type->ore >= RockOre_Copper) continue; // never drawn from the group, that would change the other rocks
        if (type->params.groupIndex == group && type->renderIdx != INVALID_BUNDLE && type->params.enabled)
            foliages[activeGroups++] = t; 
    }
    return activeGroups;
}

// the candidate cells of one group in a chunk column. a pure function of the column, the seed and the group's params
typedef struct FoliageGrid_
{
    ALIGNSIMD f32 rnd[T_NOISE_AXIS_MAX * T_NOISE_AXIS_MAX * 6];
    ALIGNSIMD f32 existance[T_NOISE_AXIS_MAX * T_NOISE_AXIS_MAX];
    ALIGNSIMD f32 rarity[T_NOISE_AXIS_MAX * T_NOISE_AXIS_MAX];
    ALIGNSIMD f32 densityX[T_NOISE_AXIS_MAX];
    ALIGNSIMD f32 densityZ[T_NOISE_AXIS_MAX];
    f32 density;
    s32 axis;
    u32 seed;
    u8  types[T_MAX_FOLIAGE_SCENE];
    u8  numTypes;
} FoliageGrid;

typedef struct FoliageCell_
{
    const f32* rnd;    // six values in -1..1
    f32 x, z;          // inside the chunk
    u32 typeIndex;
} FoliageCell;

static s32 GridAxis(f32 density)
{
    s32 axis = (s32)((f32)T_CHUNK_CELLS / density);
    return Clamps32((axis + 3) & ~3, 4, T_NOISE_AXIS_MAX);
}

// false when no type of the group is active
static bool GridBegin(FoliageGrid* grid, s32 chunkX, s32 chunkZ, u32 group)
{
    MemSet(grid->types, 0, sizeof(grid->types));
    grid->numTypes = GetFoliageGroups((u8)group, grid->types);
    if (grid->numTypes == 0u) return false;

    const FoliageType* baseType = &gFoliage.types[grid->types[0]];
    grid->seed = WangHash(gFoliage.seed + (u32)chunkX * 73856093u ^ (u32)chunkZ * 19349663u ^ (group * 83492791u + 1u));
    grid->density = Maxf32(baseType->params.density, T_MIN_DENSITY);
    grid->axis = GridAxis(grid->density);
    f32 rarityGate = Clampf32(baseType->params.rarity, 0.05f, 1.0f);
    u32 typeNoiseSeed = WangHash((group + 1u) * 0x9e3779b9u + gFoliage.seed);
    f32 noiseFrequency = baseType->params.frequency * 0.05f;

    GetRandom(grid->seed, grid->axis * grid->axis * 6, grid->rnd);
    Foliage_GetExistance(chunkX, chunkZ, grid->axis, noiseFrequency, typeNoiseSeed, grid->existance);
    GetDensityPerlin(chunkX, chunkZ, VecSet1(grid->density), grid->axis, typeNoiseSeed, grid->densityX, grid->densityZ);
    Foliage_GetRarityGate(chunkX, chunkZ, grid->axis, rarityGate, grid->rarity, typeNoiseSeed);
    return true;
}

// the candidate of a cell whose unshifted place in the chunk is x, z. false when the cell stays empty
static bool GridCell(const FoliageGrid* grid, u32 noiseIdx, f32 x, f32 z, FoliageCell* out)
{
    if (grid->existance[noiseIdx] < grid->rarity[noiseIdx]) return false;
    // per cell, not a running stream: a dig that rejects one candidate must not move the others
    out->rnd = grid->rnd + noiseIdx * 6u;
    out->typeIndex = grid->types[(u32)Clampf32((out->rnd[0] + 1.0f) * grid->numTypes * 0.5f, 0.0f, grid->numTypes - 1.0f)];
    const f32 keep = gFoliage.types[out->typeIndex].keep;
    if (keep > 0.0f && (out->rnd[5] + 1.0f) * 0.5f >= keep) return false; // 0: a type without the share keeps all
    out->x = Clampf32(out->rnd[1] * grid->density * 0.2f + x, 0.0f, T_CHUNK_CELLS);
    out->z = Clampf32(out->rnd[2] * grid->density * 0.2f + z, 0.0f, T_CHUNK_CELLS);
    return true;
}

// chunk column, group and cell: no height in it, so sculpting keeps harvested objects gone
static u32 CellKey(s32 chunkX, s32 chunkZ, u32 group, u32 noiseIdx)
{
    u32 key = WangHash((u32)chunkX * 73856093u ^ (u32)chunkZ * 83492791u);
    key = WangHash(key ^ ((group << 16u) | noiseIdx));
    return key ? key : 1u;
}

// biome weights blend over T_BIOME_BLEND meters, far wider than a chunk: evaluate the
// four chunk corners once (one per lane) and interpolate them for each placement
static TDBiome ColumnBiome(s32 chunkX, s32 chunkZ)
{
    const f32 minX = (f32)chunkX, minZ = (f32)chunkZ;
    const f32 maxX = minX + T_CHUNK_CELLS, maxZ = minZ + T_CHUNK_CELLS;
    return TD_BiomeV(VecSetR(minX, maxX, minX, maxX), VecSetR(minZ, minZ, maxZ, maxZ));
}

static v128f CornerWeights(f32 localX, f32 localZ)
{
    f32 u = localX * (1.0f / T_CHUNK_CELLS), v = localZ * (1.0f / T_CHUNK_CELLS);
    return VecMul(VecSetR(1.0f - u, u, 1.0f - u, u), VecSetR(1.0f - v, 1.0f - v, v, v));
}

// which rocks hold metal: the part of the rocks that are not coal, per biome. the weights of the biomes mix the rows.
// copper is found everywhere but little of it in the green land, tin is a desert ore. iron is rare above ground and in
// the mountains only, most of it is dug
static u32 CellOre(const FoliageType* type, u32 key, f32 desert, f32 mountain)
{
    if (type->harvestTarget != HarvestTarget_Rock || type->ore != RockOre_None) return type->ore;
    //                                                      copper  tin    iron
    static const f32 green[RockOre_Count]    = { 0.0f, 0.0f, 0.08f, 0.007f, 0.0f };
    static const f32 dry[RockOre_Count]      = { 0.0f, 0.0f, 0.12f, 0.15f, 0.0f };
    static const f32 high[RockOre_Count]     = { 0.0f, 0.0f, 0.12f, 0.027f, 0.04f };
    f32 rest = Maxf32(1.0f - desert - mountain, 0.0f);
    f32 roll = NextFloat01(WangHash(key ^ WangHash(gFoliage.seed ^ 0x03E5u)));
    for (u32 ore = RockOre_Copper; ore < RockOre_Count; ore++)
    {
        roll -= green[ore] * rest + dry[ore] * desert + high[ore] * mountain;
        if (roll < 0.0f) return ore == RockOre_Iron && mountain < 0.5f ? RockOre_None : ore;
    }
    return RockOre_None;
}

// every second scattered rock is left out. by its key and not by the grid params, so the others keep their keys
static bool RockLeftOut(u32 key)
{
    return WangHash(key ^ 0x7A11u) & 1u;
}

// the rocks that show where a deposit is: a few large ones of its ore standing over it
typedef struct MineRock_ { f32 x, z, yaw, scale; u32 key; } MineRock;

static MineRock MineRockAt(s32 cellX, s32 cellZ, const TerrainMine* mine, u32 index)
{
    u32 hash = WangHash(gFoliage.seed ^ 0x3112u);
    hash = WangHash(hash ^ (u32)cellX * 73856093u);
    hash = WangHash(hash ^ (u32)cellZ * 19349663u);
    u32 key = WangHash(hash ^ (index * 83492791u + 1u));
    // around the middle, evenly turned so they don't pile up
    f32 angle = 2.0f * MATH_PI * ((f32)index + NextFloat01(WangHash(key ^ 1u)) * 0.7f) / (f32)TERRAIN_MINE_ROCKS;
    f32 reach = mine->radius * (0.15f + 0.45f * NextFloat01(WangHash(key ^ 2u)));
    return (MineRock){
        .x     = mine->x + Cos(angle) * reach,
        .z     = mine->z + Sin(angle) * reach,
        .yaw   = NextFloat01(WangHash(key ^ 3u)) * 2.0f * MATH_PI,
        .scale = 1.3f + NextFloat01(WangHash(key ^ 4u)) * 0.8f,
        .key   = key ? key : 1u
    };
}

// rock type that shows an ore, UINT32_MAX when it was not made. coal has no model of its own set, it is a plain variant
static u32 OreRockType(u32 ore)
{
    if (ore == RockOre_Coal) return gFoliage.firstRockType + 2u;
    return gFoliage.oreTypes[ore] ? gFoliage.oreTypes[ore] : UINT32_MAX;
}

static void PlaceMineRocks(tFoliageJob* job)
{
    if (!gFoliage.firstRockType || gFoliage.numTypes < gFoliage.firstRockType + T_ROCK_VARIANTS) return;
    u32 group = (u32)gFoliage.types[gFoliage.firstRockType].params.groupIndex;
    if (!job->placeAllEnabled && !BitsetGet(&job->changedGroups, group)) return;

    f32 minX = (f32)job->chunkMin.x, minZ = (f32)job->chunkMin.z;
    s32 cellX = (s32)Floorf32(minX / TERRAIN_MINE_CELL), lastX = (s32)Floorf32((minX + T_CHUNK_CELLS) / TERRAIN_MINE_CELL);
    s32 firstZ = (s32)Floorf32(minZ / TERRAIN_MINE_CELL), lastZ = (s32)Floorf32((minZ + T_CHUNK_CELLS) / TERRAIN_MINE_CELL);
    for (; cellX <= lastX; cellX++)
    for (s32 cellZ = firstZ; cellZ <= lastZ; cellZ++)
    {
        TerrainMine mine;
        if (!Terrain_MineOfCell(cellX, cellZ, &mine)) continue;
        u32 typeIndex = OreRockType(mine.ore);
        if (typeIndex == UINT32_MAX) continue;
        const FoliageType* type = &gFoliage.types[typeIndex];
        if (!type->params.enabled || type->renderIdx == INVALID_BUNDLE) continue;
        // an iron deposit shows as a single rock, a metal one as fewer than coal
        static const u8 shown[RockOre_Count] = { 0, TERRAIN_MINE_ROCKS, 3, 3, 1 };
        for (u32 i = 0; i < shown[mine.ore] && job->count < T_FOLIAGE_MAX_PER_CHUNK; i++)
        {
            MineRock rock = MineRockAt(cellX, cellZ, &mine, i);
            f32 localX = rock.x - minX, localZ = rock.z - minZ;
            if (localX < 0.0f || localX >= T_CHUNK_CELLS || localZ < 0.0f || localZ >= T_CHUNK_CELLS) continue;
            f32 localY; float3 normal;
            if (!tFoliageFindSurfaceY(job->density, localX, localZ, &localY, &normal)) continue;
            float3 localPos = F3Sub((float3){ localX, localY, localZ }, F3MulF(normal, T_FOLIAGE_GROUND_SNAP_OFFSET));
            tFoliagePlacement* placement = &job->placements[job->count++];
            placement->localPos  = Pack16x4Fixed(Vec3Load(&localPos.x), (f32)T_CHUNK_CELLS);
            placement->rotation  = PackQuaternionS16NormRet(CreateFoliageRotation(normal, rock.yaw, type->normalAlign));
            placement->scale     = rock.scale;
            placement->typeIndex = typeIndex;
            placement->key       = rock.key;
        }
    }
}

// a new player has nothing: what a stone axe and a pickaxe take always lies around the origin, where a world starts
#define T_START_NEAR 3.0f // meters from the origin, the items lie between these
#define T_START_FAR  9.0f

static void PlaceStartItems(tFoliageJob* job)
{
    static const struct { u32 pickup, count; } kit[] = {
        { FoliagePickup_Stone, 7u }, { FoliagePickup_Stick, 5u }, { FoliagePickup_Plant, 3u }
    };
    f32 minX = (f32)job->chunkMin.x, minZ = (f32)job->chunkMin.z;
    if (minX > T_START_FAR || minZ > T_START_FAR || minX + T_CHUNK_CELLS < -T_START_FAR || minZ + T_CHUNK_CELLS < -T_START_FAR) return;

    u32 total = 0u;
    for (u32 k = 0; k < ARRAY_SIZE(kit); k++) total += kit[k].count;
    u32 index = 0u;
    for (u32 k = 0; k < ARRAY_SIZE(kit); k++)
    {
        u32 typeIndex = 0u;
        while (typeIndex < gFoliage.numTypes && (gFoliage.types[typeIndex].pickup != kit[k].pickup ||
                                                 gFoliage.types[typeIndex].renderIdx == INVALID_BUNDLE)) typeIndex++;
        for (u32 i = 0; i < kit[k].count; i++, index++)
        {
            if (typeIndex == gFoliage.numTypes || job->count >= T_FOLIAGE_MAX_PER_CHUNK) continue;
            const FoliageType* type = &gFoliage.types[typeIndex];
            if (!job->placeAllEnabled && !BitsetGet(&job->changedGroups, (u32)type->params.groupIndex)) continue;

            // the kinds take turns around the circle, so each has some on every side
            u32 key = WangHash(WangHash(gFoliage.seed ^ 0x57A27u) ^ (index * 83492791u + 1u));
            f32 angle = 2.0f * MATH_PI * ((f32)((index * 4u) % total) + NextFloat01(WangHash(key ^ 1u))) / (f32)total;
            f32 reach = T_START_NEAR + (T_START_FAR - T_START_NEAR) * NextFloat01(WangHash(key ^ 2u));
            f32 localX = Cos(angle) * reach - minX, localZ = Sin(angle) * reach - minZ;
            if (localX < 0.0f || localX >= T_CHUNK_CELLS || localZ < 0.0f || localZ >= T_CHUNK_CELLS) continue;
            f32 localY; float3 normal;
            if (!tFoliageFindSurfaceY(job->density, localX, localZ, &localY, &normal)) continue;
            float3 localPos = F3Sub((float3){ localX, localY, localZ }, F3MulF(normal, T_FOLIAGE_GROUND_SNAP_OFFSET));
            tFoliagePlacement* placement = &job->placements[job->count++];
            placement->localPos  = Pack16x4Fixed(Vec3Load(&localPos.x), (f32)T_CHUNK_CELLS);
            placement->rotation  = PackQuaternionS16NormRet(CreateFoliageRotation(normal, NextFloat01(WangHash(key ^ 3u)) * 2.0f * MATH_PI, type->normalAlign));
            placement->scale     = 1.0f;
            placement->typeIndex = typeIndex;
            placement->key       = key ? key : 1u;
        }
    }
}

// RockOre_Count: not a rock of a deposit
static u32 MineRockOre(u32 key, f32 x, f32 z)
{
    s32 baseX = (s32)Floorf32(x / TERRAIN_MINE_CELL), baseZ = (s32)Floorf32(z / TERRAIN_MINE_CELL);
    for (s32 n = 0; n < 9; n++)
    {
        s32 cellX = baseX + n % 3 - 1, cellZ = baseZ + n / 3 - 1;
        TerrainMine mine;
        if (!Terrain_MineOfCell(cellX, cellZ, &mine)) continue;
        for (u32 i = 0; i < TERRAIN_MINE_ROCKS; i++)
            if (MineRockAt(cellX, cellZ, &mine, i).key == key) return mine.ore;
    }
    return RockOre_Count;
}

u32 Foliage_RockOreAt(u32 key, f32 x, f32 z)
{
    static FoliageGrid grid; // too big for the web stack
    if (!sFoliageTypesLoaded || gFoliage.numTypes <= gFoliage.firstRockType) return RockOre_Count;
    u32 mineOre = MineRockOre(key, x, z);
    if (mineOre != RockOre_Count) return mineOre;
    const FoliageParams* params = &gFoliage.types[gFoliage.firstRockType].params;
    u32 group = (u32)params->groupIndex;
    s32 axis = GridAxis(Maxf32(params->density, T_MIN_DENSITY));
    s32 baseX = (s32)Floorf32(x / (f32)T_CHUNK_CELLS), baseZ = (s32)Floorf32(z / (f32)T_CHUNK_CELLS);
    // a rock may stand a little outside the column that placed it
    for (s32 n = 0; n < 9; n++)
    {
        s32 chunkX = (baseX + n % 3 - 1) * T_CHUNK_CELLS, chunkZ = (baseZ + n / 3 - 1) * T_CHUNK_CELLS;
        s32 wanted = 0;
        while (wanted < axis * axis && CellKey(chunkX, chunkZ, group, (u32)wanted) != key) wanted++;
        if (wanted == axis * axis) continue;
        if (!GridBegin(&grid, chunkX, chunkZ, group)) return RockOre_Count;

        f32 cellX = grid.density * 0.5f, cellZ = cellX;
        for (s32 i = 0; i < wanted / axis; i++) cellX += grid.densityX[i];
        for (s32 i = 0; i < wanted % axis; i++) cellZ += grid.densityZ[i];
        FoliageCell cell;
        if (cellX >= T_CHUNK_CELLS || cellZ >= T_CHUNK_CELLS || !GridCell(&grid, (u32)wanted, cellX, cellZ, &cell)) return RockOre_Count;
        const FoliageType* type = &gFoliage.types[cell.typeIndex];
        if (type->harvestTarget != HarvestTarget_Rock) return RockOre_Count;
        const TDBiome corners = ColumnBiome(chunkX, chunkZ);
        v128f weights = CornerWeights(cell.x, cell.z);
        return CellOre(type, key, VecDotf(corners.desert, weights), VecDotf(corners.mountain, weights));
    }
    return RockOre_Count;
}

// worker thread: pure placement, touches only this job slot's output and the read-only
// foliage type table. no RenderSet/physics access happens here (main-thread only)
static void RunFoliageJob(void* userData)
{
    tFoliageJob* job = (tFoliageJob*)userData;
    job->count = 0u;
    FoliageGrid grid;
    const TDBiome corners = ColumnBiome(job->chunkMin.x, job->chunkMin.z);
    f32 minX = (f32)job->chunkMin.x, minZ = (f32)job->chunkMin.z, maxX = minX + (f32)T_CHUNK_CELLS, maxZ = minZ + (f32)T_CHUNK_CELLS;
    const v128f cornerAsh = TD_AshV(VecSetR(minX, maxX, minX, maxX), VecSetR(minZ, minZ, maxZ, maxZ));

    for (u8 g = 0; g < T_MAX_FOLIAGE_GROUPS; g++)
    {
        bool changed = BitsetGet(&job->changedGroups, g) || job->placeAllEnabled;
        if (!changed || !GridBegin(&grid, job->chunkMin.x, job->chunkMin.z, g)) continue;

        s32 ix = 0, iz = 0;
        for (f32 x = grid.density * 0.5f; x < T_CHUNK_CELLS && ix < grid.axis; x += grid.densityX[ix], ix++)
        {
            iz = 0;
            for (f32 z = grid.density * 0.5f; z < T_CHUNK_CELLS && iz < grid.axis; z += grid.densityZ[iz], iz++)
            {
                u32 noiseIdx = ix * grid.axis + iz;
                if (job->count >= T_FOLIAGE_MAX_PER_CHUNK) break;
                FoliageCell cell;
                if (!GridCell(&grid, noiseIdx, x, z, &cell)) continue;
                u32 foliageIndex = cell.typeIndex;
                const FoliageType* type = &gFoliage.types[foliageIndex];
                if (type->harvestTarget == HarvestTarget_Rock && RockLeftOut(CellKey(job->chunkMin.x, job->chunkMin.z, g, noiseIdx))) continue;

                f32 localX = cell.x, localZ = cell.z;
                v128f bilinear = CornerWeights(localX, localZ);
                f32 desert   = VecDotf(corners.desert, bilinear);
                f32 mountain = VecDotf(corners.mountain, bilinear);
                // each biome keeps its own types. in a blend band the chance crosses over
                if (type->biome != FoliageBiome_Any)
                {
                    f32 ash = VecDotf(cornerAsh, bilinear) * Maxf32(1.0f - desert - mountain, 0.0f);
                    f32 chance = NextFloat01(WangHash(grid.seed ^ (noiseIdx * 2654435761u)));
                    u32 region = FoliageBiome_Oak;
                    if (chance < desert) region = FoliageBiome_Desert;
                    else if (chance < desert + mountain) region = FoliageBiome_Mountain;
                    else if (chance < desert + mountain + ash) region = FoliageBiome_Ash;
                    u32 allowed = type->biome ? type->biome : FoliageBiome_Green;
                    if (!(allowed & region)) continue;
                }

                u32 key = CellKey(job->chunkMin.x, job->chunkMin.z, g, noiseIdx);
                u32 oreType = gFoliage.oreTypes[CellOre(type, key, desert, mountain)];
                // place, key and size stay those of the rock, only the model changes
                if (oreType && gFoliage.types[oreType].renderIdx != INVALID_BUNDLE)
                {
                    foliageIndex = oreType;
                    type = &gFoliage.types[oreType];
                    if (!type->params.enabled) continue;
                }

                f32 localY; float3 normal;
                if (!tFoliageFindSurfaceY(job->density, localX, localZ, &localY, &normal)) continue;
                float3 worldPos = F3Add(ToFloat3(job->chunkMin), (float3){ localX, localY, localZ });
                if (!type->placableOnRock && tTerrainIsRock(worldPos, normal, desert, mountain)) continue;
                if (!type->placableOnRock && TD_Underground(worldPos.x, worldPos.y, worldPos.z) > 0.0f) continue; // caves have rocks only
                
                float3 localPos = F3Sub((float3){ localX, localY, localZ }, F3MulF(normal, T_FOLIAGE_GROUND_SNAP_OFFSET));
                tFoliagePlacement* placement = &job->placements[job->count++];
                placement->localPos = Pack16x4Fixed(Vec3Load(&localPos.x), (f32)T_CHUNK_CELLS);
                placement->rotation = PackQuaternionS16NormRet(CreateFoliageRotation(normal, cell.rnd[3] * MATH_PI, type->normalAlign));
                placement->scale = 1.0f + (type->params.sizeVariance * cell.rnd[4] * 0.3f);
                placement->typeIndex = foliageIndex;
                placement->key = key;
            }
        }
    }
    PlaceMineRocks(job);
    PlaceStartItems(job);
}

// Safe because group entries remain contiguous and never reorder.
// false when the job system is full, the chunk stays stale and retries later
static bool ScheduleFoliageJob(JobSystem* js, tFoliageJob* job, tChunk* chunk)
{
    job->chunkMin = chunk->min;
    MemCopy(job->density, chunk->density, T_SAMPLES_TOTAL);
    job->placeAllEnabled = !chunk->foliageBuilt;
    job->changedGroups = chunk->foliageDirtyGroups;
    job->count = 0u;
    job->handle = JobSystem_Execute(js, JobPriority_Low, RunFoliageJob, job);
    if (job->handle == 0) return false;

    chunk->foliageBuilt = true; // decided (even a zero-placement result counts)
    chunk->foliageDirtyGroups = 0ull;
    return true;
}

// drops the batch in flight, its chunks get a fresh initial placement
static void DiscardPendingFoliage(void)
{
    JobSystem* js = tGetTerrainJobSystem();
    for (u32 i = 0; i < gFoliage.numPending; i++)
    {
        JobSystem_WaitJob(js, gFoliage.jobs[i].handle);
        tChunk* chunk = tFindChunkByMin(gFoliage.jobs[i].chunkMin);
        if (chunk) { chunk->foliageBuilt = false; tQueueFoliage(chunk); }
    }
    gFoliage.numPending = 0u;
}

void Foliage_ClearEntities()
{
    DiscardPendingFoliage();
    Gameplay_ResetDebris();
    RenderSet_ClearEntities(&gFoliage.scene.surfaceSet);

    const u64* occupied = tGetOccupiedChunksBitset();
    IterateSetBits(occupied, T_CHUNK_BITSET_WORDS * 64,
    {
        tChunk* chunk = tGetChunkByIndex(bitId);
        if (chunk) { chunk->foliageCount = 0u; chunk->foliageBuilt = false; chunk->foliagePlaced = false; tQueueFoliage(chunk); }
    });
}

bool Foliage_IsReady(void) { return sFoliageTypesLoaded; }

// grass within reach of a box places again
static void InvalidateGrassAround(float3 mn, float3 mx)
{
    const f32 reach = 4.0f; // larger than any footprint
    tInvalidateGrass((float3){ mn.x - reach, mn.y, mn.z - reach }, (float3){ mx.x + reach, mx.y, mx.z + reach });
}

u32 Foliage_GatherGrassClears(int3 chunkMin, GrassClear* out, u32 capacity)
{
    static const s32 offsets[3] = { 0, -1, 1 }; // own chunk first, a full list drops neighbors
    const RenderSet* set = &gFoliage.scene.surfaceSet;
    const f32 soft = 0.35f, size = (f32)T_CHUNK_CELLS;
    const f32 minX = (f32)chunkMin.x, minY = (f32)chunkMin.y, minZ = (f32)chunkMin.z;
    u32 count = 0u;

    for (u32 x = 0; x < 3; x++)
    for (u32 y = 0; y < 3; y++)
    for (u32 z = 0; z < 3; z++)
    {
        const tChunk* chunk = tFindChunkByMin((int3){ chunkMin.x + offsets[x] * T_CHUNK_CELLS,
                                                      chunkMin.y + offsets[y] * T_CHUNK_CELLS,
                                                      chunkMin.z + offsets[z] * T_CHUNK_CELLS });
        for (u32 j = 0; chunk && j < chunk->foliageCount; j++)
        {
            const FoliageEntity* foliage = &chunk->foliageEntities[j];
            const FoliageType* type = &gFoliage.types[foliage->typeIndex];
            if (!type->clearShape) continue;

            const Entity* entity = &set->entities[set->sparseData[foliage->range.start].id];
            float3 position = EntityGetPos(entity);
            if (position.y < minY - 2.0f || position.y > minY + size + 2.0f) continue;

            f32 scale = EntityGetScale(entity).x;
            Quaternion rotation = EntityGetRotation(entity);
            float3 center = F3Add(position, QMulVec3((float3){ type->clearCenterX * scale, 0.0f, type->clearCenterZ * scale }, rotation));
            float3 axis = QMulVec3((float3){ 1.0f, 0.0f, 0.0f }, rotation);
            f32 axisLength = Maxf32(Sqrtf(axis.x * axis.x + axis.z * axis.z), 1.0e-3f);

            GrassClear area = {
                .center = { center.x, center.z },
                .halfX = type->clearHalfX * scale, .halfZ = type->clearHalfZ * scale,
                .sinA = axis.z / axisLength, .cosA = axis.x / axisLength,
                .soft = soft, .shape = type->clearShape
            };
            area.reach = (area.shape == 1u ? Sqrtf(area.halfX * area.halfX + area.halfZ * area.halfZ) : area.halfX) + soft;
            if (center.x + area.reach < minX || center.x - area.reach > minX + size ||
                center.z + area.reach < minZ || center.z - area.reach > minZ + size) continue;

            if (count == capacity) { AX_WARN("too much foliage for one grass chunk"); return count; }
            out[count++] = area;
        }
    }
    return count;
}

void Foliage_DestroyChunkFoliage(tChunk* chunk)
{
    if (!PTR_VALID(chunk)) return;

    RenderSet* set = &gFoliage.scene.surfaceSet;
    for (s32 j = 0; j < chunk->foliageCount; j++) 
    {
        FoliageEntity foliage = chunk->foliageEntities[j];
        RenderSet_RemoveEntityRangeStaged(set, foliage.range);
    }
    
    chunk->foliageCount = 0u;
    DeAllocTLSF(chunk->foliageEntities);
    chunk->foliageEntities = NULL;
}

static void SetFolliageCollider(const FoliageType* type, u32 numEntityAdded, RenderSet* set, u32 sparseCursor, float rise)
{
    if (type->params.colliderEntity >= numEntityAdded ||
        type->params.colliderType == b3_compoundShape ||
        type->params.colliderType == b3_heightShape   ||
        type->params.colliderType == b3_shapeTypeCount)
        return;
    u32 colliderEntity = type->params.colliderEntity;
    Entity* rootEntity = &set->entities[set->sparseData[sparseCursor + colliderEntity].id];
    EntityAddFlags(rootEntity, EntityFlags_ColliderEnabled);

    const PrimitiveGroup* group = &set->primitiveGroups[EntityGetPrimitiveID(rootEntity)];
    v128f scaleV = EntityGetScaleV(rootEntity);
    v128f localMin = VecMul(group->aabbMin, scaleV);
    v128f localMax = VecMul(group->aabbMax, scaleV);
    v128f center = VecMulf(VecAdd(localMin, localMax), 0.5f);
    v128f half   = VecMax(VecMulf(VecSub(localMax, localMin), 0.5f), VecSet1(0.01f));
    f32 hx = VecGetX(half), hy = VecGetY(half), hz = VecGetZ(half);
    
    b3Capsule capsule = {
        .center1 = { 0.0f, rise, 0.0f },
        .center2 = { 0.0f, rise + (hy * 2.0f), 0.0f },
        .radius  = type->params.colliderRadius
    };
    b3Sphere sphere = { .center = v128fToB3Vec3(center), .radius = type->params.colliderRadius };
    b3BoxHull box;
    b3HullData* meshHull = NULL;
    if (type->params.colliderType == b3_hullShape)
    {
        box = b3MakeOffsetBoxHull(hx, hy, hz, v128fToB3Vec3(center));
        if (type->hull)
            meshHull = b3CloneAndTransformHull(type->hull, b3Transform_identity, v128fToB3Vec3(scaleV));
    }

    void* data;
    switch (type->params.colliderType)
    {
        case b3_capsuleShape: data = &capsule; break;
        case b3_hullShape:    data = meshHull ? (void*)meshHull : (void*)&box; break;
        case b3_sphereShape:  data = &sphere; break;
        default: data = NULL;
    }

    Entity* firstEntity = &set->entities[set->sparseData[sparseCursor].id];
    EntitySetSparseID(firstEntity, sparseCursor + colliderEntity);
    EntitySetSparseID(rootEntity, sparseCursor);
    // swap first entity with root
    XSWAP(SparseData, set->sparseData[sparseCursor + colliderEntity], set->sparseData[sparseCursor]);
    SparseData* rootSparse  = &set->sparseData[sparseCursor];
    
    // unparent all entities
    for (s32 i = 1; i < numEntityAdded; i++)
    {
        SparseData* sparse = &set->sparseData[sparseCursor + i];
        SparseDataRemoveFromParent(set, sparse);
        sparse->parent = i; // set to root
    }

    rootSparse->subNodeCount = numEntityAdded - 1;
    rootSparse->subNodeOffset = numEntityAdded > 1u ? RenderSet_FindSubNodes(set, numEntityAdded - 1) : 0u;
    if (rootSparse->subNodeOffset == UINT32_MAX) { AX_WARN("subnode allocation failed foliage"); }
    else for (s32 i = 1; i < numEntityAdded; i++)
    {
        set->subNodes[rootSparse->subNodeOffset + i - 1] = i;
    }
    PhysicsCreateEntityBody(set->hookScene, rootEntity, data, type->params.colliderType);
    if (meshHull) b3DestroyHull(meshHull); // the shape keeps its own copy
}

// out: slot holding the key, or the empty slot where it belongs
static u32 BrokenSlot(u32 key)
{
    u32 slot = key & (T_BROKEN_CAPACITY - 1u);
    while (gFoliage.broken[slot] && gFoliage.broken[slot] != key)
        slot = (slot + 1u) & (T_BROKEN_CAPACITY - 1u);
    return slot;
}

static bool PlacementIsBroken(const tFoliagePlacement* placement)
{
    if (gFoliage.numBroken == 0u || gFoliage.types[placement->typeIndex].harvestTarget == HarvestTarget_None)
        return false;
    return gFoliage.broken[BrokenSlot(placement->key)] == placement->key;
}

// out: chunk slot of the object rooted at sparseIdx, NULL when it isn't a live foliage object
static const FoliageEntity* FindChunkEntry(int3 chunkMin, u32 sparseIdx, tChunk** outChunk)
{
    tChunk* chunk = tFindChunkByMin(chunkMin);
    for (u32 j = 0; chunk && j < chunk->foliageCount; j++)
    {
        if (chunk->foliageEntities[j].range.start != sparseIdx) continue;
        *outChunk = chunk;
        return &chunk->foliageEntities[j];
    }
    return NULL;
}

// the entity position is the placement point inside its chunk, moved by the mesh base lift
// (mostly into the chunk above), the surface snap offset and node offsets of the model. all are
// much smaller than a chunk, so the owner is the position's chunk or one of its neighbours
static const FoliageEntity* FindOwnerEntry(float3 position, u32 sparseIdx, tChunk** outChunk)
{
    static const s32 offsets[3] = { 0, -1, 1 }; // nearest guess first
    int3 base = { (s32)Floorf32(position.x / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS,
                  (s32)Floorf32(position.y / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS,
                  (s32)Floorf32(position.z / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS };
    for (u32 x = 0; x < 3; x++)
    for (u32 z = 0; z < 3; z++)
    for (u32 y = 0; y < 3; y++)
    {
        int3 min = { base.x + offsets[x] * T_CHUNK_CELLS,
                     base.y + offsets[y] * T_CHUNK_CELLS,
                     base.z + offsets[z] * T_CHUNK_CELLS };
        const FoliageEntity* foliage = FindChunkEntry(min, sparseIdx, outChunk);
        if (foliage) return foliage;
    }
    return NULL;
}

bool Foliage_FindInstance(u32 sparseIdx, FoliageInstance* out)
{
    const RenderSet* set = &gFoliage.scene.surfaceSet;
    if (sparseIdx >= set->maxEntities || set->sparseData[sparseIdx].id == INVALID_ENTITY) return false;

    const Entity* entity = &set->entities[set->sparseData[sparseIdx].id];
    tChunk* chunk;
    const FoliageEntity* foliage = FindOwnerEntry(EntityGetPos(entity), sparseIdx, &chunk);
    if (!foliage) return false;

    const FoliageType* type = &gFoliage.types[foliage->typeIndex];
    out->entity    = *entity;
    out->key       = foliage->key;
    out->target    = type->harvestTarget;
    out->debrisSet = type->debrisSet;
    out->bundleIdx = type->bundleSlot; // debris spawns through Scene_Spawn
    out->typeIndex = foliage->typeIndex;
    out->chunkMin  = chunk->min;
    out->sparseIdx = sparseIdx;
    out->berry     = Foliage_IsPicked(foliage->key) ? FoliageBerry_None : type->berry;
    out->ore       = type->ore;
    return true;
}

// the axe pieces of a tree variant are generated and baked on a worker thread, the first hit on a variant starts it.
// the main thread publishes them into the foliage scene once they are ready (Foliage_UpdateTreeCuts)
static s32 BuildTreeCutJob(void* userData)
{
    TreeCutJob* job = (TreeCutJob*)userData;
    Arena arena;
    ArenaInit(&arena, T_TREE_CUT_ARENA);
    TreeGen_SetThreadArena(&arena);
    ArenaScratch scratch;
    bool scratchOk = ArenaBeginScratch(&scratch, T_TREE_CUT_SCRATCH, "TreeCut");

    bool ok = GenerateTreeCut(&job->desc, job->name, &job->cut);
    TreeGen_SetThreadArena(NULL);
    ArenaFree(&arena);

    SceneBundle* bundles[T_TREE_CUT_BUNDLES] = { job->cut.tree, job->cut.log };
    static const char* suffix[T_TREE_CUT_BUNDLES] = { "Cut", "Log" };
    for (u32 i = 0; i < T_TREE_CUT_BUNDLES; i++)
    {
        job->staged[i] = false;
        if (!ok || !bundles[i]) { ok = false; continue; }
        char name[64];
        SDL_snprintf(name, sizeof(name), "%s%s", job->name, suffix[i]);
        BundleDesc desc = { .path = name, .runtime = bundles[i] };
        SceneBundleStage_Init(&job->stages[i], &desc);
        job->staged[i] = SceneBundleStage_Prepare(&job->stages[i]) != 0; // releases itself on failure
        ok = ok && job->staged[i];
    }

    if (scratchOk) ArenaEndScratch(&scratch);
    job->ok = ok;
    SDL_SetAtomicInt(&job->done, 1);
    return ok ? 1 : 0;
}

static void QueueTreeCutJob(u32 tree)
{
    TreeCutJob* job = &gFoliage.cutJobs[tree];
    job->desc = TreeDescOfVariant(tree);
    job->cut  = (TreeCutBundles){ 0 };
    job->ok   = false;
    SDL_strlcpy(job->name, treeNames[tree], sizeof(job->name));
    SDL_SetAtomicInt(&job->done, 0);
    gFoliage.cutState[tree] = T_CUT_PENDING;
}

// one worker builds the queued variants one after another, so only one generator arena is alive at a time.
// userData is the bit mask of the variants, a copy so later queues can't change what this worker does
static s32 BuildTreeCutBatch(void* userData)
{
    u32 mask = (u32)(uintptr_t)userData;
    for (u32 tree = 0; tree < T_TREE_SPECIES * T_TREE_VARIANTS; tree++)
        if (mask & (1u << tree)) BuildTreeCutJob(&gFoliage.cutJobs[tree]);
    return 1;
}

static void StartTreeCutJob(u32 tree)
{
    QueueTreeCutJob(tree);
    AsyncRun("TreeCut", BuildTreeCutBatch, NULL, (void*)(uintptr_t)(1u << tree));
}

// builds the axe pieces of every tree with a trunk in the background after loading, so the first hit already has them
static void PregenerateTreeCuts(void)
{
    STATIC_ASSERT(T_TREE_SPECIES * T_TREE_VARIANTS <= 32u, "variant mask is a u32");
    if (!gFoliage.firstTreeType) return;
    u32 mask = 0u;
    for (u32 tree = 0; tree < T_TREE_SPECIES * T_TREE_VARIANTS; tree++)
    {
        if (gFoliage.cutState[tree] != T_CUT_NONE) continue;
        if (gFoliage.types[gFoliage.firstTreeType + tree].harvestTarget != HarvestTarget_Wood) continue; // no trunk
        QueueTreeCutJob(tree);
        mask |= 1u << tree;
    }
    if (mask) AsyncRun("TreeCuts", BuildTreeCutBatch, NULL, (void*)(uintptr_t)mask);
}

// takes the finished pieces of a variant into the scene, or drops them when discard
static void FinishTreeCutJob(u32 tree, bool discard)
{
    TreeCutJob* job = &gFoliage.cutJobs[tree];
    Scene* scene = &gFoliage.scene;
    u32 bundleIdx[T_TREE_CUT_BUNDLES];
    bool ok = job->ok && !discard;
    for (u32 i = 0; i < T_TREE_CUT_BUNDLES; i++)
    {
        bundleIdx[i] = INVALID_BUNDLE;
        if (!job->staged[i]) continue;
        if (ok) bundleIdx[i] = Scene_PublishBundle(scene, &job->stages[i]);
        else Scene_AbortBundle(&job->stages[i]);
        ok = ok && bundleIdx[i] != INVALID_BUNDLE;
        job->staged[i] = false;
    }

    if (!ok)
    {
        for (u32 i = 0; i < T_TREE_CUT_BUNDLES; i++)
            if (bundleIdx[i] != INVALID_BUNDLE) Scene_RemoveBundle(scene, bundleIdx[i]);
        FreeTreeCut(&job->cut);
        gFoliage.cutState[tree] = discard ? T_CUT_NONE : T_CUT_FAILED;
        if (!discard) AX_WARN("tree cut meshes failed: %s", treeNames[tree]);
        return;
    }

    gFoliage.cutBundles[tree] = job->cut;
    const TreeCutInfo* cut = &job->cut.info;
    gFoliage.cutInfo[tree] = (FoliageTreeCut){
        .treeBundle    = bundleIdx[0],
        .logBundle     = bundleIdx[1],
        .bandLow       = cut->bandLow,
        .bandHigh      = cut->bandHigh,
        .axis          = cut->axis,
        .pivot         = cut->pivot,
        .radius        = cut->radius,
        .baseRadius    = gFoliage.types[gFoliage.firstTreeType + tree].params.colliderRadius,
        .topRadius     = cut->topRadius,
        .trunkLength   = cut->trunkLength,
        .upperHeight   = cut->upperHeight,
        .numStumpParts = cut->numStumpParts,
        .numPieceParts = cut->numPieceParts,
        .numUpperParts = cut->numUpperParts
    };
    scene->renderDataDirty = true;
    gFoliage.cutState[tree] = T_CUT_READY;
}

// blocks until the worker of the variant is done, only for reloads
static void WaitTreeCutJob(u32 tree)
{
    if (gFoliage.cutState[tree] != T_CUT_PENDING) return;
    while (!SDL_GetAtomicInt(&gFoliage.cutJobs[tree].done)) SDL_Delay(1);
}

void Foliage_UpdateTreeCuts(void)
{
    for (u32 tree = 0; tree < T_TREE_SPECIES * T_TREE_VARIANTS; tree++)
        if (gFoliage.cutState[tree] == T_CUT_PENDING && SDL_GetAtomicInt(&gFoliage.cutJobs[tree].done))
            FinishTreeCutJob(tree, false);
}

bool Foliage_GetTreeCut(const FoliageInstance* instance, FoliageTreeCut* out)
{
    u32 tree = instance->typeIndex - gFoliage.firstTreeType;
    if (!gFoliage.firstTreeType || instance->typeIndex < gFoliage.firstTreeType ||
        tree >= T_TREE_SPECIES * T_TREE_VARIANTS)
        return false;

    if (gFoliage.cutState[tree] == T_CUT_NONE) StartTreeCutJob(tree);
    if (gFoliage.cutState[tree] != T_CUT_READY) return false;
    *out = gFoliage.cutInfo[tree];
    return true;
}

bool Foliage_SetInstanceTransform(const FoliageInstance* instance, v128f position, v128f scale)
{
    tChunk* chunk;
    const FoliageEntity* foliage = FindChunkEntry(instance->chunkMin, instance->sparseIdx, &chunk);
    if (!foliage || foliage->key != instance->key) return false;

    RenderSet* set = &gFoliage.scene.surfaceSet;
    // harvestables are rocks (one entity) and trees (parts share one transform)
    for (u32 i = 0; i < foliage->range.count; i++)
    {
        Entity* entity = &set->entities[set->sparseData[foliage->range.start + i].id];
        EntitySetPositionV(entity, position);
        EntitySetScaleV(entity, scale);
    }
    gFoliage.scene.renderDataDirty = 1;
    return true;
}

void Foliage_RemoveInstance(const FoliageInstance* instance)
{
    tChunk* chunk;
    const FoliageEntity* foliage = FindChunkEntry(instance->chunkMin, instance->sparseIdx, &chunk);
    if (!foliage || foliage->key != instance->key) {
        AX_WARN("foliage instance is stale");
        return;
    }

    if (gFoliage.numBroken < T_BROKEN_CAPACITY - T_BROKEN_CAPACITY / 4u)
    {
        u32 slot = BrokenSlot(instance->key);
        gFoliage.numBroken += gFoliage.broken[slot] == 0u;
        gFoliage.broken[slot] = instance->key;
    }
    else AX_WARN("broken foliage list full, object will respawn");

    RenderSet* set = &gFoliage.scene.surfaceSet;
    u32 slotInChunk = (u32)(foliage - chunk->foliageEntities);
    RenderSet_RemoveEntityRangeStaged(set, foliage->range);
    RenderSet_CompactEntities(set);
    chunk->foliageEntities[slotInChunk] = chunk->foliageEntities[--chunk->foliageCount]; // unordered remove
    float3 position = EntityGetPos(&instance->entity);
    InvalidateGrassAround(position, position); // grass grows back
}

bool Foliage_IsBroken(u32 key) { return key && gFoliage.broken[BrokenSlot(key)] == key; }

bool Foliage_FindKey(u32 key, FoliageInstance* out)
{
    if (!key) return false;
    const u64* occupied = tGetOccupiedChunksBitset();
    for (u32 word = 0; word < T_CHUNK_BITSET_WORDS; word++)
    {
        for (u64 bits = occupied[word]; bits; bits &= bits - 1u)
        {
            tChunk* chunk = tGetChunkByIndex(word * 64u + (u32)TrailingZeroCount64(bits));
            for (u32 j = 0; chunk && j < chunk->foliageCount; j++)
                if (chunk->foliageEntities[j].key == key && Foliage_FindInstance(chunk->foliageEntities[j].range.start, out))
                    return true;
        }
    }
    return false;
}

bool Foliage_BreakKey(u32 key, float3* position)
{
    if (!key) return false;
    u32 slot = BrokenSlot(key);
    if (gFoliage.broken[slot] == key) return false;
    if (gFoliage.numBroken >= T_BROKEN_CAPACITY - T_BROKEN_CAPACITY / 4u) { AX_WARN("broken foliage list full"); return false; }

    // the live object, when its chunk is loaded. otherwise it is left out when the chunk builds its foliage
    FoliageInstance instance;
    if (!Foliage_FindKey(key, &instance))
    {
        gFoliage.broken[slot] = key;
        gFoliage.numBroken++;
        return false;
    }
    if (position) *position = EntityGetPos(&instance.entity);
    Foliage_RemoveInstance(&instance);
    return true;
}

u32 Foliage_GetBroken(u32* out, u32 capacity)
{
    u32 count = 0u;
    for (u32 i = 0; i < T_BROKEN_CAPACITY && count < capacity; i++)
        if (gFoliage.broken[i]) out[count++] = gFoliage.broken[i];
    return count;
}

void Foliage_SetBroken(const u32* keys, u32 count)
{
    MemSet(gFoliage.broken, 0, sizeof(gFoliage.broken));
    gFoliage.numBroken = 0u;
    for (u32 i = 0; i < count && gFoliage.numBroken < T_BROKEN_CAPACITY - T_BROKEN_CAPACITY / 4u; i++)
    {
        if (!keys[i]) continue;
        u32 slot = BrokenSlot(keys[i]);
        gFoliage.numBroken += gFoliage.broken[slot] == 0u;
        gFoliage.broken[slot] = keys[i];
    }
}

//------------------------------------------------------------------------
// berries that were picked, and what the player planted

#define T_BERRY_PART 1u // of a bush mesh: leaves, berries, impostor (GenerateTree)

static void ShowBerriesOf(Range range, const FoliageType* type, bool show)
{
    if (!type->berry || type->renderIdx == INVALID_BUNDLE) return;
    RenderSet* set = &gFoliage.scene.surfaceSet;
    u32 berries = set->bundlePrimRange[type->renderIdx].start + T_BERRY_PART;
    for (u32 i = 0; i < range.count; i++)
    {
        Entity* entity = &set->entities[set->sparseData[range.start + i].id];
        if (EntityGetPrimitiveID(entity) != berries) continue;
        u32 flags = EntityGetFlags(entity);
        EntitySetFlags(entity, (EntityFlags)(show ? flags & ~(u32)EntityFlags_Hidden : flags | EntityFlags_Hidden));
    }
    gFoliage.scene.renderDataDirty = 1;
}

bool Foliage_IsPicked(u32 key)
{
    for (u32 i = 0; i < gFoliage.numPicked; i++)
        if (gFoliage.picked[i] == key) return true;
    return false;
}

void Foliage_SetPicked(u32 key, bool picked)
{
    if (!key || Foliage_IsPicked(key) == picked) return;
    if (picked)
    {
        if (gFoliage.numPicked == FOLIAGE_MAX_PICKED) { AX_WARN("picked bush list full"); return; }
        gFoliage.picked[gFoliage.numPicked++] = key;
    }
    else for (u32 i = 0; i < gFoliage.numPicked; i++)
    {
        if (gFoliage.picked[i] != key) continue;
        gFoliage.picked[i] = gFoliage.picked[--gFoliage.numPicked];
        break;
    }
    FoliageInstance instance; // not loaded: the chunk looks at the list when it places its foliage
    tChunk* chunk;
    if (!Foliage_FindKey(key, &instance)) return;
    const FoliageEntity* foliage = FindChunkEntry(instance.chunkMin, instance.sparseIdx, &chunk);
    if (foliage) ShowBerriesOf(foliage->range, &gFoliage.types[foliage->typeIndex], !picked);
}

void Foliage_ClearPicked(void)
{
    while (gFoliage.numPicked) Foliage_SetPicked(gFoliage.picked[gFoliage.numPicked - 1u], false);
}

// foliage type of a plant, UINT32_MAX until the types are loaded
static u32 PlantType(u32 plant, u32 key)
{
    static const TreePreset presets[FoliagePlant_Count] = {
        TreePreset_Bush, TreePreset_Bush, TreePreset_Oak, TreePreset_Ash, TreePreset_Spruce
    };
    if (!sFoliageTypesLoaded || !gFoliage.firstTreeType || plant >= FoliagePlant_Count) return UINT32_MAX;
    u32 variant = key % T_TREE_VARIANTS;
    if (plant == FoliagePlant_BushRed || plant == FoliagePlant_BushBlue)
    {
        u32 berry = plant == FoliagePlant_BushRed ? FoliageBerry_Red : FoliageBerry_Blue;
        for (variant = 0u; variant < T_TREE_VARIANTS - 1u && bushBerry[variant] != berry;) variant++;
    }
    for (u32 species = 0; species < T_TREE_SPECIES; species++)
        if (treeSpecies[species] == presets[plant]) return gFoliage.firstTreeType + species * T_TREE_VARIANTS + variant;
    return UINT32_MAX;
}

u32 Foliage_PlantBundle(u32 plant, u32 key)
{
    u32 type = PlantType(plant, key);
    return type == UINT32_MAX ? INVALID_BUNDLE : gFoliage.types[type].bundleSlot;
}

void Foliage_ShowBerries(u32 firstSparse, u32 count, u32 plant, u32 key, bool show)
{
    u32 type = PlantType(plant, key);
    if (type != UINT32_MAX) ShowBerriesOf((Range){ firstSparse, count }, &gFoliage.types[type], show);
}

static int3 PlantedChunk(const FoliagePlanted* p)
{
    return (int3){ (s32)Floorf32(p->position.x / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS,
                   (s32)Floorf32(p->position.y / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS,
                   (s32)Floorf32(p->position.z / (f32)T_CHUNK_CELLS) * T_CHUNK_CELLS };
}

static void DirtyPlantedChunk(const FoliagePlanted* p)
{
    u32 type = PlantType(p->plant, p->key);
    tChunk* chunk = tFindChunkByMin(PlantedChunk(p));
    if (type == UINT32_MAX || !chunk || !chunk->foliageBuilt) return; // a new chunk places everything
    chunk->foliageDirtyGroups |= 1ull << (u32)gFoliage.types[type].params.groupIndex;
    tQueueFoliage(chunk);
}

static bool PlantedHas(const FoliagePlanted* list, u32 count, u32 key)
{
    for (u32 i = 0; i < count; i++)
        if (list[i].key == key) return true;
    return false;
}

void Foliage_SetPlanted(const FoliagePlanted* list, u32 count)
{
    if (count > FOLIAGE_MAX_PLANTED) { AX_WARN("too many plants: %u", count); count = FOLIAGE_MAX_PLANTED; }
    for (u32 i = 0; i < gFoliage.numPlanted; i++) // a broken one is already gone from the world
        if (!PlantedHas(list, count, gFoliage.planted[i].key) && !Foliage_IsBroken(gFoliage.planted[i].key))
            DirtyPlantedChunk(&gFoliage.planted[i]);
    for (u32 i = 0; i < count; i++)
        if (!PlantedHas(gFoliage.planted, gFoliage.numPlanted, list[i].key)) DirtyPlantedChunk(&list[i]);
    if (count) MemCopy(gFoliage.planted, list, count * sizeof(FoliagePlanted));
    gFoliage.numPlanted = count;
}

// the plants of a finished job's chunk join what the job placed. main thread, before the placements are added
static void AppendPlanted(tFoliageJob* job)
{
    for (u32 i = 0; i < gFoliage.numPlanted; i++)
    {
        const FoliagePlanted* p = &gFoliage.planted[i];
        int3 min = PlantedChunk(p);
        if (min.x != job->chunkMin.x || min.y != job->chunkMin.y || min.z != job->chunkMin.z) continue;
        u32 typeIndex = PlantType(p->plant, p->key);
        if (typeIndex == UINT32_MAX) continue;
        const FoliageType* type = &gFoliage.types[typeIndex];
        bool placed = job->placeAllEnabled || BitsetGet(&job->changedGroups, (u32)type->params.groupIndex);
        if (!placed || !type->params.enabled || type->renderIdx == INVALID_BUNDLE) continue;
        if (job->count >= T_FOLIAGE_MAX_PER_CHUNK) { AX_WARN("no room for a plant in its chunk"); return; }

        f32 ground = p->position.y; // it may have been dug since
        TD_GroundHeight(p->position.x, p->position.z, p->position.y + 2.0f, 10.0f, &ground);
        float3 local = { p->position.x - (f32)min.x,
                         Clampf32(ground - T_FOLIAGE_GROUND_SNAP_OFFSET - (f32)min.y, 0.0f, (f32)T_CHUNK_CELLS),
                         p->position.z - (f32)min.z };
        tFoliagePlacement* placement = &job->placements[job->count++];
        placement->localPos  = Pack16x4Fixed(Vec3Load(&local.x), (f32)T_CHUNK_CELLS);
        placement->rotation  = PackQuaternionS16NormRet(CreateFoliageRotation(F3Up(), p->yaw, type->normalAlign));
        placement->scale     = 1.0f;
        placement->typeIndex = typeIndex;
        placement->key       = p->key;
    }
}

//------------------------------------------------------------------------
// objects follow the ground while it is sculpted

#define T_SNAP_MAX 192u // the largest dig reaches 11 m

typedef struct FoliageSnap_ { tChunk* chunk; u32 slot; float3 at; f32 ground; } FoliageSnap;
static FoliageSnap sSnaps[T_SNAP_MAX];
static u32 sNumSnaps;

// call before an edit: remembers the ground under every object the brush can reach
void Foliage_SnapBegin(float3 center, f32 radius)
{
    sNumSnaps = 0u;
    if (!sFoliageTypesLoaded) return;
    const RenderSet* set = &gFoliage.scene.surfaceSet;
    const f32 reach = radius + 1.0f, size = (f32)T_CHUNK_CELLS;
    const u64* occupied = tGetOccupiedChunksBitset();
    for (u32 word = 0; word < T_CHUNK_BITSET_WORDS; word++)
    for (u64 bits = occupied[word]; bits; bits &= bits - 1u)
    {
        tChunk* chunk = tGetChunkByIndex(word * 64u + (u32)TrailingZeroCount64(bits));
        if (!chunk || !chunk->foliageCount) continue;
        // an object that snapped before may stand below or above its chunk
        if ((f32)chunk->min.x > center.x + reach || (f32)chunk->min.x + size < center.x - reach ||
            (f32)chunk->min.z > center.z + reach || (f32)chunk->min.z + size < center.z - reach ||
            (f32)chunk->min.y > center.y + size  || (f32)chunk->min.y + size < center.y - size) continue;

        for (u32 j = 0; j < chunk->foliageCount; j++)
        {
            const FoliageEntity* foliage = &chunk->foliageEntities[j];
            const Entity* entity = &set->entities[set->sparseData[foliage->range.start].id];
            float3 position = EntityGetPos(entity);
            f32 dx = position.x - center.x, dz = position.z - center.z;
            if (dx * dx + dz * dz > reach * reach) continue;
            position.y += gFoliage.types[foliage->typeIndex].localBaseY * EntityGetScale(entity).x;
            f32 ground;
            if (!TD_GroundHeight(position.x, position.z, position.y + 2.0f, 10.0f, &ground)) continue;
            if (sNumSnaps == T_SNAP_MAX) { AX_WARN("too many objects under one brush"); return; }
            sSnaps[sNumSnaps++] = (FoliageSnap){ chunk, j, position, ground };
        }
    }
}

// call after the edit: moves them and their colliders by as much as the ground moved
void Foliage_SnapEnd(void)
{
    RenderSet* set = &gFoliage.scene.surfaceSet;
    for (u32 i = 0; i < sNumSnaps; i++)
    {
        const FoliageSnap* snap = &sSnaps[i];
        f32 ground;
        if (!TD_GroundHeight(snap->at.x, snap->at.z, snap->at.y + 2.0f, 10.0f, &ground)) continue;
        f32 moved = ground - snap->ground;
        if (Absf32(moved) < 0.001f) continue;

        Range range = snap->chunk->foliageEntities[snap->slot].range;
        for (u32 e = 0; e < range.count; e++)
        {
            Entity* entity = &set->entities[set->sparseData[range.start + e].id];
            float3 position = EntityGetPos(entity);
            EntitySetPositionV(entity, VecSetR(position.x, position.y + moved, position.z, 0.0f));
        }
        b3BodyId body = gFoliage.scene.physics.bodies[range.start];
        if (B3_IS_NON_NULL(body))
        {
            b3Vec3 position = b3Body_GetPosition(body);
            position.y += moved;
            b3Body_SetTransform(body, position, b3Body_GetRotation(body));
        }
        gFoliage.scene.renderDataDirty = 1;
    }
    sNumSnaps = 0u;
}

// Runs once per batch, after all of its jobs are done.
// Bulk-adds dirty placements via BatchLeaveSpacePrimitives + AddBundleAsScene.
static void IntegrateFinishedFoliage(u32 scheduledCount)
{
    if (scheduledCount == 0u) return;

    RenderSet* set = &gFoliage.scene.surfaceSet;
    tChunk** resolvedChunks = ArenaAllocGlobal(scheduledCount * sizeof(tChunk*));
    u32* primitiveCounts = ArenaAllocGlobal(set->numGroups * sizeof(u32));
    u32 totalEntityAdded = 0;
    u32 totalEntityRemoved = 0;
    MemSet32((s32*)primitiveCounts, 0, set->numGroups);

    ProfilerBegin(CpuZone_FoliageRemove);
    for (u32 i = 0; i < scheduledCount; i++)
    {
        tFoliageJob* job = &gFoliage.jobs[i];
        tChunk* chunk = tFindChunkByMin(job->chunkMin);
        // evicted while the job ran, even if streamed in again (a fresh chunk is not built yet)
        if (chunk && !chunk->foliageBuilt) chunk = NULL;
        resolvedChunks[i] = chunk;
        if (!chunk) continue;
        AppendPlanted(job);
        chunk->foliagePlaced = true; // grass runs after this function, and also goes on when the add below fails
        // remove invalidated foliages only
        for (s32 j = 0; j < chunk->foliageCount; j++)
        {
            FoliageEntity foliage = chunk->foliageEntities[j];
            FoliageType* type = &gFoliage.types[foliage.typeIndex];
            bool removed = type->params.enabled == false;
            if (removed || BitsetGet(&job->changedGroups, type->params.groupIndex))
            {
                chunk->foliageEntities[j--] = chunk->foliageEntities[--chunk->foliageCount]; // unordered remove
                RenderSet_RemoveEntityRangeStaged(set, foliage.range);
                totalEntityRemoved += foliage.range.count;
            }
        }

        for (u32 p = 0; p < job->count; p++)
        {
            if (PlacementIsBroken(&job->placements[p])) continue;
            FoliageType* type = &gFoliage.types[job->placements[p].typeIndex];
            totalEntityAdded += CountNumEntities(set, type->renderIdx, 1, primitiveCounts, false);
        }
    }

    if (totalEntityRemoved)
    {
        RenderSet_CompactEntities(set);
        gFoliage.scene.renderDataDirty = true;
    }
    ProfilerEnd(CpuZone_FoliageRemove);

    if (!BitsetHasAtLeastEmptyBits(set->sparseSlots, set->maxEntities, totalEntityAdded)) {
        AX_WARN("popcount: %d", BitsetPopCount(set->sparseSlots, set->maxEntities));
        AX_WARN("terrain sparse id alloc failed!");
        ArenaPopGlobal(set->numGroups * sizeof(u32)); /* primitiveCounts */ 
        ArenaPopGlobal(scheduledCount * sizeof(tChunk*)); /* resolvedChunks */ 
        return;
    }
  
    ProfilerBegin(CpuZone_FoliageMakeSpace);
    BatchLeaveSpacePrimitives(set, 0, set->numGroups, primitiveCounts, totalEntityAdded);
    ProfilerEnd(CpuZone_FoliageMakeSpace);

    ProfilerBegin(CpuZone_FoliageAdd);
    for (u32 i = 0; i < scheduledCount; i++)
    {
        tChunk* chunk = resolvedChunks[i];
        if (!chunk) continue;
        tFoliageJob* job = &gFoliage.jobs[i];

        for (u32 p = 0; p < job->count; p++)
        {
            const tFoliagePlacement* placement = &job->placements[p];
            if (PlacementIsBroken(placement)) continue;
            FoliageType* type = &gFoliage.types[placement->typeIndex];

            float3 worldPos = F3Add(ToFloat3(job->chunkMin), Vec3Get(Unpack16x4Fixed(placement->localPos, (f32)T_CHUNK_CELLS)));
            f32 finalScale = type->params.size * placement->scale;
            f32 rise = type->localBaseY * finalScale;
            worldPos.y -= rise;

            Entity e = {0};
            e.position = VecSetR(worldPos.x, worldPos.y, worldPos.z, 0.0f);
            e.rotation = placement->rotation;
            e.scale    = EntityPackUniformWorldScale(finalScale);

            u32 sparseCursor = RenderSet_AllocateSparseIDRange(set, type->numEntities);
            if (AX_UNLIKELY(sparseCursor == INVALID_ENTITY)) break;
            u32 numEntityAdded = AddBundleAsScene(set, type->renderIdx, sparseCursor, &e, false);
            if (!chunk->foliageEntities) chunk->foliageEntities = AllocTLSFArray(FoliageEntity, T_FOLIAGE_MAX_PER_CHUNK);
            chunk->foliageEntities[chunk->foliageCount++] = (FoliageEntity){
                (Range){ sparseCursor, numEntityAdded},
                placement->typeIndex,
                placement->key
            };
            if (type->berry && Foliage_IsPicked(placement->key))
                ShowBerriesOf((Range){ sparseCursor, numEntityAdded }, type, false);

            ProfilerBegin(CpuZone_FoliageCollider);
            SetFolliageCollider(type, numEntityAdded, set, sparseCursor, rise);
            ProfilerEnd(CpuZone_FoliageCollider);
        }
        float3 mn = ToFloat3(chunk->min);
        InvalidateGrassAround(mn, F3Add(mn, (float3){ T_CHUNK_CELLS, T_CHUNK_CELLS, T_CHUNK_CELLS }));
    }
    ProfilerEnd(CpuZone_FoliageAdd);
    ArenaPopGlobal(set->numGroups * sizeof(u32)); // primitiveCounts
    ArenaPopGlobal(scheduledCount * sizeof(tChunk*)); /* resolvedChunks */ 
    ProfilerBegin(CpuZone_FoliageValidate);
    RenderSet_Validate(set, "omassey");
    ProfilerEnd(CpuZone_FoliageValidate);
    gFoliage.scene.renderDataDirty = true;
}

void Foliage_Update(void)
{
    if (!sFoliageTypesLoaded)
    {
#ifdef IS_WEB
        if (!FileExist(FOLIAGE_STREAM_MARKER)) return; // placing now would mark the chunks built with nothing
        Foliage_LoadTypes();
#else
        return;
#endif
    }
    JobSystem* js = tGetTerrainJobSystem();
    if (!js) return;
    const u64* occupied = tGetOccupiedChunksBitset();

    // hand param changes to the resident chunks, so none is lost while a batch is in flight
    if (gFoliage.changedGroups != 0ull)
    {
        IterateSetBits(occupied, T_CHUNK_BITSET_WORDS * 64,
        {
            tChunk* chunk = tGetChunkByIndex(bitId);
            if (chunk && chunk->foliageBuilt) { chunk->foliageDirtyGroups |= gFoliage.changedGroups; tQueueFoliage(chunk); }
        });
        gFoliage.changedGroups = 0ull;
    }

    // JobSystem_WaitPriority would also wait for every terrain and grass job, so only poll
    for (u32 i = 0; i < gFoliage.numPending; i++)
        if (!JobSystem_IsJobDone(js, gFoliage.jobs[i].handle)) return;

    IntegrateFinishedFoliage(gFoliage.numPending);
    gFoliage.numPending = 0u;

    // only chunks that became ready or were dirtied since their last visit (tQueueFoliage)
    u64* queue = tFoliageQueue();
    for (u32 word = 0; word < T_CHUNK_BITSET_WORDS && gFoliage.numPending < T_FOLIAGE_BATCH; word++)
    for (u64 bits = queue[word]; bits && gFoliage.numPending < T_FOLIAGE_BATCH; bits &= bits - 1u)
    {
        u32 index = word * 64u + (u32)TrailingZeroCount64(bits);
        tChunk* chunk = tGetChunkByIndex(index);
        bool waiting = chunk->buildState == CHUNK_READY && chunk->mesh.vertices.heapPtr &&
                       chunk->density && // no cached density grid yet, nothing to sample
                       (!chunk->foliageBuilt || chunk->foliageDirtyGroups != 0ull);
        if (waiting)
        {
            // the job system is full, stays queued
            if (!ScheduleFoliageJob(js, &gFoliage.jobs[gFoliage.numPending], chunk)) return;
            gFoliage.numPending++;
        }
        BitsetReset(queue, (s32)index); // a chunk that was not ready comes back when it is
    }
}

