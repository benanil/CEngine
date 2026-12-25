#include "Include/AssetManager.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "Include/FileSystem.h"
#include "Math/Matrix.h"
#include "Math/Color.h"
#include "Math/Bitpack.h"
#include "Extern/meshoptimizer/src/meshoptimizer.h"
#include "MeshTangentGen.h"
#include <box3d/box3d.h>

#define HULL_LOD_MAX_VERTICES 32
// below this many triangles a lod saves nothing, keep lod 0
#define LOD_MIN_TRIANGLES 64
// triangles * extent^2 / surface area: cube ~2, 150 tri sphere ~48, scanned meshes in the thousands.
// below this the mesh is already optimized, every collapse removes real shape
#define LOD_LOW_DENSITY 64.0f
// low density meshes only collapse (near) flat regions
#define LOD_LOW_DENSITY_ERROR_SCALE 0.01f
// a lod that keeps more than this fraction of the previous lod's indices isn't worth its memory
#define LOD_MIN_REDUCTION 0.85f


static void JointsForPrimitive(APrimitive* primitive, ASkinedVertex* currVertex)
{
    const u8* joints = (const u8*)primitive->Attributes[AAttribIdx_JOINTS];
    s32 jointSize    = GraphicsTypeToSize(primitive->jointType);
    s32 jointCount   = primitive->jointCount;
    s32 jointStride  = primitive->jointStride ? primitive->jointStride : jointSize * jointCount;

    if (joints == NULL || jointSize <= 0 || jointCount <= 0 || jointStride < jointSize * jointCount)
    {
        AX_LOG("no joints in skinned mesh renderer");
        for (s32 j = 0; j < primitive->numVertices; j++)
            currVertex[j].joints = 0;
        return;
    }

    for (s32 j = 0; j < primitive->numVertices; j++)
    {
        // Some accessors are tightly packed and report stride 0; always address vertices by the resolved stride.
        const u8* vertexJoints = joints + (size_t)j * (size_t)jointStride;
        u32 packedJoints = 0u;
        for (s32 k = 0, shift = 0; k < jointCount && k < 4; k++)
        {
            u32 jointIndex = 0;
            SmallMemCpy(&jointIndex, vertexJoints + (size_t)k * (size_t)jointSize, jointSize);
            ASSERT(jointIndex < 255u && "index has to be smaller than 255");
            packedJoints |= jointIndex << shift;
            shift  += 8;
        }
        currVertex[j].joints = packedJoints;
    }
}

static void WeightsForPrimitive(APrimitive* primitive, ASkinedVertex* currVertex)
{
    const u8* weights = (const u8*)primitive->Attributes[AAttribIdx_WEIGHTS];
    s32 weightSize   = GraphicsTypeToSize(primitive->weightType);
    s32 weightCount  = primitive->jointCount;
    s32 weightStride = primitive->weightStride ? primitive->weightStride : weightSize * weightCount;

    if (weights == NULL || weightSize <= 0 || weightCount <= 0 || weightStride < weightSize * weightCount)
    {
        AX_LOG("no joints in primitive");
        for (s32 j = 0; j < primitive->numVertices; j++)
            currVertex[j].weights = 1023;
        return;
    }

    if (weightSize == 4)
    {
        for (s32 j = 0; j < primitive->numVertices; j++)
        {
            // Read from the current vertex, not by advancing a shared pointer; float VEC4 weights are 16 bytes.
            const f32* vertexWeights = (const f32*)(weights + (size_t)j * (size_t)weightStride);
            u32 packedWeights = PackXY11Z10Unorm(Vec3Load(vertexWeights));
            if (packedWeights == 0) packedWeights = 1023;
            currVertex[j].weights = packedWeights;
        }
    }
    else
    {
        for (s32 j = 0; j < primitive->numVertices; j++)
        {
            // Integer weight accessors can be byte/ushort and may also be tightly packed.
            const u8* vertexWeights = weights + (size_t)j * (size_t)weightStride;
            u32 packedWeights = 0;
            const f32 packMax[3] = { 1023.0f, 1023.0f, 511.0f };
            for (s32 k = 0, shift = 0; k < weightCount && k < 3; k++, shift += 11)
            {
                u32 jointWeight = 0u;
                SmallMemCpy(&jointWeight, vertexWeights + (size_t)k * (size_t)weightSize, weightSize);
                f32 weightMax = (f32)((1u << (weightSize * 8)) - 1);
                f32 norm = (f32)jointWeight / weightMax;
                packedWeights |= (u32)(norm * packMax[k]) << shift;
            }
            if (packedWeights == 0) packedWeights = 0XFF000000u;
            currVertex[j].weights = packedWeights;
        }
    }
}

static void IndicesForPrimitive(APrimitive* primitive, u32* currIndices, const u32 vertexCursor)
{
    if (primitive->indices == NULL)
    {
        primitive->indices = currIndices;
        u32* indices = (u32*)primitive->indices;
        for (s32 i = 0; i < primitive->numIndices; i++)
            indices[i] = vertexCursor + (u32)i;
        return;
    }

    if (primitive->indexType < AComponentType_BYTE || primitive->indexType > AComponentType_FLOAT)
    {
        AX_WARN("primitive index type invalid: %d", primitive->indexType);
        primitive->numIndices = 0;
        return;
    }
    const u8* beforeCopy = (const u8*)primitive->indices;
    s32 indexSize = GraphicsTypeToSize(primitive->indexType);

    for (s32 i = 0; i < primitive->numIndices; i++)
    {
        u32 index = 0;
        SmallMemCpy(&index, beforeCopy, indexSize);
        currIndices[i] = index + vertexCursor;
        beforeCopy += indexSize;
    }
}

static float3* GeneratePrimitiveNormals(const APrimitive* primitive, const u32* bakedIndices, u32 vertexBase)
{
    return TgGenerateNormals((const float3*)primitive->Attributes[AAttribIdx_POSITION], primitive->numVertices,
                             bakedIndices, vertexBase, primitive->numIndices);
}

static TangentW* GeneratePrimitiveTangents(const APrimitive* primitive, const float3* normals, const u32* bakedIndices, u32 vertexBase)
{
    return TgGenerateTangents((const float3*)primitive->Attributes[AAttribIdx_POSITION],
                              (const float2*)primitive->Attributes[AAttribIdx_TEXCOORD_0], normals,
                              primitive->numVertices, bakedIndices, vertexBase, primitive->numIndices);
}

