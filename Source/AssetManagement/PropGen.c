// Props built in the engine from textures the project already has: the torch and the campfire.
// generation only allocates from the tlsf heap, so it runs on loader threads
#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Math/Color.h"

#define PROP_MAX_VERTICES  8192u
#define PROP_MAX_INDICES   (PROP_MAX_VERTICES * 6u)
#define PROP_MAX_PARTS     4u
#define TORCH_SIDES        28u
#define CAMPFIRE_LOGS      7u
#define CAMPFIRE_LOG_SIDES 12u
#define CAMPFIRE_LOG_RINGS 5u
#define CAMPFIRE_STONES    11u
#define CAMPFIRE_ASH_SIDES 20u
#define STONE_LONGITUDES   9u
#define STONE_LATITUDES    6u

#define BARK_ALBEDO    "Assets/Foliage/CosmoTree/PineBark_Albedo.png"
#define BARK_NORMAL    "Assets/Foliage/CosmoTree/PineBark_Normal.png"
#define BARK_ROUGHNESS "Assets/Foliage/CosmoTree/PineBark_RoughnessSmall.png"
#define WOOD_RINGS     "Assets/Foliage/CosmoTree/WoodRings.png"
#define ROCK_ALBEDO    "Assets/Foliage/Rocks/Rocks011_Albedo.png"
#define ROCK_NORMAL    "Assets/Foliage/Rocks/Rocks011_Normal.png"
#define ROCK_MR        "Assets/Foliage/Rocks/Rocks011_MR.png"

typedef struct PropPart_
{
    float3* positions;
    float3* normals;
    float2* uvs;
    u32*    indices;
    u32     numVertices;
    u32     numIndices;
} PropPart;

typedef struct PropRing_
{
    f32 radius, y;
} PropRing;

// torch profile from the butt (+y) to the burning end (-y), the grip is near the origin. Placeables.h has its ends
static const PropRing torchStick[] = {
    { 0.016f, 0.34f }, { 0.022f, 0.33f }, { 0.024f, 0.20f }, { 0.026f, 0.00f }, { 0.028f, -0.18f }, { 0.030f, -0.22f }
};
static const PropRing torchHead[] = { // wrapped cloth, wider and lumpy
    { 0.030f, -0.22f }, { 0.046f, -0.235f }, { 0.060f, -0.28f }, { 0.064f, -0.33f },
    { 0.058f, -0.39f }, { 0.040f, -0.44f },  { 0.018f, -0.465f }, { 0.0f, -0.47f }
};

static void PartInit(PropPart* part)
{
    *part = (PropPart){
        .positions = AllocTLSFArray(float3, PROP_MAX_VERTICES),
        .normals   = AllocTLSFArray(float3, PROP_MAX_VERTICES),
        .uvs       = AllocTLSFArray(float2, PROP_MAX_VERTICES),
        .indices   = AllocTLSFArray(u32, PROP_MAX_INDICES)
    };
}

static void PartFree(PropPart* part)
{
    DeAllocTLSF(part->positions);
    DeAllocTLSF(part->normals);
    DeAllocTLSF(part->uvs);
    DeAllocTLSF(part->indices);
}

static u32 AddVertex(PropPart* part, float3 position, float3 normal, float2 uv)
{
    if (part->numVertices >= PROP_MAX_VERTICES) { AX_WARN("prop vertex capacity reached"); return 0u; }
    u32 v = part->numVertices++;
    part->positions[v] = position;
    part->normals[v]   = normal;
    part->uvs[v]       = uv;
    return v;
}

// counter clockwise seen from outside: the winding flips when the face points against its vertex normals
static void AddTriangle(PropPart* part, u32 a, u32 b, u32 c)
{
    if (part->numIndices + 3u > PROP_MAX_INDICES) { AX_WARN("prop index capacity reached"); return; }
    const float3* p = part->positions;
    float3 face = F3Cross(F3Sub(p[b], p[a]), F3Sub(p[c], p[a]));
    float3 normals = F3Add(F3Add(part->normals[a], part->normals[b]), part->normals[c]);
    bool flip = F3Dot(face, normals) < 0.0f;
    part->indices[part->numIndices++] = a;
    part->indices[part->numIndices++] = flip ? c : b;
    part->indices[part->numIndices++] = flip ? b : c;
}

