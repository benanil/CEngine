
#ifndef ASSET_MANAGER_H
#define ASSET_MANAGER_H

// game build doesn't have astc encoder, ufbx, dxt encoder. 
// because we are only decoding when we release the game
// if true, reduces exe size and you will have faster compile times.
// also it uses zstddeclib instead of entire zstd. (only decompression in game builds) go to CMakeLists.txt for more details
#if defined(__ANDROID__)
    #define AX_GAME_BUILD 1
#else
    #define AX_GAME_BUILD 0 /* make zero for editor build */
#endif
#define ROCK_MAX_PIECES 64u

#include "Graphics.h"
#include "Async.h"
#include "Include/Memory.h"

#if defined(__cplusplus)
extern "C" {
#endif

// MeshBuilder.c
typedef struct MeshBuilder_
{
    float3* positions;
    float2* texCoords;
    float3* normals;
    v128f*  tangents;
    u32*    indices;
    const char* name;

    SceneBundle*   bundle;
    APrimitive*    primitive;
    Pow2Allocator* alloc;
} MeshBuilder;

typedef struct RockDesc_
{
    f32 radius;
    f32 roughness;
    f32 frequency;
    f32 fractureWarp;
    f32 persistence;
    f32 lacunarity;
    s32 octaves;
    u32 resolution;
    u32 pieceCount;
    u32 seed;
    float3 stretch;  // per axis scale, any zero axis picks a seed based random one
    u32 cuts;        // random flat planes shaving the surface, faceted rock
    f32 cutDepth;    // plane distance as a fraction of radius, lower cuts deeper
    f32 taper;       // 0..1, how much narrower the top is than the base, heavy bottom
    f32 baseCut;     // 0..1, flat base height as a fraction of the half height, 1 = no flat base
} RockDesc;

typedef struct RockMeshes_
{
    MeshBuilder visual;
    MeshBuilder pieces[ROCK_MAX_PIECES]; // primitives of one shared bundle, pieces[0].bundle
    u32         pieceCount;
} RockMeshes;

typedef enum MeshType_
{
    MeshType_Default   , // imported from fbx, gltf, obj and saved with abm
    MeshType_Runtime   , // generated runtime
    // unit meshes
    MeshType_Sphere    ,
    MeshType_Cylinder  ,
    MeshType_Cone      ,
    MeshType_Grid      ,
    MeshType_Cube      ,
    MeshType_Capsule
} MeshType;

s32  LoadFBX(const char* path, SceneBundle* fbxScene, f32 scale);
s32  LoadOBJ(const char* path, SceneBundle* objScene, f32 scale);

// Parse a source mesh file (.gltf/.glb/.fbx/.obj) into an intermediate SceneBundle by extension.
s32 ImportBundle(const char* path, SceneBundle* scene, f32 scale);

/* Binary asset cache */
s32 SaveGLTFBinary(const SceneBundle* gltf, const char* path);

s32 LoadSceneBundleBinary(const char* path, SceneBundle* gltf, void** outVertexHeapPtr, void** outIndexHeapPtr);

s32 LoadBundleMeshCached(const char* path, SceneBundle* bundle, void** outVertexHeapPtr, void** outIndexHeapPtr, bool* outBaked);

// ABM = AX binary mesh
u8 IsABMLastVersion(const char* path);
u8 IsMeshPath(const char* path);

/* Mesh baking */
// returns 0 on not enough memory
s32 BakeSceneMeshesAndAnimations(SceneBundle* gltf, void** outVertexHeapPtr, void** outIndexHeapPtr);

/* Animation baking */
void BakeGLTFAnimations(SceneBundle* gltf);

void CreateVerticesIndicesSkined(SceneBundle* gltf);

/* Texture/image cache */
u8 IsTextureLastVersion(const char* path);

void SaveSceneImages(SceneBundle* scene, const char* savePath, bool deleteRemaining);

void SaveSceneImagesAsync(SceneBundle* scene, const char* savePath, bool deleteRemaining, AsyncCallback callback);



// MeshBuilder b = MeshBuilder_Create(numVertex, numIndex);
// set vertices, set indices -> Scene_AddRuntimeBundle -> Scene_Spawn
// cache the b.result and use it later
MeshBuilder MeshBuilder_Create(s32 numVertex, s32 numIndex, const char* name);
// one bundle, one mesh, numParts primitives sharing allocator and material slots
void MeshBuilder_CreateParts(MeshBuilder* parts, u32 numParts, const u32* numVertex, const u32* numIndex, const char* name);
SceneBundle* GenerateSphere(float radius, u32 ringCount, u32 sliceCount);
SceneBundle* GenerateCylinder(float radius, float height, u32 sliceCount);
SceneBundle* GenerateCone(float height, float radius, u32 sliceCount);
SceneBundle* GenerateGrid(float segmentSize, u32 verticalCount, u32 horizontalCount);
SceneBundle* GenerateCube(float size);
SceneBundle* GenerateCapsule(float radius, float height, u32 sliceCount);

SceneBundle* GetUnitSphere(); // cached 1mt 16 ring sphere
SceneBundle* GetUnitCylinder();
SceneBundle* GetUnitCone(); // cached 1mt 16 ring cone
SceneBundle* GetUnitGrid();
SceneBundle* GetUnitCube();
SceneBundle* GetUnitCapsule();

MeshType IsBundlePrimitive(SceneBundle* bundle);
SceneBundle* GetUnitPrimitive(MeshType type);
const char* GetPrimitiveName(MeshType type);

RockDesc RockDescDefault(void);

RockMeshes GenerateRock(const RockDesc* desc);

// TreeGen.c
#define TREE_MAX_LEVELS       3u
#define TREE_MAX_CURVE_POINTS 3u

typedef struct TreeCurvePoint_ { f32 x, y, leftTangent, rightTangent; } TreeCurvePoint;

// no points means 1 everywhere
typedef struct TreeCurve_
{
    u32 numPoints;
    TreeCurvePoint points[TREE_MAX_CURVE_POINTS];
} TreeCurve;

typedef struct TreeBranchLevel_
{
    u32  count;        // branches per parent
    bool terminal;     // one more branch continuing the parent tip
    f32  start, end;   // range along the parent, 0..1
    f32  angle;        // degrees from the parent
    f32  length;       // fraction of the parent length
    f32  radius;       // fraction of the parent radius
    u32  segments;
    f32  gnarl;        // random bending
    f32  upForce;      // negative bends down
    f32  brokenChance;
    TreeCurve lengthCurve; // length multiplier by position on the parent
} TreeBranchLevel;

typedef struct TreeTrunkDesc_
{
    u32 quality;  // 6 * quality sides, 3 * quality rings
    u32 amount;
    f32 spread;
    f32 height;
    f32 radiusBottom, radiusTop;
    f32 lean, wobble;
    f32 flare, flareHeight, flareLobes;
    f32 sinkDepth;
} TreeTrunkDesc;

typedef struct TreeFoliageDesc_
{
    u32    texture;  // TreeLeafTexture_*, index of TreeLeafTextureNames
    f32    width;    // card width multiplier on the texture aspect
    u32    count;    // leaves per branch of the last level
    bool   tipLeaf;
    bool   crossed;  // second card at 90 degrees
    f32    size, sizeVariance, lengthInfluence;
    f32    start, angle, gravity;
    f32    canopyNormals, innerAO;
    float3 offset;
    TreeCurve sizeCurve;
} TreeFoliageDesc;

typedef struct TreeDesc_
{
    u32  seed;
    f32  scale;      // uniform size of the whole tree
    f32  barkColor[3]; // linear tint of the bark texture, each seed varies it
    u32  barkTexture;  // index of TreeBarkTextureNames
    u32  berryColor;   // rgba8 of the berries in the foliage, 0 grows none
    bool createTrunk;
    bool hasRoots;
    u32  numLevels;
    TreeTrunkDesc   trunk;
    TreeBranchLevel levels[TREE_MAX_LEVELS];
    TreeBranchLevel roots;
    TreeFoliageDesc foliage;
} TreeDesc;

typedef enum TreePreset_
{
    TreePreset_Oak,
    TreePreset_Ash,
    TreePreset_Pine,
    TreePreset_Bush,
    TreePreset_Spruce,
    TreePreset_Willow,
    TreePreset_Cherry,
    TreePreset_Laurel,
    TreePreset_Fern,
    TreePreset_Count
} TreePreset;

#define TREE_NUM_BARK_TEXTURES 3u
extern const char* TreeBarkTextureNames[TREE_NUM_BARK_TEXTURES];
#define TREE_NUM_LEAF_TEXTURES 7u
extern const char* TreeLeafTextureNames[TREE_NUM_LEAF_TEXTURES];

TreeDesc TreeDescPreset(TreePreset preset);
const char* TreePresetName(TreePreset preset);
// saved description of the preset (Assets/Foliage/CosmoTree/<name>.tree), the built in one when not saved
TreeDesc TreeDescLoad(TreePreset preset);
bool TreeDescSave(TreePreset preset, const TreeDesc* desc);
void TreeDescRemove(TreePreset preset);
// frees a generated bundle, only after every scene released it
void FreeRuntimeBundle(SceneBundle* bundle);
// bark primitive (when createTrunk) and leaf card primitive with authored lods. NULL on empty tree
SceneBundle* GenerateTree(const TreeDesc* desc, const char* name);

// a tree under the axe, world units at scale 1: a stump, a band of TREE_CUT_PIECES wedges around the cut that the
// hits knock out, and the rest of the tree. one bundle holds all of them, in this order:
// stump parts, piece parts (numPieceParts per piece), upper parts. every part keeps the origin of the tree
#define TREE_CUT_HEIGHT   2.0f  // meters above the ground the middle of the band is at, shoulder height
#define TREE_CUT_BAND     0.16f // meters, height of the band
#define TREE_CUT_PIECES   8u

typedef struct TreeCutInfo_
{
    f32    bandLow, bandHigh; // band edges at the axis, above the base
    float3 axis;          // trunk axis in the middle of the band
    float3 pivot;         // axis at the upper band edge, the rest of the tree tips over it
    f32    radius;        // trunk radius at the band
    f32    topRadius;
    f32    trunkLength;   // trunk length above the band
    f32    upperHeight;   // from the pivot to the top of the tree
    u32    numStumpParts;
    u32    numPieceParts; // per piece
    u32    numUpperParts;
} TreeCutInfo;

typedef struct TreeCutBundles_
{
    SceneBundle* tree; // stump, pieces and the rest, see TreeCutInfo
    SceneBundle* log;  // unit cylinder along y, scaled per log
    TreeCutInfo  info;
} TreeCutBundles;

// PropGen.c: props built from textures the project already has, free with FreeRuntimeBundle
// dead wood lying on the ground, its origin is at the middle of the underside and it lies along x
typedef enum Deadwood_
{
    Deadwood_Log,
    Deadwood_Driftwood,
    Deadwood_Count
} Deadwood;
SceneBundle* GenerateDeadwood(u32 kind);
// plants of the desert biome, origin on the ground, world units
typedef enum DesertPlant_
{
    DesertPlant_Saguaro,
    DesertPlant_SaguaroTall,
    DesertPlant_Barrel,
    DesertPlant_DeadTree,
    DesertPlant_DryShrub,
    DesertPlant_Count
} DesertPlant;
SceneBundle* GenerateDesertPlant(u32 kind);
#define CACTUS_MAX_PIECES 16u
// what a hit cactus breaks into, a primitive per piece. outPieces holds CACTUS_MAX_PIECES, the first outSkinCount
// pieces are skin and the rest flesh. NULL for a plant that is not a cactus
SceneBundle* GenerateCactusPieces(u32 kind, MeshBuilder* outPieces, u32* outCount, u32* outSkinCount);
SceneBundle* GenerateTorch(void);
SceneBundle* GenerateCampfire(void);
// small things that lie in the world and can be picked up
typedef enum ItemProp_
{
    ItemProp_Stone, ItemProp_Stick, ItemProp_Branch, ItemProp_Wood, ItemProp_Clay, ItemProp_Berries, ItemProp_Fiber,
    ItemProp_Sack, // anything without a model of its own
    ItemProp_CarrotPlant, ItemProp_PotatoPlant, ItemProp_BeetPlant, ItemProp_PumpkinPlant, // standing in the green land, picked by hand
    ItemProp_Count
} ItemProp;
SceneBundle* GenerateItemProp(u32 prop);

// false for trees without a trunk. the bundles still need to be added to a scene
bool GenerateTreeCut(const TreeDesc* desc, const char* name, TreeCutBundles* out);
void FreeTreeCut(TreeCutBundles* cut);

// scratch arena of the tree generator on the calling thread, NULL is the global arena. a worker thread that
// generates trees has to set its own, about 64 MB for a cut
void TreeGen_SetThreadArena(Arena* arena);


#if defined(__cplusplus)
}
#endif

#endif // ASSET_MANAGER_H