static void VerticesForPrimitive(APrimitive* primitive, ASkinedVertex* currVertex, const u32* bakedIndices, u32 vertexBase)
{
    primitive->vertices = currVertex;
    const float3* positions  = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    const float2* texCoords  = (const float2*)primitive->Attributes[AAttribIdx_TEXCOORD_0];
    const float3* normals    = (const float3*)primitive->Attributes[AAttribIdx_NORMAL];
    const v128f* tangents    = (const v128f*)primitive->Attributes[AAttribIdx_TANGENT];
    float3* generatedNormals = normals ? NULL : GeneratePrimitiveNormals(primitive, bakedIndices, vertexBase);
    if (generatedNormals) normals = generatedNormals;
    TangentW* generatedTangents = tangents ? NULL : GeneratePrimitiveTangents(primitive, normals, bakedIndices, vertexBase);

    for (s32 v = 0; v < primitive->numVertices; v++)
    {
        v128f tangent = tangents ? tangents[v] : VecSetR(generatedTangents[v].x, generatedTangents[v].y, generatedTangents[v].z, generatedTangents[v].w);
        float2 texCoord  = texCoords ? texCoords[v] : (float2){0.0f, 0.0f};
        float3 normal    = normals[v];

        Float4ToHalf4((f16*)&currVertex[v].positionXY, &positions[v].x);
        currVertex[v].texCoord = Float2ToHalf2(&texCoord.x);
        currVertex[v].octTbn = PackNormalTangent(Vec3Load(&normal.x), tangent);
    }
    if (generatedTangents) ArenaPopGlobal((u64)primitive->numVertices * sizeof(TangentW));
    if (generatedNormals) ArenaPopGlobal((u64)(primitive->numVertices + 1) * sizeof(float3));
}

static f32 ReadColorChannel(const u8* src, s32 type)
{
    switch (type)
    {
        case AComponentType_BYTE:           return Saturatef32(((f32)(*(const s8*)src) / 127.0f) * 0.5f + 0.5f);
        case AComponentType_UNSIGNED_BYTE:  return (f32)(*(const u8*)src) * (1.0f / 255.0f);
        case AComponentType_SHORT:          return Saturatef32(((f32)(*(const s16*)src) / 32767.0f) * 0.5f + 0.5f);
        case AComponentType_UNSIGNED_SHORT: return (f32)(*(const u16*)src) * (1.0f / 65535.0f);
        case AComponentType_FLOAT:          return Saturatef32(*(const f32*)src);
        default:                            return 1.0f;
    }
}

static u16 PackVertexColorRGBA4444(const APrimitive* primitive, s32 vertexIndex)
{
    const u8* colors = (const u8*)primitive->Attributes[AAttribIdx_COLOR_0];
    if (!colors || primitive->colorCount < 3) return 0xFFFFu;

    s32 colorType = primitive->colorType;
    s32 componentSize = GraphicsTypeToSize(colorType);
    s32 colorStride = primitive->colorStride ? primitive->colorStride : componentSize * primitive->colorCount;
    const u8* src = colors + (size_t)vertexIndex * (size_t)colorStride;

    u32 rgba[4] = { 31u, 31u, 31u, 1u };
    for (s32 c = 0; c < primitive->colorCount && c < 3; c++)
    {
        f32 channel = ReadColorChannel(src + (size_t)c * (size_t)componentSize, colorType);
        rgba[c] = (u32)(channel * 31.0f + 0.5f) & 0x1Fu;
    }
    // 0:1= 0 -> 0.5 alpha, 1 -> 1.0 alpha
    u16 opacity = primitive->colorCount >= 4 && ReadColorChannel(src + (size_t)3 * (size_t)componentSize, colorType) > 0.5f;
    return (u16)(rgba[0] | (rgba[1] << 5u) | (rgba[2] << 10u) | (opacity << 15u));
}

// Requires primitive->min/max to be set first (BoundsForPrimitive). Positions are quantized
// to xyz unorm16 relative to the primitive AABB; the vertex/depth/shadow shaders and the BVH
// de-quantize with the same AABB (PrimitiveGroup.aabbMin/aabbMax == primitive->min/max).
static void SurfaceVerticesForPrimitive(APrimitive* primitive, AVertex* currVertex, const u32* bakedIndices, u32 vertexBase)
{
    primitive->vertices = currVertex;
    const float3* positions = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    const float2* texCoords = (const float2*)primitive->Attributes[AAttribIdx_TEXCOORD_0];
    const float3* normals   = (const float3*)primitive->Attributes[AAttribIdx_NORMAL];
    const v128f*  tangents  = (const v128f*)primitive->Attributes[AAttribIdx_TANGENT];
    float3* generatedNormals = normals ? NULL : GeneratePrimitiveNormals(primitive, bakedIndices, vertexBase);
    if (generatedNormals) normals = generatedNormals;
    TangentW* generatedTangents = tangents ? NULL : GeneratePrimitiveTangents(primitive, normals, bakedIndices, vertexBase);

    v128f aabbMin    = VecLoad(primitive->min);
    // guard against a zero-extent axis (planar mesh) so the divide can't produce NaN
    v128f aabbExtent = VecMax(VecSub(VecLoad(primitive->max), aabbMin), VecSet1(1.0e-6f));
    v128f invExtent  = VecDiv(VecSet1(1.0f), aabbExtent);

    for (s32 v = 0; v < primitive->numVertices; v++)
    {
        v128f tangent   = tangents ? tangents[v] : VecSetR(generatedTangents[v].x, generatedTangents[v].y, generatedTangents[v].z, generatedTangents[v].w);
        float2 texCoord = texCoords ? texCoords[v] : (float2){0.0f, 0.0f};
        float3 normal   = normals[v];

        v128f unorm = VecMul(VecSub(VecLoad(&positions[v].x), aabbMin), invExtent);
        u64 packedPosition = PackUnorm16x4(unorm); // PackUnorm16x4 clamps to [0,1]
        currVertex[v].position = packedPosition | ~0x0000FFFFFFFFFFFFull; // make vertex color white
        currVertex[v].texCoord = Float2ToHalf2(&texCoord.x);
        currVertex[v].octTbn = PackNormalTangent(Vec3Load(&normal.x), tangent);
    }
    
    const u8* colors = (const u8*)primitive->Attributes[AAttribIdx_COLOR_0];
    if (colors && primitive->colorCount >= 3)
    {
        for (s32 v = 0; v < primitive->numVertices; v++)
        {
            currVertex[v].position &= 0x0000FFFFFFFFFFFFull; // clear vertex color
            currVertex[v].position |= (u64)PackVertexColorRGBA4444(primitive, v) << 48u;
        }
    }
    if (generatedTangents) ArenaPopGlobal((u64)primitive->numVertices * sizeof(TangentW));
    if (generatedNormals) ArenaPopGlobal((u64)(primitive->numVertices + 1) * sizeof(float3));
}

static void BoundsForPrimitive(APrimitive* primitive)
{
    const float3* positions = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    v128f min = VecSet1(FLT_MAX);
    v128f max = VecNeg(min);
    for (s32 i = 0; i < primitive->numVertices; i++)
    {
        v128f v = VecLoad(&positions[i].x);
        min = VecMin(min, v);
        max = VecMax(max, v);
    }
    VecStore(primitive->min, min);
    VecStore(primitive->max, max);
}