static f32 PropRand(u32* state, f32 min, f32 max)
{
    *state += 0x9E3779B9u;
    return min + (max - min) * NextFloat01(WangHash(*state));
}

// surface of revolution around y. lumps above zero lets the radius wave with the angle and height. the normals come
// from the faces so the lumps are lit
static void AddLathe(PropPart* part, const PropRing* rings, u32 numRings, f32 lumps, f32 uvRepeatV)
{
    u32 first = part->numVertices;
    u32 row = TORCH_SIDES + 1u; // extra column for the uv seam
    for (u32 r = 0; r < numRings; r++)
    {
        for (u32 s = 0; s <= TORCH_SIDES; s++)
        {
            f32 angle = 2.0f * MATH_PI * (f32)s / (f32)TORCH_SIDES;
            f32 y = rings[r].y;
            f32 wave = 1.0f + lumps * Sin(angle * 5.0f + y * 38.0f) + lumps * 0.6f * Sin(angle * 3.0f - y * 21.0f);
            f32 radius = rings[r].radius * wave;
            AddVertex(part, (float3){ Cos(angle) * radius, y, Sin(angle) * radius }, F3Zero(),
                      (float2){ 2.0f * (f32)s / (f32)TORCH_SIDES, -y * uvRepeatV });
        }
    }

    u32 firstIndex = part->numIndices;
    for (u32 r = 0; r + 1u < numRings; r++)
    {
        for (u32 s = 0; s < TORCH_SIDES; s++)
        {
            u32 a = first + r * row + s, b = a + 1u, c = a + row, d = c + 1u;
            // the profile runs down the y axis, this winding faces out
            u32 quad[6] = { a, d, c, a, b, d };
            for (u32 k = 0; k < 6u && part->numIndices < PROP_MAX_INDICES; k++) part->indices[part->numIndices++] = quad[k];
        }
    }

    float3* normals = part->normals;
    const float3* p = part->positions;
    for (u32 i = firstIndex; i + 2u < part->numIndices; i += 3u)
    {
        u32 a = part->indices[i], b = part->indices[i + 1u], c = part->indices[i + 2u];
        float3 face = F3Cross(F3Sub(p[b], p[a]), F3Sub(p[c], p[a]));
        normals[a] = F3Add(normals[a], face);
        normals[b] = F3Add(normals[b], face);
        normals[c] = F3Add(normals[c], face);
    }
    for (u32 r = 0; r < numRings; r++) // weld the seam
    {
        u32 seamA = first + r * row, seamB = seamA + TORCH_SIDES;
        normals[seamA] = normals[seamB] = F3Add(normals[seamA], normals[seamB]);
    }
    for (u32 v = first; v < part->numVertices; v++)
    {
        f32 length = F3Len(normals[v]);
        normals[v] = length > 1.0e-9f ? F3DivF(normals[v], length) : (float3){ 0.0f, -1.0f, 0.0f };
    }
}

// columns of a basis whose y is axis
static void BasisFromY(float3 axis, float3 out[3])
{
    out[1] = F3NormSafe(axis);
    float3 helper = Absf32(out[1].x) < 0.9f ? F3Right() : F3Forward();
    out[2] = F3NormSafe(F3Cross(helper, out[1]));
    out[0] = F3Cross(out[1], out[2]);
}

static float3 ToBasis(const float3 basis[3], float3 local, float3 offset)
{
    return F3Add(offset, F3Add(F3Add(F3MulF(basis[0], local.x), F3MulF(basis[1], local.y)), F3MulF(basis[2], local.z)));
}

