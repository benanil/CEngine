// internals shared by the tree generator files: TreeGen.c (skeleton, bark, leaves), TreeImpostor.c, TreeCut.c
#ifndef TREE_GEN_INTERNAL_H
#define TREE_GEN_INTERNAL_H

#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Color.h"

#define TREE_MAX_BRANCHES      1024u
#define TREE_MAX_POINTS        24u     // trunk: 3 * quality + 1, branch: segments + 1
#define TREE_MAX_TUBE_POINTS   96u     // branch plus its chain of terminal branches
#define TREE_MAX_PART_VERTICES (1u << 17)
#define TREE_MAX_PART_INDICES  (TREE_MAX_PART_VERTICES * 3u)
#define TREE_FLARE_RINGS       4u
#define TREE_MAX_PARTS         4u      // bark, leaves, berries, impostor
// lods switch like a mesh of this many indices: lod 1 around 45 m, the impostor around 90 m
#define TREE_LOD_REFERENCE     12000u
#define TREE_LEAF_KEEP         0.4f    // leaves kept on lod 1
#define TREE_IMPOSTOR_VIEWS    3u      // crossed planes, 60 degrees apart
#define TREE_IMPOSTOR_SIZE     256u    // texels of one view
#define TREE_GOLDEN_ANGLE      2.39996323f
#define TREE_GOLDEN_CONJUGATE  0.61803399f
#define TREE_ASSET_DIR         "Assets/Foliage/CosmoTree/"
#define TREE_DEFAULT_SCALE     4.0f
#define TREE_FILE_VERSION      3u

typedef struct TreeBranch_
{
    float3 points[TREE_MAX_POINTS];
    f32    radii[TREE_MAX_POINTS];
    u32    numPoints;
    u32    seed;
    u32    level;
    s32    terminal; // branch continuing this one from its tip, -1 none
    bool   isTerminal;
    bool   isBroken;
} TreeBranch;

typedef struct TreeSkeleton_
{
    TreeBranch* branches; // trunks first, then branch levels, then roots
    u32 numBranches;
    u32 numTrunks;
    u32 numCrown;         // trunks + branches, roots excluded
} TreeSkeleton;

typedef struct TreePart_
{
    float3* positions;
    float3* normals;
    float3* tangents; // NULL for leaf cards, they have no normal map
    float2* texCoords;
    u32*    colors; // rgba8, NULL for bark
    u32*    indices;
    u32     numVertices;
    u32     numIndices;
    u32     maxVertices;
    u32     maxIndices;
    u32     lodIndices[MESH_LOD_COUNT];
} TreePart;

// scratch memory of the generator, the global arena unless the thread set its own (TreeGen_SetThreadArena)
Arena* TreeArena(void);
#define TreeAlloc(size) ArenaAllocAlign(TreeArena(), (size), DEFAULT_ALIGN)

void AllocPartSized(TreePart* part, bool colored, u32 maxVertices, u32 maxIndices);
void AllocPart(TreePart* part, bool colored);
// stands in for an empty lod, zero index counts upset the bvh and the validation
void AppendDegenerate(TreePart* part);
void AppendQuadIndices(TreePart* part, u32 first);
void GrowSkeleton(TreeSkeleton* skeleton, const TreeDesc* desc);
// lod 0 is the full skeleton, lod 1 drops sides, the last lod is the impostor
void BuildBark(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc);
void BuildLeaves(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc);
// bounds of every vertex of the parts, zero when they are empty
void PartBounds(const TreePart* parts, u32 numParts, float3* outMin, float3* outMax);
void PartBoundsV(const TreePart* parts, u32 numParts, v128f* outMin, v128f* outMax);
// every part gets the same bounds from two unused vertices, so the parts switch lods at the same distance
void ShareBounds(TreePart* parts, u32 numParts, float3 mn, float3 mx);
// indices hold all lods back to back, MeshBake slices them (AAttribType_AUTHORED_LODS)
void CopyPart(MeshBuilder* out, const TreePart* part, f32 scale);
u32  AddBarkMaterial(SceneBundle* bundle, const TreeDesc* desc);
u32  AddLeafMaterial(SceneBundle* bundle, const TreeDesc* desc);

// TreeImpostor.c: the crossed planes of the impostor part
void BuildImpostor(TreePart* impostor, const TreePart* leaves, float3 mn, float3 mx);
// their color and normal atlas, baked when out of date. bark may be NULL
void BakeImpostorTextures(SceneBundle* bundle, const char* name, const TreePart* bark, const char* barkPath,
                          const char* barkNormalPath, u32 barkTint, const TreePart* leaves, const char* leafPath,
                          float3 mn, float3 mx, TextureRef* outColor, TextureRef* outNormal);

#endif // TREE_GEN_INTERNAL_H