static void SetPrimitiveLODFallback(APrimitive* primitive, u32 vertexOffset)
{
    for (u32 lod = 0; lod < ARRAY_SIZE(primitive->lodIndexOffset); lod++)
    {
        primitive->lodIndexOffset[lod] = primitive->indexOffset;
        primitive->lodNumIndices[lod]  = primitive->numIndices;
        primitive->lodVertexOffset[lod] = (int)vertexOffset;
        primitive->lodNumVertices[lod] = primitive->numVertices;
    }
}

// last lod of foliage and rocks: convex hull of the primitive, reusing lod 0 vertices
static void GenerateConvexHullLODForPrimitive(APrimitive* primitive, u32 vertexBase,
                                              u32** lodWrite, u32* lodIndexCursor, u32 indexRangeEnd)
{
    const u32 lod = MESH_LOD_COUNT - 1u;
    // when the hull can't be built, reuse the previous lod instead of the lod 0 fallback
    primitive->lodIndexOffset[lod] = primitive->lodIndexOffset[lod - 1u];
    primitive->lodNumIndices[lod]  = primitive->lodNumIndices[lod - 1u];

    const float3* positions = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    if (!positions || primitive->numVertices < 4)
    {
        AX_WARN("convex hull lod skipped: invalid primitive vertices=%d", primitive->numVertices);
        return;
    }

    b3HullData* hull = b3CreateHull((const b3Vec3*)positions, primitive->numVertices, HULL_LOD_MAX_VERTICES);
    if (!hull)
    {
        AX_WARN("convex hull lod failed: vertices=%d", primitive->numVertices);
        return;
    }

    const b3Vec3* points = b3GetHullPoints(hull);
    const b3HullHalfEdge* edges = b3GetHullEdges(hull);
    const b3HullFace* faces = b3GetHullFaces(hull);

    // hull points are positions only, find the vertex that each one came from
    u32 vertexOfPoint[B3_MAX_HULL_VERTICES];
    for (s32 i = 0; i < hull->vertexCount; i++)
    {
        f32 closest = FLT_MAX;
        vertexOfPoint[i] = 0;
        for (s32 v = 0; v < primitive->numVertices; v++)
        {
            f32 dx = positions[v].x - points[i].x;
            f32 dy = positions[v].y - points[i].y;
            f32 dz = positions[v].z - points[i].z;
            f32 distSq = dx * dx + dy * dy + dz * dz;
            if (distSq < closest)
            {
                closest = distSq;
                vertexOfPoint[i] = (u32)v;
            }
        }
    }

    // faces are convex polygons, fan triangulate them
    u32* out = *lodWrite;
    u32 written = 0;
    u32 indexSpace = indexRangeEnd > *lodIndexCursor ? indexRangeEnd - *lodIndexCursor : 0u;
    for (s32 f = 0; f < hull->faceCount; f++)
    {
        u32 first = faces[f].edge;
        u32 v0 = edges[first].origin;
        u32 e  = edges[first].next;
        u32 v1 = edges[e].origin;
        for (e = edges[e].next; e != first && written + 3u <= indexSpace; e = edges[e].next)
        {
            u32 v2 = edges[e].origin;
            out[written + 0u] = vertexBase + vertexOfPoint[v0];
            out[written + 1u] = vertexBase + vertexOfPoint[v1];
            out[written + 2u] = vertexBase + vertexOfPoint[v2];
            written += 3u;
            v1 = v2;
        }
    }

    // closed hull has 2V-4 triangles, fewer written means the index range ran out
    u32 expected = (u32)(hull->vertexCount * 2 - 4) * 3u;
    b3DestroyHull(hull);
    if (written < expected)
    {
        AX_WARN("convex hull lod skipped: bundle index range exceeded indices=%d/%d", written, expected);
        return;
    }

    primitive->lodIndexOffset[lod] = (int)*lodIndexCursor;
    primitive->lodNumIndices[lod]  = (int)written;

    *lodWrite += written;
    *lodIndexCursor += written;
}

// Reorder a primitive's base (LOD0) triangles for the post-transform vertex cache. This only
// permutes triangles within the primitive's own index range, so vertex order, offsets, bounds,
// generated LODs and the BVH triangle set are all unaffected. Indices in the mega-buffer are
// global (vertexBase-relative), so localize before meshopt and re-add the base afterwards.
static void OptimizePrimitiveVertexCache(u32* indices, s32 numIndices, s32 numVertices, u32 vertexBase)
{
    if (numIndices < 3 || numVertices <= 0)
        return;

    u32* localIndices = (u32*)ArenaPushGlobal((u64)numIndices * sizeof(u32));
    for (s32 i = 0; i < numIndices; i++)
        localIndices[i] = indices[i] - vertexBase;

    meshopt_optimizeVertexCache(localIndices, localIndices, (size_t)numIndices, (size_t)numVertices);

    for (s32 i = 0; i < numIndices; i++)
        indices[i] = localIndices[i] + vertexBase;

    ArenaPopGlobal((u64)numIndices * sizeof(u32));
}

static u32 RoundTriangleIndexCount(size_t count)
{
    count -= count % 3u;
    if (count < 3u) count = 3u;
    return (u32)count;
}

static void BuildSkinSimplifyAttributes(const ASkinedVertex* vertices, f32* attributes, size_t numVertices)
{
    for (u32 v = 0; v < (u32)numVertices; v++)
    {
        u32 joints = vertices[v].joints;
        u32 weights = vertices[v].weights;
        f32* attr = attributes + (size_t)v * 7u;

        attr[0] = (f32)(joints & 0xFFu);
        attr[1] = (f32)((joints >> 8u) & 0xFFu);
        attr[2] = (f32)((joints >> 16u) & 0xFFu);
        attr[3] = (f32)((joints >> 24u) & 0xFFu);
        attr[4] = (f32)(weights & 0x7FFu) * (1.0f / 2047.0f);
        attr[5] = (f32)((weights >> 11u) & 0x7FFu) * (1.0f / 2047.0f);
        attr[6] = (f32)((weights >> 22u) & 0x3FFu) * (1.0f / 1023.0f);
    }
}