// a branch from start to end, bark around it and ring textured ends
static void AddLog(PropPart* bark, PropPart* ends, float3 start, float3 end, f32 radius, u32 seed)
{
    float3 basis[3];
    BasisFromY(F3Sub(end, start), basis);
    f32 length = F3Len(F3Sub(end, start));
    u32 row = CAMPFIRE_LOG_SIDES + 1u;
    u32 first = bark->numVertices;

    for (u32 r = 0; r < CAMPFIRE_LOG_RINGS; r++)
    {
        f32 t = (f32)r / (f32)(CAMPFIRE_LOG_RINGS - 1u);
        f32 bulge = radius * (1.0f + 0.06f * Sin(t * 9.0f + (f32)seed));
        for (u32 s = 0; s <= CAMPFIRE_LOG_SIDES; s++)
        {
            f32 angle = 2.0f * MATH_PI * (f32)s / (f32)CAMPFIRE_LOG_SIDES;
            float3 around = { Cos(angle), 0.0f, Sin(angle) };
            float3 local = { around.x * bulge, t * length, around.z * bulge };
            AddVertex(bark, ToBasis(basis, local, start), ToBasis(basis, around, F3Zero()),
                      (float2){ (f32)s / (f32)CAMPFIRE_LOG_SIDES * 2.0f, t * length * 3.0f + (f32)seed * 0.37f });
        }
    }
    for (u32 r = 0; r + 1u < CAMPFIRE_LOG_RINGS; r++)
    {
        for (u32 s = 0; s < CAMPFIRE_LOG_SIDES; s++)
        {
            u32 a = first + r * row + s;
            AddTriangle(bark, a, a + row, a + row + 1u);
            AddTriangle(bark, a, a + row + 1u, a + 1u);
        }
    }

    for (u32 e = 0; e < 2u; e++)
    {
        f32 y = e ? length : 0.0f;
        float3 normal = ToBasis(basis, (float3){ 0.0f, e ? 1.0f : -1.0f, 0.0f }, F3Zero());
        u32 center = AddVertex(ends, ToBasis(basis, (float3){ 0.0f, y, 0.0f }, start), normal, (float2){ 0.5f, 0.5f });
        for (u32 s = 0; s < CAMPFIRE_LOG_SIDES; s++)
        {
            f32 a0 = 2.0f * MATH_PI * (f32)s / (f32)CAMPFIRE_LOG_SIDES;
            f32 a1 = 2.0f * MATH_PI * (f32)(s + 1u) / (f32)CAMPFIRE_LOG_SIDES;
            u32 v0 = AddVertex(ends, ToBasis(basis, (float3){ Cos(a0) * radius, y, Sin(a0) * radius }, start), normal,
                               (float2){ 0.5f + 0.5f * Cos(a0), 0.5f + 0.5f * Sin(a0) });
            u32 v1 = AddVertex(ends, ToBasis(basis, (float3){ Cos(a1) * radius, y, Sin(a1) * radius }, start), normal,
                               (float2){ 0.5f + 0.5f * Cos(a1), 0.5f + 0.5f * Sin(a1) });
            AddTriangle(ends, center, v0, v1);
        }
    }
}

