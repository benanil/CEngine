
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


#if defined(__cplusplus)
}
#endif

#endif // ASSET_MANAGER_H