// Scales the simplification error limit by how dense the mesh is. 0 means no lods at all.
// Already optimized (low poly) meshes have no redundant triangles, meshopt then hits the target
// count by collapsing real features, so they only get lossless flat-area collapses.
static f32 LODErrorScaleForPrimitive(const float3* positions, size_t numVertices, const u32* localIndices, size_t numIndices)
{
    size_t numTriangles = numIndices / 3u;
    if (numTriangles < LOD_MIN_TRIANGLES)
    {
        AX_LOG("lod generation skipped: too few triangles=%d", (u32)numTriangles);
        return 0.0f;
    }

    f32 area = 0.0f;
    for (size_t i = 0; i + 2u < numIndices; i += 3u)
    {
        float3 a = positions[localIndices[i + 0u]];
        float3 e0 = F3Sub(positions[localIndices[i + 1u]], a);
        float3 e1 = F3Sub(positions[localIndices[i + 2u]], a);
        area += F3Len(F3Cross(e0, e1)) * 0.5f;
    }

    f32 extent = meshopt_simplifyScale(&positions[0].x, numVertices, sizeof(float3));
    if (area <= MATH_Epsilon || extent <= MATH_Epsilon)
    {
        AX_WARN("lod generation skipped: degenerate primitive area=%f extent=%f", area, extent);
        return 0.0f;
    }

    f32 density = (f32)numTriangles * extent * extent / area;
    if (density < LOD_LOW_DENSITY)
    {
        AX_LOG("lod generation: low density mesh, lossless only triangles=%d density=%f", (u32)numTriangles, density);
        return LOD_LOW_DENSITY_ERROR_SCALE;
    }
    return 1.0f;
}

static void GenerateStaticLODsForPrimitive(APrimitive* primitive, const u32* globalIndices, u32 vertexBase,
                                           u32** lodWrite, u32* lodIndexCursor, u32 indexRangeEnd, f32 lodBudgetScale, bool hullLastLod)
{
    const float3* positions = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    if (!positions || primitive->numVertices <= 0 || primitive->numIndices < 3)
    {
        AX_WARN("static lod generation skipped: invalid primitive vertices=%d indices=%d", primitive->numVertices, primitive->numIndices);
        return;
    }

    const size_t numIndices = (size_t)primitive->numIndices;
    u32* localIndices = (u32*)ArenaPushGlobal(numIndices * sizeof(u32));
    u32* simplified   = (u32*)ArenaPushGlobal(numIndices * sizeof(u32));
    for (u32 i = 0; i < (u32)numIndices; i++)
        localIndices[i] = globalIndices[i] - vertexBase;

    const float baseTargets[MESH_LOD_COUNT] = { 1.0f, 0.50f, 0.25f };
    const float errors[MESH_LOD_COUNT]  = { 0.0f, 0.20f, 0.50f };
    f32 errorScale = LODErrorScaleForPrimitive(positions, (size_t)primitive->numVertices, localIndices, numIndices);
    u32 lodCount = errorScale > 0.0f ? MESH_LOD_COUNT - (u32)hullLastLod : 1u;
    for (u32 lod = 1; lod < lodCount; lod++)
    {
        f32 target = Maxf32(baseTargets[lod] * lodBudgetScale, 0.04f);
        u32 targetIndexCount = RoundTriangleIndexCount((size_t)((f32)numIndices * target));
        f32 resultError = 0.0f;
        size_t simplifiedCount = meshopt_simplify(simplified, localIndices, numIndices,
                                                  &positions[0].x, (size_t)primitive->numVertices, sizeof(float3),
                                                  targetIndexCount, errors[lod] * errorScale, 0, &resultError);
        if (simplifiedCount < 3u)
        {
            AX_WARN("static lod generation failed: lod=%d vertices=%d indices=%d", lod, primitive->numVertices, primitive->numIndices);
            continue;
        }

        // barely simplified (error limit hit), reuse the previous lod instead of storing a near copy
        if ((f32)simplifiedCount > (f32)primitive->lodNumIndices[lod - 1u] * LOD_MIN_REDUCTION)
        {
            AX_LOG("static lod skipped: lod=%d indices=%d/%d, reusing previous lod", lod, (u32)simplifiedCount, primitive->lodNumIndices[lod - 1u]);
            primitive->lodIndexOffset[lod] = primitive->lodIndexOffset[lod - 1u];
            primitive->lodNumIndices[lod]  = primitive->lodNumIndices[lod - 1u];
            continue;
        }

        // overrunning the bundle's allocation would corrupt a neighboring live bundle
        if (*lodIndexCursor + (u32)simplifiedCount > indexRangeEnd)
        {
            AX_WARN("static lod generation skipped: bundle index range exceeded lod=%d indices=%d/%d", lod,
                    *lodIndexCursor + (u32)simplifiedCount, indexRangeEnd);
            continue;
        }

        primitive->lodIndexOffset[lod] = (int)*lodIndexCursor;
        primitive->lodNumIndices[lod]  = (int)simplifiedCount;
        for (u32 i = 0; i < (u32)simplifiedCount; i++)
            (*lodWrite)[i] = simplified[i] + vertexBase;

        *lodWrite += simplifiedCount;
        *lodIndexCursor += (u32)simplifiedCount;
    }

    ArenaPopGlobal(numIndices * sizeof(u32));
    ArenaPopGlobal(numIndices * sizeof(u32));
}