// a squashed sphere with a few random bumps
static void AddStone(PropPart* part, float3 center, float3 radii, u32 seed)
{
    u32 rng = WangHash(seed * 7919u + 13u);
    float3 bumpDirs[4];
    f32 bumpSizes[4];
    for (u32 k = 0; k < 4u; k++)
    {
        f32 phi = PropRand(&rng, 0.0f, 2.0f * MATH_PI), theta = PropRand(&rng, 0.0f, MATH_PI);
        bumpDirs[k]  = (float3){ Sin(theta) * Cos(phi), Cos(theta), Sin(theta) * Sin(phi) };
        bumpSizes[k] = PropRand(&rng, 0.08f, 0.18f);
    }

    u32 first = part->numVertices;
    u32 row = STONE_LONGITUDES + 1u;
    for (u32 j = 0; j <= STONE_LATITUDES; j++)
    {
        f32 theta = MATH_PI * (f32)j / (f32)STONE_LATITUDES;
        for (u32 i = 0; i <= STONE_LONGITUDES; i++)
        {
            f32 phi = 2.0f * MATH_PI * (f32)i / (f32)STONE_LONGITUDES;
            float3 dir = { Sin(theta) * Cos(phi), Cos(theta), Sin(theta) * Sin(phi) };
            f32 bump = 1.0f;
            for (u32 k = 0; k < 4u; k++)
            {
                f32 d = Maxf32(F3Dot(dir, bumpDirs[k]), 0.0f);
                bump += bumpSizes[k] * d * d * d;
            }
            AddVertex(part, F3Add(center, F3MulF(F3Mul(dir, radii), bump)), F3NormSafe(F3Div(dir, radii)),
                      (float2){ (f32)i / (f32)STONE_LONGITUDES * 1.5f, (f32)j / (f32)STONE_LATITUDES * 1.5f });
        }
    }
    for (u32 j = 0; j < STONE_LATITUDES; j++)
    {
        for (u32 i = 0; i < STONE_LONGITUDES; i++)
        {
            u32 a = first + j * row + i;
            AddTriangle(part, a, a + row, a + row + 1u);
            AddTriangle(part, a, a + row + 1u, a + 1u);
        }
    }
}

static u32 AddMaterial(SceneBundle* bundle, const char* albedo, const char* normal, const char* roughness, u32 color)
{
    MaterialDesc material = MaterialDesc_Default();
    if (albedo)    material.baseColorTexture         = SceneBundle_AddImageFile(bundle, albedo);
    if (normal)    material.normalTexture            = SceneBundle_AddImageFile(bundle, normal);
    if (roughness) material.metallicRoughnessTexture = SceneBundle_AddImageFile(bundle, roughness);
    material.baseColor   = color;
    material.metallic    = 0.0f;
    material.roughness   = 1.0f; // scales the roughness texture
    material.doubleSided = true;
    return SceneBundle_AddMaterial(bundle, &material);
}

// copies the parts into one bundle, a primitive per part
static SceneBundle* BuildBundle(PropPart* parts, u32 numParts, const char* name)
{
    u32 numVertex[PROP_MAX_PARTS], numIndex[PROP_MAX_PARTS];
    for (u32 i = 0; i < numParts; i++)
    {
        numVertex[i] = parts[i].numVertices;
        numIndex[i]  = parts[i].numIndices;
    }
    MeshBuilder builders[PROP_MAX_PARTS];
    MeshBuilder_CreateParts(builders, numParts, numVertex, numIndex, name);

    for (u32 i = 0; i < numParts; i++)
    {
        const PropPart* part = &parts[i];
        MeshBuilder* out = &builders[i];
        MemCopy(out->positions, part->positions, sizeof(float3) * part->numVertices);
        MemCopy(out->normals, part->normals, sizeof(float3) * part->numVertices);
        MemCopy(out->texCoords, part->uvs, sizeof(float2) * part->numVertices);
        MemCopy(out->indices, part->indices, sizeof(u32) * part->numIndices);
        for (u32 v = 0; v < part->numVertices; v++)
        {
            float3 n = part->normals[v];
            float3 helper = Absf32(n.y) > 0.9f ? F3Right() : F3Up();
            v128f tangent = Vec3NormVSafe(Vec3Cross(Vec3Load(&helper.x), Vec3Load(&n.x)));
            VecSetW(tangent, 1.0f);
            out->tangents[v] = tangent;
        }
    }
    return builders[0].bundle;
}