static void GenerateSkinnedLODsForPrimitive(APrimitive* primitive, const u32* globalIndices, u32 vertexBase,
                                            ASkinedVertex** vertexWrite, u32* vertexCursor, u32 vertexRangeEnd,
                                            u32** lodWrite, u32* lodIndexCursor,
                                            u32 indexRangeEnd, f32 lodBudgetScale)
{
    const float3* positions = (const float3*)primitive->Attributes[AAttribIdx_POSITION];
    if (!positions || primitive->numVertices <= 0 || primitive->numIndices < 3)
    {
        AX_WARN("skinned lod generation skipped: invalid primitive vertices=%d indices=%d", primitive->numVertices, primitive->numIndices);
        return;
    }

    const size_t numIndices = (size_t)primitive->numIndices;
    const size_t numVertices = (size_t)primitive->numVertices;
    u32* localIndices   = (u32*)ArenaPushGlobal(numIndices * sizeof(u32));
    u32* simplified     = (u32*)ArenaPushGlobal(numIndices * sizeof(u32));
    u32* vertexRemap    = (u32*)ArenaPushGlobal(numVertices * sizeof(u32));
    f32* skinAttributes = (f32*)ArenaPushGlobal(numVertices * 7u * sizeof(f32));
    for (u32 i = 0; i < (u32)numIndices; i++)
        localIndices[i] = globalIndices[i] - vertexBase;

    ASkinedVertex* sourceVertices = gGFX.SkinnedVertexBuffer + vertexBase;
    BuildSkinSimplifyAttributes(sourceVertices, skinAttributes, numVertices);

    const float baseTargets[MESH_LOD_COUNT] = { 1.0f, 0.50f, 0.25f };
    const float errors[MESH_LOD_COUNT]  = { 0.0f, 0.20f, 0.50f };
    const float attributeWeights[7] = { 1.0f, 1.0f, 1.0f, 1.0f, 0.25f, 0.25f, 0.25f };
    f32 errorScale = LODErrorScaleForPrimitive(positions, numVertices, localIndices, numIndices);
    u32 lodCount = errorScale > 0.0f ? MESH_LOD_COUNT : 1u;
    for (u32 lod = 1; lod < lodCount; lod++)
    {
        f32 target = Maxf32(baseTargets[lod] * lodBudgetScale, 0.04f);
        u32 targetIndexCount = RoundTriangleIndexCount((size_t)((f32)numIndices * target));
        f32 resultError = 0.0f;
        size_t simplifiedCount = meshopt_simplifyWithAttributes(simplified, localIndices, numIndices,
                                                                &positions[0].x, numVertices, sizeof(float3),
                                                                skinAttributes, 7u * sizeof(f32), attributeWeights, 7u,
                                                                NULL, targetIndexCount, errors[lod] * errorScale,
                                                                // the parts of a character meet at their borders, moving them opens cracks
                                                                meshopt_SimplifyLockBorder, &resultError);
        if (simplifiedCount < 3u)
        {
            AX_WARN("skinned lod generation failed: lod=%d vertices=%d indices=%d", lod, primitive->numVertices, primitive->numIndices);
            continue;
        }

        // barely simplified (error limit hit), reuse the previous lod instead of storing a near copy
        if ((f32)simplifiedCount > (f32)primitive->lodNumIndices[lod - 1u] * LOD_MIN_REDUCTION)
        {
            AX_LOG("skinned lod skipped: lod=%d indices=%d/%d, reusing previous lod", lod, (u32)simplifiedCount, primitive->lodNumIndices[lod - 1u]);
            primitive->lodIndexOffset[lod]  = primitive->lodIndexOffset[lod - 1u];
            primitive->lodNumIndices[lod]   = primitive->lodNumIndices[lod - 1u];
            primitive->lodVertexOffset[lod] = primitive->lodVertexOffset[lod - 1u];
            primitive->lodNumVertices[lod]  = primitive->lodNumVertices[lod - 1u];
            continue;
        }

        if (*lodIndexCursor + (u32)simplifiedCount > indexRangeEnd)
        {
            AX_WARN("skinned lod generation skipped: bundle index range exceeded lod=%d indices=%d/%d", lod,
                    *lodIndexCursor + (u32)simplifiedCount, indexRangeEnd);
            continue;
        }

        const u32 invalidRemap = ~0u;
        for (u32 v = 0; v < (u32)numVertices; v++)
            vertexRemap[v] = invalidRemap;

        u32 compactVertexCount = 0;
        for (u32 i = 0; i < (u32)simplifiedCount; i++)
        {
            u32 localVertex = simplified[i];
            if (localVertex >= (u32)numVertices)
            {
                AX_WARN("skinned lod generation skipped: invalid simplified vertex lod=%d vertex=%d/%d", lod, localVertex, primitive->numVertices);
                compactVertexCount = 0;
                break;
            }

            if (vertexRemap[localVertex] == invalidRemap)
                vertexRemap[localVertex] = compactVertexCount++;
        }

        if (compactVertexCount == 0)
            continue;

        if (*vertexCursor + compactVertexCount > vertexRangeEnd)
        {
            AX_WARN("skinned lod generation skipped: bundle vertex range exceeded lod=%d vertices=%d/%d", lod,
                    *vertexCursor + compactVertexCount, vertexRangeEnd);
            continue;
        }

        u32 lodVertexOffset = *vertexCursor;
        for (u32 v = 0; v < (u32)numVertices; v++)
        {
            u32 remapped = vertexRemap[v];
            if (remapped != invalidRemap)
                (*vertexWrite)[remapped] = sourceVertices[v];
        }

        primitive->lodIndexOffset[lod]  = (int)*lodIndexCursor;
        primitive->lodNumIndices[lod]   = (int)simplifiedCount;
        primitive->lodVertexOffset[lod] = (int)lodVertexOffset;
        primitive->lodNumVertices[lod]  = (int)compactVertexCount;

        for (u32 i = 0; i < (u32)simplifiedCount; i++)
            (*lodWrite)[i] = lodVertexOffset + vertexRemap[simplified[i]];

        *vertexWrite += compactVertexCount;
        *vertexCursor += compactVertexCount;
        *lodWrite += simplifiedCount;
        *lodIndexCursor += (u32)simplifiedCount;

        AX_LOG("skinned lod generated: lod=%d indices=%d/%d vertices=%d/%d error=%f", lod,
               (u32)simplifiedCount, primitive->numIndices, compactVertexCount, primitive->numVertices, resultError);
    }

    ArenaPopGlobal(numVertices * 7u * sizeof(f32));
    ArenaPopGlobal(numVertices * sizeof(u32));
    ArenaPopGlobal(numIndices * sizeof(u32));
    ArenaPopGlobal(numIndices * sizeof(u32));
}

static void ValidatePrimitiveLODs(const SceneBundle* gltf, bool isSkinned, u32 vertexBase, u32 indexEnd)
{
    u32 vertexEnd = vertexBase + (u32)gltf->totalVertices;
    for (s32 m = 0; m < gltf->numMeshes; m++)
    {
        const AMesh* mesh = gltf->meshes + m;
        for (s32 p = 0; p < mesh->numPrimitives; p++)
        {
            const APrimitive* primitive = mesh->primitives + p;
            for (u32 lod = 0; lod < MESH_LOD_COUNT; lod++)
            {
                u32 indexOffset = (u32)primitive->lodIndexOffset[lod];
                u32 numIndices = (u32)primitive->lodNumIndices[lod];
                if (indexOffset + numIndices > indexEnd)
                {
                    AX_WARN("lod index range invalid mesh=%d primitive=%d lod=%d range=%d..%d total=%d",
                            m, p, lod, indexOffset, indexOffset + numIndices, indexEnd);
                    continue;
                }

                for (u32 i = 0; i < numIndices; i++)
                {
                    u32 index = gGFX.IndexBuffer[indexOffset + i];
                    if (index < vertexBase || index >= vertexEnd)
                    {
                        AX_WARN("lod vertex index invalid mesh=%d primitive=%d lod=%d index=%d vertexRange=%d..%d",
                                m, p, lod, index, vertexBase, vertexEnd);
                        break;
                    }
                }
            }
        }
    }
}

// one predicate for the skip rules in the bake loop, so the LOD start can be sized from the primitives
// that are actually baked. a skipped primitive writes no indices and advances no cursor.
static bool PrimitiveIsBaked(const APrimitive* primitive, bool isSkinned, bool rigidBindable)
{
    if (primitive->numVertices <= 0 || primitive->numIndices <= 0) return false;
    if (primitive->indices && (primitive->indexType < AComponentType_BYTE || primitive->indexType > AComponentType_FLOAT)) return false;
    const u32 skinAttribs = AAttribType_JOINTS | AAttribType_WEIGHTS;
    if (isSkinned && (primitive->attributes & skinAttribs) != skinAttribs && !rigidBindable) return false;
    return true;
}