SceneBundle* GenerateTorch(void)
{
    PropPart parts[2];
    for (u32 i = 0; i < 2u; i++) PartInit(&parts[i]);
    AddLathe(&parts[0], torchStick, ARRAY_SIZE(torchStick), 0.0f, 3.0f);
    AddLathe(&parts[1], torchHead, ARRAY_SIZE(torchHead), 0.05f, 6.0f);

    SceneBundle* bundle = BuildBundle(parts, 2u, "Torch");
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, 0u, AddMaterial(bundle, BARK_ALBEDO, BARK_NORMAL, BARK_ROUGHNESS,
                                                                 PackColorToUint(230, 204, 179, 255)));
    // soaked and charred wrap
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, 1u, AddMaterial(bundle, BARK_ALBEDO, BARK_NORMAL, BARK_ROUGHNESS,
                                                                 PackColorToUint(41, 28, 20, 255)));
    for (u32 i = 0; i < 2u; i++) PartFree(&parts[i]);
    return bundle;
}

SceneBundle* GenerateCampfire(void)
{
    enum { Logs, LogEnds, Stones, Ash, NumParts };
    PropPart parts[NumParts];
    for (u32 i = 0; i < NumParts; i++) PartInit(&parts[i]);

    // logs leaning on each other like a tipi
    for (u32 k = 0; k < CAMPFIRE_LOGS; k++)
    {
        f32 angle = 2.0f * MATH_PI * (f32)k / (f32)CAMPFIRE_LOGS + 0.3f;
        float3 bottom = { Cos(angle) * 0.5f, 0.05f, Sin(angle) * 0.5f };
        float3 top = { Cos(angle + 0.25f) * 0.07f, 0.55f, Sin(angle + 0.25f) * 0.07f };
        AddLog(&parts[Logs], &parts[LogEnds], bottom, top, 0.055f, k);
    }

    // a ring of stones, half buried
    for (u32 k = 0; k < CAMPFIRE_STONES; k++)
    {
        f32 angle = 2.0f * MATH_PI * (f32)k / (f32)CAMPFIRE_STONES;
        f32 distance = 0.78f + 0.05f * Sin((f32)k * 2.3f);
        f32 size = 0.13f + 0.03f * Sin((f32)k * 1.7f);
        AddStone(&parts[Stones], (float3){ Cos(angle) * distance, size * 0.35f, Sin(angle) * distance },
                 (float3){ size * 1.15f, size * 0.8f, size }, k);
    }

    // ash and coal bed
    float3 up = F3Up();
    u32 center = AddVertex(&parts[Ash], (float3){ 0.0f, 0.03f, 0.0f }, up, (float2){ 0.5f, 0.5f });
    for (u32 s = 0; s < CAMPFIRE_ASH_SIDES; s++)
    {
        f32 a0 = 2.0f * MATH_PI * (f32)s / (f32)CAMPFIRE_ASH_SIDES, a1 = 2.0f * MATH_PI * (f32)(s + 1u) / (f32)CAMPFIRE_ASH_SIDES;
        float3 p0 = { Cos(a0) * 0.68f, 0.015f, Sin(a0) * 0.68f }, p1 = { Cos(a1) * 0.68f, 0.015f, Sin(a1) * 0.68f };
        u32 v0 = AddVertex(&parts[Ash], p0, up, (float2){ 0.5f + p0.x * 0.7f, 0.5f + p0.z * 0.7f });
        u32 v1 = AddVertex(&parts[Ash], p1, up, (float2){ 0.5f + p1.x * 0.7f, 0.5f + p1.z * 0.7f });
        AddTriangle(&parts[Ash], center, v0, v1);
    }

    SceneBundle* bundle = BuildBundle(parts, NumParts, "Campfire");
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, Logs, AddMaterial(bundle, BARK_ALBEDO, BARK_NORMAL, BARK_ROUGHNESS,
                                                                   PackColorToUint(140, 107, 87, 255)));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, LogEnds, AddMaterial(bundle, WOOD_RINGS, NULL, NULL, UCOLOR_WHITE));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, Stones, AddMaterial(bundle, ROCK_ALBEDO, ROCK_NORMAL, ROCK_MR,
                                                                     PackColorToUint(204, 204, 204, 255)));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, Ash, AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(13, 11, 10, 255)));
    for (u32 i = 0; i < NumParts; i++) PartFree(&parts[i]);
    return bundle;
}