// the node chain is a mat4x4 in the engine convention: row vectors, p' = p * M, translation in row 3.
// a mirrored chain (negative determinant, e.g. scale -1 on an axis-flip node) turns triangles inside out
static bool RigidChainMirrored(const mat4x4* chain)
{
    return M44Determinant3(*chain) < 0.0f;
}

// glTF node local transform: scale, then rotation (quaternion xyzw), then translation
static mat4x4 RigidNodeMatrix(const ANode* node)
{
    Quaternion q = VecLoad(node->rotation);
    f32 len = VecLenf(q);
    if (len > 0.0f)
        q = VecDivf(q, len);
    else
        q = QIdentity();
    return M44PositionRotationScaleVec(VecLoad(node->translation), q, VecLoad(node->scale));
}

// a mesh that carries no joints or weights (a body part on a node) is bound rigidly to the nearest
// ancestor joint of its node: every vertex gets that joint with weight 1, and its positions are moved
// into the joint's space by the node chain. returns the joint index, -1 when no joint is above it
static s32 RigidMeshBinding(const SceneBundle* gltf, s32 mesh, mat4x4* outChain)
{
    if (gltf->numSkins <= 0 || gltf->skins == NULL) return -1;
    const ASkin* skin = &gltf->skins[0];

    s32 meshNode = -1;
    for (s32 n = 0; n < gltf->numNodes && meshNode < 0; n++)
        if (gltf->nodes[n].type == 0 && gltf->nodes[n].index == mesh) meshNode = n;
    if (meshNode < 0) return -1;

    // skinning computes jointWorld * inverseBind * v', the rigid result must be jointWorld * chain * v
    // (chain = mesh node up to the joint), so v' = inverse(inverseBind) * chain * v. inverseBind carries
    // whatever unit scale the skin space has (the fur is authored in cm here, the node chain is not)
    // row vector order: the mesh node first, then each parent up to the joint, then the inverse of the inverse bind
    mat4x4 chain = M44Identity();
    s32 cur = meshNode;
    s32 guard = gltf->numNodes;
    while (cur >= 0 && guard-- > 0)
    {
        for (s32 k = 0; k < skin->numJoints; k++)
        {
            if (skin->joints[k] != cur) continue;
            if (skin->inverseBindMatrices)
            {
                // glTF stores column major, read as rows that is the row vector matrix as it is
                mat4x4 ibm;
                MemCopy(&ibm, skin->inverseBindMatrices + (size_t)k * 16u, sizeof(ibm));
                f32 det = M44Determinant3(ibm);
                if (det > -1e-12f && det < 1e-12f)
                {
                    AX_WARN("rigid bind: inverse bind matrix of joint %d is singular", k);
                    return -1;
                }
                chain = M44Multiply(chain, M44Inverse(ibm));
            }
            *outChain = chain;
            return k;
        }
        chain = M44Multiply(chain, RigidNodeMatrix(&gltf->nodes[cur]));
        cur = gltf->nodes[cur].parent;
    }
    return -1;
}

// positions take the translation of the chain, directions (normals, tangents) only its 3x3 part and are renormalized
static v128f RigidTransformPoint(v128f p, const mat4x4* chain, bool direction)
{
    mat4x4 m = *chain;
    if (direction) m.r[3] = VecZero();
    v128f out = Vec3Transform(p, m.r);
    if (direction && Vec3DotfV(out, out) > 0.0f) out = Vec3NormV(out);
    return out;
}

static float3* RigidTransformFloat3(const float3* src, s32 count, const mat4x4* chain, bool direction)
{
    float3* dst = (float3*)AllocTLSF((size_t)count * sizeof(float3));
    for (s32 i = 0; i < count; i++)
        Vec3Store(&dst[i].x, RigidTransformPoint(Vec3Load(&src[i].x), chain, direction));
    return dst;
}

static void* RigidTransformTangents(const void* src, s32 count, const mat4x4* chain)
{
    f32* dst = (f32*)AllocTLSF((size_t)count * 4u * sizeof(f32));
    for (s32 i = 0; i < count; i++)
    {
        f32 t[4];
        MemCopy(t, (const u8*)src + (size_t)i * 16u, sizeof(t));
        Vec3Store(&dst[i * 4], RigidTransformPoint(Vec3Load(t), chain, true));
        dst[i * 4 + 3] = t[3];
    }
    return dst;
}

// every vertex fully weighted to one joint (weights 1023 = 1.0 in the xy11z10 packing)
static void RigidBindVertices(const APrimitive* primitive, ASkinedVertex* currVertex, s32 joint)
{
    for (s32 v = 0; v < primitive->numVertices; v++)
    {
        currVertex[v].joints  = (u32)joint & 0xFFu;
        currVertex[v].weights = 1023u;
    }
}

s32 BakeSceneMeshesAndAnimations(SceneBundle* gltf, void** outVertexHeapPtr, void** outIndexHeapPtr)
{
    AX_LOG("mesh bake: meshes=%d vertices=%d indices=%d skins=%d", gltf->numMeshes, gltf->totalVertices, gltf->totalIndices, gltf->numSkins);
    if (gltf->totalVertices <= 0 || gltf->totalIndices <= 0)
    {
        AX_WARN("mesh bake failed: empty geometry vertices=%d indices=%d", gltf->totalVertices, gltf->totalIndices);
        return 0;
    }

    AMesh* meshes    = gltf->meshes;
    bool isSkinned = gltf->numSkins > 0;
    bool isFoliage = gltf->numImages > 0 && StringContains(gltf->images[0].path, "Foliage");
    // a hull can't represent a tree, trees keep simplified lods
    bool hullLastLod = isFoliage && !StringContains(gltf->images[0].path, "Trees");
    GeometryBufferKind vertexKind = isSkinned ? GeometryBuffer_SkinnedVertex : GeometryBuffer_SurfaceVertex;

    // lods append indices (and vertices for skinned meshes) of unknown size,
    // allocate generous headroom and shrink to the final totals after the bake.
    // meshopt can return more indices than the target, the extra headroom keeps
    // tail primitives from losing their lods when the budget is exactly desired.
    // +1 vertex / +4 index padding for wide copies past the range end
    f32 desiredLODIndices = (f32)gltf->totalIndices * 0.75f;

    u32 vertexCapacity = 0;
    u32 vertexBase = GEOMETRY_ALLOC_FAIL;
    void* vertexRaw = NULL;
    u32 vertexLODCount = isSkinned ? MESH_LOD_COUNT : 1u;
    for (u32 lods = vertexLODCount; lods >= 1u && vertexBase == GEOMETRY_ALLOC_FAIL; lods--)
    {
        vertexCapacity = (u32)gltf->totalVertices * lods + 1u;
        vertexBase = GeometryHeapAlloc(vertexKind, vertexCapacity, &vertexRaw);
    }

    static const f32 lodHeadroom[] = { 2.0f, 1.5f, 1.25f, 1.1f, 1.0f, 0.5f, 0.25f, 0.0f };
    u32 indexCapacity = 0;
    u32 indexBase = GEOMETRY_ALLOC_FAIL;
    void* indexRaw = NULL;
    for (u32 h = 0; h < ARRAY_SIZE(lodHeadroom) && indexBase == GEOMETRY_ALLOC_FAIL; h++)
    {
        indexCapacity = (u32)gltf->totalIndices + (u32)(desiredLODIndices * lodHeadroom[h]) + 4u;
        indexBase = GeometryHeapAlloc(GeometryBuffer_Index, indexCapacity, &indexRaw);
    }

    if (vertexBase == GEOMETRY_ALLOC_FAIL || indexBase == GEOMETRY_ALLOC_FAIL)
    {
        AX_WARN("mesh bake failed: vertex/index buffer space exhausted vertices=%d indices=%d",
                vertexCapacity, indexCapacity);
        GeometryHeapFree(vertexKind, vertexRaw);
        GeometryHeapFree(GeometryBuffer_Index, indexRaw);
        return 0;
    }

    if (outVertexHeapPtr) *outVertexHeapPtr = vertexRaw;
    if (outIndexHeapPtr)  *outIndexHeapPtr = indexRaw;

    u32 vertexCursor = vertexBase;
    u32 firstVertexCursor = vertexCursor;
    u32 indexCursor = indexBase;
    u32 firstIndexCursor = indexCursor;
    u32 vertexRangeEnd = vertexBase + vertexCapacity - 1u;
    u32 indexRangeEnd  = indexBase + indexCapacity - 4u;

    gltf->allVertices = isSkinned ? (void*)(gGFX.SkinnedVertexBuffer + vertexCursor) : (void*)(gGFX.SurfaceVertexBuffer + vertexCursor);
    gltf->allIndices  = gGFX.IndexBuffer + indexCursor;

    ASkinedVertex* currSkinnedVertex = (ASkinedVertex*)gltf->allVertices;
    AVertex* currSurfaceVertex = (AVertex*)gltf->allVertices;
    u32* currIndices = (u32*)gltf->allIndices;
    // lods start after the source indices that are actually written. totalIndices counts skipped
    // primitives too, starting the lods there left a zeroed gap in the baked index range
    u32 bakedSourceIndices = 0u;
    for (s32 m = 0; m < gltf->numMeshes; ++m)
    {
        mat4x4 unusedChain;
        bool rigidOK = isSkinned && RigidMeshBinding(gltf, m, &unusedChain) >= 0;
        for (s32 p = 0; p < meshes[m].numPrimitives; p++)
            if (PrimitiveIsBaked(&meshes[m].primitives[p], isSkinned, rigidOK))
                bakedSourceIndices += (u32)meshes[m].primitives[p].numIndices;
    }
    u32 lodIndexCursor = indexCursor + bakedSourceIndices;
    u32* lodWrite = gGFX.IndexBuffer + lodIndexCursor;
    // when the allocator was too tight for the desired budget, scale the lod targets down
    u32 lodBudget = indexCapacity - 4u - (u32)gltf->totalIndices;
    f32 lodBudgetScale = desiredLODIndices > 0.0f ? Minf32((f32)lodBudget / desiredLODIndices, 1.0f) : 1.0f;

    for (s32 m = 0; m < gltf->numMeshes; ++m)
    {
        AMesh mesh = meshes[m];
        // a mesh without joints (body part on a node) is bound rigidly to its node's bone
        mat4x4 rigidChain = M44Identity();
        s32 rigidJoint = isSkinned ? RigidMeshBinding(gltf, m, &rigidChain) : -1;
        if (rigidJoint >= 0)
        {
            // the vertices are in skin space now, so the node renders as a skinned mesh node and takes the
            // transform of the first skinned mesh node (without a skin the skinned set creates no entity)
            s32 skinnedNode = -1;
            for (s32 n = 0; n < gltf->numNodes && skinnedNode < 0; n++)
                if (gltf->nodes[n].type == 0 && gltf->nodes[n].index >= 0 && gltf->nodes[n].skin >= 0) skinnedNode = n;
            for (s32 n = 0; skinnedNode >= 0 && n < gltf->numNodes; n++)
            {
                ANode* node = &gltf->nodes[n];
                if (node->type != 0 || node->index != m || node->skin >= 0) continue;
                const ANode* src = &gltf->nodes[skinnedNode];
                node->skin   = src->skin;
                node->parent = src->parent;
                MemCopy(node->translation, src->translation, sizeof(node->translation));
                MemCopy(node->rotation,    src->rotation,    sizeof(node->rotation));
                MemCopy(node->scale,       src->scale,       sizeof(node->scale));
            }
        }
        for (s32 p = 0; p < mesh.numPrimitives; p++)
        {
            APrimitive* primitive = &mesh.primitives[p];
            if (primitive->numVertices <= 0 || primitive->numIndices <= 0)
            {
                AX_WARN("mesh %d primitive %d has empty geometry vertices=%d indices=%d", m, p, primitive->numVertices, primitive->numIndices);
                continue;
            }
            if (primitive->indices && (primitive->indexType < AComponentType_BYTE || primitive->indexType > AComponentType_FLOAT))
            {
                AX_WARN("mesh %d primitive %d has invalid index type: %d", m, p, primitive->indexType);
                continue;
            }
            // a skinned bundle can carry meshes without a skin (props parented to a bone), they have no
            // joint or weight streams to read, drop them instead of baking garbage
            const u32 skinAttribs = AAttribType_JOINTS | AAttribType_WEIGHTS;
            const bool hasSkinAttribs = (primitive->attributes & skinAttribs) == skinAttribs;
            const bool rigidBind = isSkinned && !hasSkinAttribs && rigidJoint >= 0;
            if (isSkinned && !hasSkinAttribs && !rigidBind)
            {
                AX_WARN("mesh %d (%s) primitive %d has no joints or weights and no bone above it, skipped",
                        m, mesh.name ? mesh.name : "", p);
                primitive->numVertices = 0;
                primitive->numIndices  = 0;
                MemsetZero(primitive->lodIndexOffset, sizeof(primitive->lodIndexOffset));
                MemsetZero(primitive->lodNumIndices, sizeof(primitive->lodNumIndices));
                MemsetZero(primitive->lodVertexOffset, sizeof(primitive->lodVertexOffset));
                MemsetZero(primitive->lodNumVertices, sizeof(primitive->lodNumVertices));
                continue;
            }

            u32 primitiveVertexCursor = vertexCursor;
            u32 primitiveIndexCursor = indexCursor;
            u32 sourceIndices = (u32)primitive->numIndices;
            bool authoredLods = !isSkinned && (primitive->attributes & AAttribType_AUTHORED_LODS) != 0;
            // read before SetPrimitiveLODFallback overwrites them
            u32 authored[MESH_LOD_COUNT] = { 0 };
            for (u32 lod = 0; authoredLods && lod < MESH_LOD_COUNT; lod++)
                authored[lod] = (u32)primitive->lodNumIndices[lod];
            // rigid body part: positions and normals move into the bone's space now, the copies are
            // dropped and the source attributes restored once the lods are generated from them
            void* savedPos = primitive->Attributes[AAttribIdx_POSITION];
            void* savedNrm = primitive->Attributes[AAttribIdx_NORMAL];
            void* savedTan = primitive->Attributes[AAttribIdx_TANGENT];
            if (rigidBind)
            {
                if (savedPos) primitive->Attributes[AAttribIdx_POSITION] = RigidTransformFloat3((const float3*)savedPos, primitive->numVertices, &rigidChain, false);
                if (savedNrm) primitive->Attributes[AAttribIdx_NORMAL]   = RigidTransformFloat3((const float3*)savedNrm, primitive->numVertices, &rigidChain, true);
                if (savedTan) primitive->Attributes[AAttribIdx_TANGENT]  = RigidTransformTangents(savedTan, primitive->numVertices, &rigidChain);
            }
            IndicesForPrimitive(primitive, currIndices, primitiveVertexCursor);
            if (rigidBind && RigidChainMirrored(&rigidChain))
            {
                // the node chain mirrors the mesh: flip the winding so front faces stay front
                for (s32 t = 0; t + 2 < primitive->numIndices; t += 3)
                {
                    u32 tmp = currIndices[t + 1];
                    currIndices[t + 1] = currIndices[t + 2];
                    currIndices[t + 2] = tmp;
                }
            }
            if (rigidBind)
                AX_LOG("rigid mesh %d (%s) bound to joint %d vertices=%d indices=%d mirrored=%d",
                       m, mesh.name ? mesh.name : "", rigidJoint, primitive->numVertices, primitive->numIndices,
                       (s32)RigidChainMirrored(&rigidChain));
            // Bounds first: surface vertices quantize their position against this AABB.
            BoundsForPrimitive(primitive);
            if (isSkinned)
            {
                VerticesForPrimitive(primitive, currSkinnedVertex, currIndices, primitiveVertexCursor);
                if (rigidBind)
                {
                    RigidBindVertices(primitive, currSkinnedVertex, rigidJoint);
                }
                else
                {
                    JointsForPrimitive(primitive, currSkinnedVertex);
                    WeightsForPrimitive(primitive, currSkinnedVertex);
                }
                currSkinnedVertex += primitive->numVertices;
                vertexCursor += primitive->numVertices;
            }
            else
            {
                SurfaceVerticesForPrimitive(primitive, currSurfaceVertex, currIndices, primitiveVertexCursor);
                currSurfaceVertex += primitive->numVertices;
                // Optimize LOD0 index order before LODs are generated from it.
                u32 lod0Indices = authoredLods ? authored[0] : sourceIndices;
                OptimizePrimitiveVertexCache(currIndices, (s32)lod0Indices, primitive->numVertices, primitiveVertexCursor);
            }

            primitive->indexOffset = primitiveIndexCursor;
            SetPrimitiveLODFallback(primitive, primitiveVertexCursor);
            if (isSkinned)
            {
                GenerateSkinnedLODsForPrimitive(primitive, currIndices, primitiveVertexCursor, &currSkinnedVertex,
                                                &vertexCursor, vertexRangeEnd, &lodWrite, &lodIndexCursor,
                                                indexRangeEnd, lodBudgetScale);
            }
            else if (authoredLods)
            {
                u32 offset = primitiveIndexCursor;
                for (u32 lod = 0; lod < MESH_LOD_COUNT; lod++)
                {
                    primitive->lodIndexOffset[lod] = (int)offset;
                    primitive->lodNumIndices[lod]  = (int)authored[lod];
                    offset += authored[lod];
                }
                primitive->numIndices = (int)authored[0];
                vertexCursor += primitive->numVertices;
            }
            else
            {
                GenerateStaticLODsForPrimitive(primitive, currIndices, primitiveVertexCursor, &lodWrite, &lodIndexCursor,
                                               indexRangeEnd, lodBudgetScale, hullLastLod);
                if (hullLastLod)
                    GenerateConvexHullLODForPrimitive(primitive, primitiveVertexCursor, &lodWrite, &lodIndexCursor, indexRangeEnd);
                vertexCursor += primitive->numVertices;
            }

            if (rigidBind)
            {
                void* copies[3] = { primitive->Attributes[AAttribIdx_POSITION], primitive->Attributes[AAttribIdx_NORMAL], primitive->Attributes[AAttribIdx_TANGENT] };
                void* saved[3]  = { savedPos, savedNrm, savedTan };
                for (s32 a = 0; a < 3; a++)
                {
                    if (copies[a] && copies[a] != saved[a]) DeAllocTLSF(copies[a]);
                }
                primitive->Attributes[AAttribIdx_POSITION] = savedPos;
                primitive->Attributes[AAttribIdx_NORMAL]   = savedNrm;
                primitive->Attributes[AAttribIdx_TANGENT]  = savedTan;
            }

            currIndices  += sourceIndices;
            indexCursor  += sourceIndices;
        }
    }

    gltf->totalVertices = (s32)(vertexCursor - firstVertexCursor);
    gltf->totalIndices  = (s32)(lodIndexCursor - firstIndexCursor);

    // return the unused worst case tail, the offsets never move on shrink
    GeometryHeapShrink(vertexKind, vertexRaw, vertexBase, (u32)gltf->totalVertices + 1u);
    GeometryHeapShrink(GeometryBuffer_Index, indexRaw, indexBase, (u32)gltf->totalIndices + 4u);

    if (isSkinned) gGFX.NumSkinnedVertices += (u32)gltf->totalVertices;
    else           gGFX.NumSurfaceVertices += (u32)gltf->totalVertices;
    gGFX.NumIndices += (u32)gltf->totalIndices;


    Rendering_QueueGeometryUpload(isSkinned ? GeometryBuffer_SkinnedVertex : GeometryBuffer_SurfaceVertex,
                                  vertexBase, vertexBase + (u32)gltf->totalVertices);
    Rendering_QueueGeometryUpload(GeometryBuffer_Index, indexBase, indexBase + (u32)gltf->totalIndices);

    ValidatePrimitiveLODs(gltf, isSkinned, firstVertexCursor, firstIndexCursor + (u32)gltf->totalIndices);

    BakeGLTFAnimations(gltf);
    FreeGLTFBuffers(gltf);
    AX_LOG("mesh bake complete: vertices=%d indices=%d", gltf->totalVertices, gltf->totalIndices);
    return 1;
}