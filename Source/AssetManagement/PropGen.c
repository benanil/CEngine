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
#define PROP_MAX_PARTS     CACTUS_MAX_PIECES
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
#define ROCK_ALBEDO    "Assets/Foliage/Textures/RockGranite_Albedo.png"
#define ROCK_NORMAL    "Assets/Foliage/Textures/RockGranite_Normal.png"
#define ROCK_MR        "Assets/Foliage/Textures/RockGranite_MR.png"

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

// copies the parts into one bundle, a primitive per part. outBuilders may be NULL
static SceneBundle* BuildBundle(PropPart* parts, u32 numParts, const char* name, MeshBuilder* outBuilders)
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
    if (outBuilders) MemCopy(outBuilders, builders, sizeof(MeshBuilder) * numParts);
    return builders[0].bundle;
}

SceneBundle* GenerateTorch(void)
{
    PropPart parts[2];
    for (u32 i = 0; i < 2u; i++) PartInit(&parts[i]);
    AddLathe(&parts[0], torchStick, ARRAY_SIZE(torchStick), 0.0f, 3.0f);
    AddLathe(&parts[1], torchHead, ARRAY_SIZE(torchHead), 0.05f, 6.0f);

    SceneBundle* bundle = BuildBundle(parts, 2u, "Torch", NULL);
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

    SceneBundle* bundle = BuildBundle(parts, NumParts, "Campfire", NULL);
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, Logs, AddMaterial(bundle, BARK_ALBEDO, BARK_NORMAL, BARK_ROUGHNESS,
                                                                   PackColorToUint(140, 107, 87, 255)));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, LogEnds, AddMaterial(bundle, WOOD_RINGS, NULL, NULL, UCOLOR_WHITE));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, Stones, AddMaterial(bundle, ROCK_ALBEDO, ROCK_NORMAL, ROCK_MR,
                                                                     PackColorToUint(204, 204, 204, 255)));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, Ash, AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(13, 11, 10, 255)));
    for (u32 i = 0; i < NumParts; i++) PartFree(&parts[i]);
    return bundle;
}

//------------------------------------------------------------------------
// dead wood, in world units

#define LIMB_SIDES      18u
#define LIMB_MAX_POINTS 12u
#define DRIFT_ALBEDO    "Assets/Foliage/Textures/Driftwood_Albedo.png"
#define DRIFT_NORMAL    "Assets/Foliage/Textures/Driftwood_Normal.png"

typedef struct LimbDesc_
{
    const float3* points;
    const f32*    radii;
    u32 numPoints;
    f32 ridges; // bark or grain ridges, relative to the radius
    f32 twist;  // radians the ridges turn per unit of length
    f32 jagged; // how far the broken ends stick out, relative to the radius
    u32 seed;
} LimbDesc;

// a tube along a polyline with ridges around it and a broken cap on both ends
static void AddLimb(PropPart* side, PropPart* caps, const LimbDesc* limb)
{
    u32 n = Minu32(limb->numPoints, LIMB_MAX_POINTS);
    u32 row = LIMB_SIDES + 1u;
    u32 first = side->numVertices;
    float3 basis[LIMB_MAX_POINTS][3];
    float3 ring[2][LIMB_SIDES];
    f32 length = 0.0f;
    f32 offset[LIMB_SIDES];
    u32 rng = WangHash(limb->seed * 977u + 5u);
    for (u32 s = 0; s < LIMB_SIDES; s++) offset[s] = PropRand(&rng, -1.0f, 1.0f);

    for (u32 r = 0; r < n; r++)
    {
        float3 axis = F3Sub(limb->points[Minu32(r + 1u, n - 1u)], limb->points[r ? r - 1u : 0u]);
        BasisFromY(axis, basis[r]);
        // keep the frame from flipping between rings
        if (r)
        {
            float3 x = F3Sub(basis[r - 1u][0], F3MulF(basis[r][1], F3Dot(basis[r - 1u][0], basis[r][1])));
            basis[r][0] = F3NormSafe(x);
            basis[r][2] = F3Cross(basis[r][0], basis[r][1]);
            length += F3Len(F3Sub(limb->points[r], limb->points[r - 1u]));
        }
        for (u32 s = 0; s <= LIMB_SIDES; s++)
        {
            u32 w = s % LIMB_SIDES;
            f32 angle = 2.0f * MATH_PI * (f32)w / (f32)LIMB_SIDES;
            f32 turned = angle + length * limb->twist;
            f32 wave = 1.0f + limb->ridges * (Sin(turned * 4.0f + (f32)limb->seed) + 0.6f * Sin(turned * 7.0f - length * 2.0f) +
                                              0.7f * offset[(w + r * 3u) % LIMB_SIDES]);
            float3 around = F3Add(F3MulF(basis[r][0], Cos(angle)), F3MulF(basis[r][2], Sin(angle)));
            float3 position = F3Add(limb->points[r], F3MulF(around, limb->radii[r] * wave));
            // broken ends: splinters stick out along the axis
            if (r == 0u || r == n - 1u)
            {
                f32 out = (r ? 1.0f : -1.0f) * limb->jagged * limb->radii[r] * offset[(w * 5u + r) % LIMB_SIDES];
                position = F3Add(position, F3MulF(basis[r][1], out));
                ring[r ? 1 : 0][w] = position;
            }
            AddVertex(side, position, around, (float2){ 2.0f * (f32)s / (f32)LIMB_SIDES, length * 0.45f });
        }
    }
    for (u32 r = 0; r + 1u < n; r++)
    {
        for (u32 s = 0; s < LIMB_SIDES; s++)
        {
            u32 a = first + r * row + s;
            AddTriangle(side, a, a + row, a + row + 1u);
            AddTriangle(side, a, a + row + 1u, a + 1u);
        }
    }

    for (u32 e = 0; e < 2u; e++)
    {
        u32 r = e ? n - 1u : 0u;
        float3 normal = F3MulF(basis[r][1], e ? 1.0f : -1.0f);
        u32 center = AddVertex(caps, limb->points[r], normal, (float2){ 0.5f, 0.5f });
        u32 rim = caps->numVertices;
        for (u32 s = 0; s < LIMB_SIDES; s++)
        {
            f32 angle = 2.0f * MATH_PI * (f32)s / (f32)LIMB_SIDES;
            AddVertex(caps, ring[e][s], normal, (float2){ 0.5f + 0.5f * Cos(angle), 0.5f + 0.5f * Sin(angle) });
        }
        for (u32 s = 0; s < LIMB_SIDES; s++) AddTriangle(caps, center, rim + s, rim + (s + 1u) % LIMB_SIDES);
    }
}

// a fallen trunk with the stubs of its broken branches
static void BuildFallenLog(PropPart* bark, PropPart* ends)
{
    static const float3 spine[] = {
        { -3.20f, 0.52f, 0.00f }, { -2.45f, 0.50f, 0.06f }, { -1.40f, 0.47f, 0.10f }, { -0.30f, 0.45f, 0.03f },
        { 0.80f, 0.45f, -0.08f }, { 1.90f, 0.43f, -0.10f }, { 2.75f, 0.43f, -0.02f }, { 3.25f, 0.42f, 0.05f }
    };
    static const f32 radii[] = { 0.64f, 0.53f, 0.49f, 0.47f, 0.45f, 0.43f, 0.42f, 0.40f };
    AddLimb(bark, ends, &(LimbDesc){ spine, radii, ARRAY_SIZE(spine), 0.045f, 0.12f, 0.35f, 3u });

    static const float3 stubs[4][3] = {
        { { -1.7f, 0.60f,  0.10f }, { -1.55f, 0.95f,  0.50f }, { -1.35f, 1.20f,  0.72f } },
        { { -0.2f, 0.60f,  0.00f }, {  0.00f, 1.00f, -0.30f }, {  0.30f, 1.28f, -0.45f } },
        { {  1.2f, 0.45f, -0.10f }, {  1.45f, 0.55f, -0.60f }, {  1.75f, 0.60f, -1.00f } },
        { {  2.3f, 0.55f,  0.00f }, {  2.55f, 0.80f,  0.35f }, {  2.70f, 0.95f,  0.50f } }
    };
    static const f32 stubRadii[3] = { 0.19f, 0.13f, 0.10f };
    for (u32 i = 0; i < 4u; i++)
        AddLimb(bark, ends, &(LimbDesc){ stubs[i], stubRadii, 3u, 0.06f, 0.0f, 0.8f, 11u + i });
}

// a bleached, twisted branch with a spread of roots on the thick end
static void BuildDriftwood(PropPart* wood)
{
    static const float3 spine[] = {
        { -1.10f, 0.22f, 0.05f }, { -0.70f, 0.20f, -0.04f }, { -0.25f, 0.17f, -0.08f }, { 0.22f, 0.17f, 0.04f },
        { 0.65f, 0.22f, 0.14f }, { 1.05f, 0.18f, 0.08f }, { 1.45f, 0.10f, -0.06f }
    };
    static const f32 radii[] = { 0.26f, 0.19f, 0.15f, 0.13f, 0.11f, 0.08f, 0.025f };
    AddLimb(wood, wood, &(LimbDesc){ spine, radii, ARRAY_SIZE(spine), 0.11f, 3.2f, 0.5f, 7u });

    static const float3 limbs[6][4] = {
        { { -0.95f, 0.24f,  0.03f }, { -1.30f, 0.36f,  0.22f }, { -1.52f, 0.30f,  0.46f }, { -1.78f, 0.12f,  0.55f } },
        { { -0.95f, 0.22f,  0.00f }, { -1.34f, 0.24f, -0.20f }, { -1.60f, 0.14f, -0.30f }, { -1.90f, 0.06f, -0.52f } },
        { { -0.90f, 0.26f,  0.00f }, { -1.20f, 0.48f, -0.04f }, { -1.36f, 0.66f,  0.06f }, { -1.58f, 0.70f,  0.04f } },
        { { -0.20f, 0.18f, -0.07f }, {  0.12f, 0.32f, -0.34f }, {  0.30f, 0.52f, -0.52f }, {  0.58f, 0.60f, -0.62f } },
        { {  0.55f, 0.21f,  0.12f }, {  0.80f, 0.24f,  0.40f }, {  1.08f, 0.16f,  0.55f }, {  1.34f, 0.06f,  0.72f } },
        { {  0.20f, 0.19f,  0.03f }, {  0.34f, 0.40f,  0.10f }, {  0.52f, 0.50f,  0.22f }, {  0.56f, 0.64f,  0.30f } }
    };
    static const f32 limbRadii[6] = { 0.12f, 0.11f, 0.11f, 0.085f, 0.07f, 0.05f };
    for (u32 i = 0; i < 6u; i++)
    {
        f32 taper[4] = { limbRadii[i], limbRadii[i] * 0.72f, limbRadii[i] * 0.45f, limbRadii[i] * 0.12f };
        AddLimb(wood, wood, &(LimbDesc){ limbs[i], taper, 4u, 0.09f, 4.0f, 0.4f, 21u + i });
    }
}

SceneBundle* GenerateDeadwood(u32 kind)
{
    if (kind >= Deadwood_Count) { AX_WARN("unknown dead wood %u", kind); return NULL; }
    PropPart parts[2];
    for (u32 i = 0; i < 2u; i++) PartInit(&parts[i]);
    u32 numParts = 1u;
    SceneBundle* bundle;

    if (kind == Deadwood_Log)
    {
        numParts = 2u;
        BuildFallenLog(&parts[0], &parts[1]);
        bundle = BuildBundle(parts, numParts, "FallenLog", NULL);
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, 0u, AddMaterial(bundle, BARK_ALBEDO, BARK_NORMAL, BARK_ROUGHNESS,
                                                                     PackColorToUint(190, 170, 150, 255)));
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, 1u, AddMaterial(bundle, WOOD_RINGS, NULL, NULL,
                                                                     PackColorToUint(215, 195, 165, 255)));
    }
    else
    {
        BuildDriftwood(&parts[0]);
        bundle = BuildBundle(parts, numParts, "Driftwood", NULL);
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, 0u, AddMaterial(bundle, DRIFT_ALBEDO, DRIFT_NORMAL, NULL, UCOLOR_WHITE));
    }
    for (u32 i = 0; i < 2u; i++) PartFree(&parts[i]);
    return bundle;
}

//------------------------------------------------------------------------
// desert plants, in world units

#define CACTUS_RIBS       9u
#define CACTUS_SIDES      (CACTUS_RIBS * 4u)
#define CACTUS_MAX_POINTS 12u
#define CACTUS_STEM_POINTS 6u
#define CACTUS_MAX_STEMS  4u
#define SHRUB_TWIGS       16u
#define CACTUS_TILE       0.84f // world units of stem per texture tile, matches GenerateCactusTextures.py
#define CACTUS_ALBEDO     "Assets/Foliage/Textures/Cactus_Albedo.png"
#define CACTUS_NORMAL     "Assets/Foliage/Textures/Cactus_Normal.png"
#define CACTUS_ROUGHNESS  "Assets/Foliage/Textures/Cactus_Roughness.png"

typedef struct CactusStem_
{
    float3 points[CACTUS_STEM_POINTS];
    f32 radii[CACTUS_STEM_POINTS];
    u32 numPoints;
} CactusStem;

// a ribbed stem along a polyline, the last radius near zero closes the top. sides may be a sector of the ring
// (sideFirst, sideCount), startLength continues the texture of the stem this is a part of
static void AddCactusStem(PropPart* part, const float3* points, const f32* radii, u32 numPoints,
                          u32 sideFirst, u32 sideCount, f32 startLength)
{
    u32 n = Minu32(numPoints, CACTUS_MAX_POINTS);
    u32 row = sideCount + 1u;
    u32 first = part->numVertices;
    float3 basis[3];
    float3 right = F3Right();
    f32 length = startLength;

    for (u32 r = 0; r < n; r++)
    {
        if (r) length += F3Len(F3Sub(points[r], points[r - 1u]));
        float3 axis = F3Sub(points[Minu32(r + 1u, n - 1u)], points[r ? r - 1u : 0u]);
        BasisFromY(axis, basis);
        // carry the frame along the bend so the ribs do not twist
        float3 x = F3Sub(right, F3MulF(basis[1], F3Dot(right, basis[1])));
        right = F3NormSafe(x);
        float3 forward = F3Cross(right, basis[1]);
        for (u32 i = 0; i <= sideCount; i++)
        {
            u32 s = sideFirst + i;
            f32 angle = 2.0f * MATH_PI * (f32)(s % CACTUS_SIDES) / (f32)CACTUS_SIDES;
            f32 rib = 1.0f + 0.13f * Cos(angle * (f32)CACTUS_RIBS);
            float3 around = F3Add(F3MulF(right, Cos(angle)), F3MulF(forward, Sin(angle)));
            AddVertex(part, F3Add(points[r], F3MulF(around, radii[r] * rib)), around,
                      // one tile per rib. u runs along the tangent and v down, so the normal map is not mirrored
                      (float2){ (f32)((s32)CACTUS_SIDES - (s32)s) * (f32)CACTUS_RIBS / (f32)CACTUS_SIDES, -length / CACTUS_TILE });
        }
    }

    u32 firstIndex = part->numIndices;
    for (u32 r = 0; r + 1u < n; r++)
    {
        for (u32 s = 0; s < sideCount; s++)
        {
            u32 a = first + r * row + s;
            AddTriangle(part, a, a + row, a + row + 1u);
            AddTriangle(part, a, a + row + 1u, a + 1u);
        }
    }

    // normals from the faces so the ribs are lit
    float3* normals = part->normals;
    const float3* p = part->positions;
    for (u32 v = first; v < part->numVertices; v++) normals[v] = F3Zero();
    for (u32 i = firstIndex; i + 2u < part->numIndices; i += 3u)
    {
        u32 a = part->indices[i], b = part->indices[i + 1u], c = part->indices[i + 2u];
        float3 face = F3Cross(F3Sub(p[b], p[a]), F3Sub(p[c], p[a]));
        normals[a] = F3Add(normals[a], face);
        normals[b] = F3Add(normals[b], face);
        normals[c] = F3Add(normals[c], face);
    }
    for (u32 r = 0; r < n && sideCount == CACTUS_SIDES; r++) // weld the seam
    {
        u32 seamA = first + r * row, seamB = seamA + CACTUS_SIDES;
        normals[seamA] = normals[seamB] = F3Add(normals[seamA], normals[seamB]);
    }
    for (u32 v = first; v < part->numVertices; v++)
        normals[v] = F3NormSafe(normals[v]);
}

// out: the stems of a cactus, the trunk first. returns how many
static u32 SaguaroStems(CactusStem* stems, bool tall)
{
    f32 h = tall ? 11.0f : 8.0f;
    stems[0] = (CactusStem){
        .points = { { 0.0f, -0.2f, 0.0f }, { 0.0f, h * 0.3f, 0.0f }, { 0.05f, h * 0.65f, 0.0f }, { 0.08f, h * 0.93f, 0.0f },
                    { 0.08f, h * 0.98f, 0.0f }, { 0.08f, h, 0.0f } },
        .radii = { 0.50f, 0.60f, 0.56f, 0.46f, 0.28f, 0.02f },
        .numPoints = 6u
    };

    // arms leave the trunk sideways and turn up
    u32 numArms = tall ? 3u : 2u;
    for (u32 i = 0; i < numArms; i++)
    {
        f32 angle = 2.4f * (f32)i + (tall ? 0.7f : 0.0f);
        f32 base = h * (0.34f + 0.13f * (f32)i);
        f32 top = base + h * (0.34f - 0.06f * (f32)i);
        float3 side = { Cos(angle), 0.0f, Sin(angle) };
        stems[i + 1u] = (CactusStem){
            .points = { { 0.0f, base, 0.0f },
                        { side.x * 0.9f, base + 0.05f, side.z * 0.9f },
                        { side.x * 1.45f, base + 0.55f, side.z * 1.45f },
                        { side.x * 1.6f, base + 1.3f, side.z * 1.6f },
                        { side.x * 1.6f, top, side.z * 1.6f },
                        { side.x * 1.6f, top + 0.3f, side.z * 1.6f } },
            .radii = { 0.30f, 0.34f, 0.36f, 0.37f, 0.30f, 0.02f },
            .numPoints = 6u
        };
    }
    return numArms + 1u;
}

static u32 BarrelStems(CactusStem* stems)
{
    stems[0] = (CactusStem){
        .points = { { 0.0f, -0.15f, 0.0f }, { 0.0f, 0.15f, 0.0f }, { 0.0f, 0.55f, 0.0f }, { 0.0f, 0.95f, 0.0f },
                    { 0.0f, 1.2f, 0.0f }, { 0.0f, 1.28f, 0.0f } },
        .radii = { 0.40f, 0.62f, 0.72f, 0.60f, 0.32f, 0.02f },
        .numPoints = 6u
    };
    stems[1] = (CactusStem){
        .points = { { 0.8f, -0.1f, 0.3f }, { 0.8f, 0.2f, 0.3f }, { 0.8f, 0.48f, 0.3f }, { 0.8f, 0.55f, 0.3f } },
        .radii = { 0.22f, 0.34f, 0.22f, 0.02f },
        .numPoints = 4u
    };
    return 2u;
}

static u32 CactusStems(CactusStem* stems, u32 kind)
{
    if (kind == DesertPlant_Barrel) return BarrelStems(stems);
    return SaguaroStems(stems, kind == DesertPlant_SaguaroTall);
}

static void BuildCactus(PropPart* part, u32 kind)
{
    CactusStem stems[CACTUS_MAX_STEMS];
    u32 numStems = CactusStems(stems, kind);
    for (u32 i = 0; i < numStems; i++)
        AddCactusStem(part, stems[i].points, stems[i].radii, stems[i].numPoints, 0u, CACTUS_SIDES, 0.0f);
}

static f32 StemLength(const CactusStem* stem)
{
    f32 length = 0.0f;
    for (u32 i = 1; i < stem->numPoints; i++) length += F3Len(F3Sub(stem->points[i], stem->points[i - 1u]));
    return length;
}

// the point and radius at distance along the stem
static float3 StemAt(const CactusStem* stem, f32 distance, f32* radius)
{
    u32 i = 1u;
    f32 start = 0.0f, step = F3Len(F3Sub(stem->points[1], stem->points[0]));
    while (i + 1u < stem->numPoints && start + step < distance)
    {
        start += step;
        i++;
        step = F3Len(F3Sub(stem->points[i], stem->points[i - 1u]));
    }
    f32 t = step > 1.0e-6f ? Saturatef32((distance - start) / step) : 0.0f;
    *radius = stem->radii[i - 1u] + (stem->radii[i] - stem->radii[i - 1u]) * t;
    return F3Add(stem->points[i - 1u], F3MulF(F3Sub(stem->points[i], stem->points[i - 1u]), t));
}

// closes a cut end of the last stem part with a disc. its uvs sit on the pale felt of an areole, so it reads as flesh
static void AddCactusCap(PropPart* part, u32 rim, float3 center, float3 normal)
{
    u32 middle = AddVertex(part, center, normal, (float2){ 0.0f, 0.25f });
    u32 first = part->numVertices;
    for (u32 s = 0; s <= CACTUS_SIDES; s++)
    {
        f32 angle = 2.0f * MATH_PI * (f32)s / (f32)CACTUS_SIDES;
        AddVertex(part, part->positions[rim + s], normal, (float2){ 0.045f * Cos(angle), 0.25f + 0.022f * Sin(angle) });
    }
    for (u32 s = 0; s < CACTUS_SIDES; s++) AddTriangle(part, middle, first + s, first + s + 1u);
}

// the part of a stem between two distances along it, closed where it was cut
static void AddCactusSegment(PropPart* part, const CactusStem* stem, f32 from, f32 to)
{
    float3 points[CACTUS_MAX_POINTS];
    f32 radii[CACTUS_MAX_POINTS];
    u32 n = 0u;
    points[n] = StemAt(stem, from, &radii[n]);
    n++;
    f32 along = 0.0f;
    for (u32 i = 1; i + 1u < stem->numPoints; i++)
    {
        along += F3Len(F3Sub(stem->points[i], stem->points[i - 1u]));
        if (along <= from + 0.05f || along >= to - 0.05f) continue;
        points[n] = stem->points[i];
        radii[n++] = stem->radii[i];
    }
    points[n] = StemAt(stem, to, &radii[n]);
    n++;

    u32 first = part->numVertices;
    AddCactusStem(part, points, radii, n, 0u, CACTUS_SIDES, from);
    if (radii[0] > 0.05f) AddCactusCap(part, first, points[0], F3NormSafe(F3Sub(points[0], points[1])));
    if (radii[n - 1u] > 0.05f)
        AddCactusCap(part, first + (n - 1u) * (CACTUS_SIDES + 1u), points[n - 1u], F3NormSafe(F3Sub(points[n - 1u], points[n - 2u])));
}

SceneBundle* GenerateCactusPieces(u32 kind, MeshBuilder* outPieces, u32* outCount, u32* outSkinCount)
{
    if (kind > DesertPlant_Barrel) { AX_WARN("not a cactus %u", kind); return NULL; }
    PropPart parts[CACTUS_MAX_PIECES];
    for (u32 i = 0; i < CACTUS_MAX_PIECES; i++) PartInit(&parts[i]);
    CactusStem stems[CACTUS_MAX_STEMS];
    u32 numStems = CactusStems(stems, kind);
    u32 count = 0u, numLumps;

    if (kind == DesertPlant_Barrel)
    {
        // wedges around the big one, the pup splits in two
        static const u32 wedges[2] = { 6u, 2u };
        for (u32 i = 0; i < numStems; i++)
        {
            u32 sides = CACTUS_SIDES / wedges[i];
            for (u32 w = 0; w < wedges[i] && count < CACTUS_MAX_PIECES; w++)
                AddCactusStem(&parts[count++], stems[i].points, stems[i].radii, stems[i].numPoints, w * sides, sides, 0.0f);
        }
        numLumps = 6u;
    }
    else
    {
        // the trunk and the arms break into lengths
        u32 trunkSegments = kind == DesertPlant_SaguaroTall ? 5u : 4u;
        for (u32 i = 0; i < numStems; i++)
        {
            u32 segments = i ? 2u : trunkSegments;
            f32 length = StemLength(&stems[i]);
            for (u32 k = 0; k < segments && count < CACTUS_MAX_PIECES; k++)
                AddCactusSegment(&parts[count++], &stems[i], length * (f32)k / (f32)segments, length * (f32)(k + 1u) / (f32)segments);
        }
        numLumps = 5u;
    }

    // lumps of flesh from inside
    u32 skinCount = count;
    for (u32 i = 0; i < numLumps && count < CACTUS_MAX_PIECES; i++)
    {
        const CactusStem* stem = &stems[i % numStems];
        f32 radius;
        float3 center = StemAt(stem, StemLength(stem) * (0.2f + 0.6f * (f32)i / (f32)numLumps), &radius);
        f32 size = Maxf32(radius * 0.55f, 0.12f);
        AddStone(&parts[count++], center, (float3){ size, size * 0.7f, size * 0.9f }, 71u + i);
    }

    SceneBundle* bundle = BuildBundle(parts, count, "CactusPieces", outPieces);
    u32 flesh = AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(170, 200, 120, 255));
    for (u32 i = 0; i < count; i++) SceneBundle_SetPrimitiveMaterial(bundle, 0u, i, flesh);
    for (u32 i = 0; i < CACTUS_MAX_PIECES; i++) PartFree(&parts[i]);
    *outCount = count;
    *outSkinCount = skinCount; // the first pieces are skin, the caller gives them the cactus material
    return bundle;
}

// a bare, twisted trunk with a few broken limbs
static void BuildDeadTree(PropPart* wood)
{
    static const float3 trunk[] = {
        { 0.0f, -0.2f, 0.0f }, { 0.12f, 1.3f, 0.05f }, { -0.10f, 2.6f, 0.18f }, { 0.16f, 3.9f, 0.05f }, { 0.45f, 5.1f, -0.12f }
    };
    static const f32 radii[] = { 0.55f, 0.40f, 0.32f, 0.22f, 0.07f };
    AddLimb(wood, wood, &(LimbDesc){ trunk, radii, ARRAY_SIZE(trunk), 0.09f, 1.4f, 0.6f, 9u });

    static const float3 limbs[5][4] = {
        { { 0.00f, 2.0f,  0.10f }, {  0.85f, 2.7f,  0.30f }, {  1.60f, 2.9f,  0.25f }, {  2.25f, 3.6f,  0.45f } },
        { { -0.05f, 2.8f, 0.15f }, { -0.90f, 3.5f,  0.05f }, { -1.30f, 4.4f, -0.30f }, { -2.00f, 4.8f, -0.35f } },
        { { 0.10f, 3.6f,  0.08f }, {  0.20f, 4.3f,  0.85f }, {  0.05f, 5.1f,  1.20f }, {  0.20f, 5.7f,  1.70f } },
        { { 0.20f, 4.0f,  0.04f }, {  0.90f, 4.6f, -0.60f }, {  1.05f, 5.5f, -0.80f }, {  1.60f, 6.1f, -1.05f } },
        { { -0.02f, 1.2f, 0.00f }, { -0.60f, 1.5f, -0.55f }, { -0.95f, 1.5f, -0.95f }, { -1.25f, 1.8f, -1.20f } }
    };
    static const f32 limbRadii[5] = { 0.20f, 0.19f, 0.15f, 0.13f, 0.12f };
    for (u32 i = 0; i < 5u; i++)
    {
        f32 taper[4] = { limbRadii[i], limbRadii[i] * 0.7f, limbRadii[i] * 0.45f, limbRadii[i] * 0.1f };
        AddLimb(wood, wood, &(LimbDesc){ limbs[i], taper, 4u, 0.1f, 3.0f, 0.5f, 31u + i });
    }
}

// thin dry twigs fanning out of one root
static void BuildDryShrub(PropPart* wood)
{
    u32 rng = WangHash(1234u);
    for (u32 i = 0; i < SHRUB_TWIGS; i++)
    {
        f32 angle = 2.0f * MATH_PI * (f32)i / (f32)SHRUB_TWIGS + PropRand(&rng, -0.3f, 0.3f);
        f32 reach = PropRand(&rng, 0.6f, 1.4f), height = PropRand(&rng, 0.5f, 1.5f);
        float3 side = { Cos(angle), 0.0f, Sin(angle) };
        float3 twig[3] = {
            { 0.0f, -0.05f, 0.0f },
            { side.x * reach * 0.4f, height * 0.65f, side.z * reach * 0.4f },
            { side.x * reach, height, side.z * reach }
        };
        static const f32 radii[3] = { 0.06f, 0.035f, 0.008f };
        AddLimb(wood, wood, &(LimbDesc){ twig, radii, 3u, 0.05f, 0.0f, 0.3f, 61u + i });
    }
}

SceneBundle* GenerateDesertPlant(u32 kind)
{
    static const char* names[DesertPlant_Count] = { "Saguaro", "SaguaroTall", "BarrelCactus", "DeadTree", "DryShrub" };
    if (kind >= DesertPlant_Count) { AX_WARN("unknown desert plant %u", kind); return NULL; }
    PropPart part;
    PartInit(&part);

    switch (kind)
    {
        case DesertPlant_Saguaro:
        case DesertPlant_SaguaroTall:
        case DesertPlant_Barrel:      BuildCactus(&part, kind);   break;
        case DesertPlant_DeadTree:    BuildDeadTree(&part);       break;
        default:                      BuildDryShrub(&part);       break;
    }

    SceneBundle* bundle = BuildBundle(&part, 1u, names[kind], NULL);
    bool cactus = kind <= DesertPlant_Barrel;
    u32 color = kind == DesertPlant_Barrel ? PackColorToUint(255, 235, 175, 255) // yellower skin
              : UCOLOR_WHITE;
    u32 material = cactus ? AddMaterial(bundle, CACTUS_ALBEDO, CACTUS_NORMAL, CACTUS_ROUGHNESS, color)
                          : AddMaterial(bundle, DRIFT_ALBEDO, DRIFT_NORMAL, NULL, PackColorToUint(205, 180, 150, 255));
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, 0u, material);
    PartFree(&part);
    return bundle;
}

//------------------------------------------------------------------------
// the wild vegetables of the green land, standing. in world units (the character is 3.5 tall), y = 0 is the ground.
// three parts each: the leaves, what gives the plant away (root, gourd, tubers) and a detail (stalk, flowers)

#define CROP_PARTS      3u
#define LEAF_SEGMENTS   12u

// a flat leaf seen from both sides: from base along out, rising by rise and bending down by droop toward the tip,
// widest a third of the way. lift raises the two edges, a shallow fold along the midrib. lobes waves the outline
// (0: a smooth leaf, up to 0.3: deeply toothed)
static void AddLeaf(PropPart* part, float3 base, float3 out, f32 length, f32 rise, f32 droop, f32 width, f32 lift, f32 lobes)
{
    float3 side = F3NormSafe(F3Cross((float3){ 0.0f, 1.0f, 0.0f }, out));
    float3 spine[LEAF_SEGMENTS + 1u];
    f32 wide[LEAF_SEGMENTS + 1u];
    for (u32 i = 0; i <= LEAF_SEGMENTS; i++)
    {
        f32 t = (f32)i / (f32)LEAF_SEGMENTS;
        spine[i] = F3Add(base, F3MulF(out, length * t));
        spine[i].y += rise * t - droop * t * t;
        wide[i] = width * 0.5f * Sin(MATH_PI * (0.08f + 0.92f * t)) * (1.15f - 0.3f * t) * (1.0f + lobes * Sin(MATH_PI * 6.0f * t));
    }
    wide[LEAF_SEGMENTS] = 0.0f;
    for (u32 face = 0; face < 2u; face++)
    {
        f32 up = face ? -1.0f : 1.0f;
        u32 first = part->numVertices;
        for (u32 i = 0; i <= LEAF_SEGMENTS; i++)
        {
            float3 along = F3Sub(spine[Minu32(i + 1u, LEAF_SEGMENTS)], spine[i ? i - 1u : 0u]);
            float3 normal = F3MulF(F3NormSafe(F3Cross(along, side)), up);
            if (normal.y * up < 0.0f) normal = F3MulF(normal, -1.0f);
            f32 v = (f32)i / (f32)LEAF_SEGMENTS;
            for (u32 k = 0; k < 3u; k++) // edge, midrib, edge
            {
                f32 across = (f32)k - 1.0f;
                float3 p = F3Add(spine[i], F3MulF(side, across * wide[i]));
                p.y += Absf32(across) * lift * wide[i];
                AddVertex(part, p, normal, (float2){ (f32)k * 0.5f, v });
            }
        }
        for (u32 i = 0; i < LEAF_SEGMENTS; i++)
            for (u32 k = 0; k < 2u; k++)
            {
                u32 a = first + i * 3u + k;
                AddTriangle(part, a, a + 3u, a + 4u);
                AddTriangle(part, a, a + 4u, a + 1u);
            }
    }
}

// a thin round stem from a to b, radius ra to rb
static void AddStalk(PropPart* part, float3 a, float3 b, f32 ra, f32 rb)
{
    float3 basis[3];
    BasisFromY(F3Sub(b, a), basis);
    f32 length = F3Len(F3Sub(b, a));
    u32 first = part->numVertices;
    const u32 sides = 6u;
    for (u32 r = 0; r < 2u; r++)
        for (u32 s = 0; s <= sides; s++)
        {
            f32 angle = 2.0f * MATH_PI * (f32)s / (f32)sides, radius = r ? rb : ra;
            float3 around = { Cos(angle), 0.0f, Sin(angle) };
            float3 local = { around.x * radius, (f32)r * length, around.z * radius };
            AddVertex(part, ToBasis(basis, local, a), ToBasis(basis, around, F3Zero()), (float2){ (f32)s / (f32)sides, (f32)r });
        }
    for (u32 s = 0; s < sides; s++)
    {
        u32 i = first + s;
        AddTriangle(part, i, i + sides + 1u, i + sides + 2u);
        AddTriangle(part, i, i + sides + 2u, i + 1u);
    }
}

// a round body: radius across, half height, ribs deep grooves (0: smooth), taper pulls the lower half to a point
static void AddBody(PropPart* part, float3 center, f32 radius, f32 half, u32 ribs, f32 groove, f32 taper)
{
    const u32 rings = radius < 0.18f ? 7u : 14u, sides = radius < 0.18f ? 14u : 40u; // small ones need no more
    u32 first = part->numVertices;
    for (u32 r = 0; r <= rings; r++)
    {
        f32 phi = MATH_PI * (f32)r / (f32)rings; // from the top
        f32 y = Cos(phi), ring = Sin(phi);
        if (y < 0.0f) ring *= 1.0f + y * taper;
        for (u32 s = 0; s <= sides; s++)
        {
            f32 angle = 2.0f * MATH_PI * (f32)s / (f32)sides;
            f32 rib = ribs ? 1.0f - groove + groove * Absf32(Sin(angle * (f32)ribs * 0.5f)) : 1.0f;
            float3 p = { Cos(angle) * ring * radius * rib, y * half * (ribs ? 0.85f + 0.15f * rib : 1.0f), Sin(angle) * ring * radius * rib };
            float3 n = F3NormSafe((float3){ p.x / (radius * radius), p.y / (half * half), p.z / (radius * radius) });
            // a ribbed body has the texture once per rib, its grooves lie on the groove of the mesh
            f32 around = ribs ? (f32)ribs * 0.5f : 3.0f;
            AddVertex(part, F3Add(center, p), n, (float2){ (f32)s / (f32)sides * around, (f32)r / (f32)rings * (ribs ? 1.0f : 2.0f) });
        }
    }
    for (u32 r = 0; r < rings; r++)
        for (u32 s = 0; s < sides; s++)
        {
            u32 a = first + r * (sides + 1u) + s;
            AddTriangle(part, a, a + sides + 1u, a + sides + 2u);
            AddTriangle(part, a, a + sides + 2u, a + 1u);
        }
}

static float3 Around(f32 angle) { return (float3){ Cos(angle), 0.0f, Sin(angle) }; }

// a bright orange shoulder pushing out of the ground under a tall feathery crown
static void BuildCarrotPlant(PropPart* parts, u32* rng)
{
    AddBody(&parts[1], (float3){ 0.0f, 0.12f, 0.0f }, 0.2f, 0.26f, 0u, 0.0f, 0.55f);
    for (u32 f = 0; f < 7u; f++)
    {
        float3 out = Around(2.0f * MATH_PI * (f32)f / 7.0f + PropRand(rng, -0.3f, 0.3f));
        f32 reach = PropRand(rng, 0.25f, 0.55f), height = PropRand(rng, 0.75f, 1.05f);
        float3 base = { out.x * 0.05f, 0.34f, out.z * 0.05f };
        float3 tip = F3Add(base, (float3){ out.x * reach, height, out.z * reach });
        AddStalk(&parts[0], base, tip, 0.022f, 0.006f);
        for (u32 l = 1; l <= 5u; l++) // leaflets in pairs, shorter toward the tip
        {
            f32 t = (f32)l / 5.5f;
            float3 at = F3Add(base, F3MulF(F3Sub(tip, base), t));
            float3 across = { -out.z, 0.0f, out.x };
            for (u32 s = 0; s < 2u; s++)
            {
                float3 dir = F3NormSafe(F3Add(F3MulF(across, s ? 1.0f : -1.0f), F3MulF(out, 0.55f)));
                AddLeaf(&parts[0], at, dir, 0.27f * (1.15f - t * 0.7f), 0.08f, 0.05f, 0.075f, 0.2f, 0.28f);
            }
        }
        AddLeaf(&parts[0], tip, out, 0.14f, 0.06f, 0.02f, 0.065f, 0.2f, 0.28f);
    }
}

// a leafy bush with white flowers, tan potatoes lying open at its foot
static void BuildPotatoPlant(PropPart* parts, u32* rng)
{
    for (u32 s = 0; s < 8u; s++)
    {
        float3 out = Around(2.0f * MATH_PI * (f32)s / 8.0f + PropRand(rng, -0.25f, 0.25f));
        f32 reach = PropRand(rng, 0.2f, 0.42f), height = PropRand(rng, 0.4f, 0.75f);
        float3 tip = { out.x * reach, height, out.z * reach };
        AddStalk(&parts[0], (float3){ 0.0f, 0.0f, 0.0f }, tip, 0.028f, 0.012f);
        for (u32 l = 0; l < 3u; l++)
        {
            float3 dir = F3NormSafe(F3Add(out, F3MulF((float3){ -out.z, 0.0f, out.x }, (f32)l - 1.0f)));
            float3 at = F3MulF(tip, l == 1u ? 1.0f : 0.7f);
            AddLeaf(&parts[0], at, dir, PropRand(rng, 0.24f, 0.32f), 0.04f, 0.12f, 0.19f, 0.18f, 0.08f);
            AddLeaf(&parts[0], F3MulF(tip, 0.4f), F3NormSafe(F3Add(out, F3MulF((float3){ -out.z, 0.0f, out.x }, (f32)l - 1.0f))), 0.17f, 0.04f, 0.08f, 0.12f, 0.18f, 0.08f);
        }
        if (s & 1u) continue;
        float3 head = { tip.x * 0.95f, tip.y + 0.14f, tip.z * 0.95f };
        AddStalk(&parts[0], tip, head, 0.01f, 0.008f);
        for (u32 p = 0; p < 5u; p++)
            AddLeaf(&parts[2], head, Around(2.0f * MATH_PI * (f32)p / 5.0f), 0.11f, 0.03f, 0.01f, 0.085f, 0.1f, 0.0f);
        AddBody(&parts[1], (float3){ head.x, head.y + 0.015f, head.z }, 0.028f, 0.022f, 0u, 0.0f, 0.0f);
    }
    for (u32 i = 0; i < 4u; i++)
    {
        float3 at = Around(1.7f * (f32)i + 0.4f);
        AddBody(&parts[1], (float3){ at.x * 0.34f, 0.08f, at.z * 0.34f }, PropRand(rng, 0.12f, 0.16f), 0.095f, 0u, 0.0f, 0.0f);
    }
}

// a dark red root standing half out of the ground, broad leaves on red stems
static void BuildBeetPlant(PropPart* parts, u32* rng)
{
    AddBody(&parts[1], (float3){ 0.0f, 0.17f, 0.0f }, 0.28f, 0.24f, 0u, 0.0f, 0.3f);
    AddStalk(&parts[1], (float3){ 0.24f, 0.05f, 0.0f }, (float3){ 0.46f, 0.015f, 0.05f }, 0.02f, 0.004f);
    for (u32 f = 0; f < 7u; f++)
    {
        float3 out = Around(2.0f * MATH_PI * (f32)f / 7.0f + PropRand(rng, -0.3f, 0.3f));
        f32 reach = PropRand(rng, 0.14f, 0.34f), height = PropRand(rng, 0.38f, 0.62f);
        float3 base = { out.x * 0.08f, 0.36f, out.z * 0.08f };
        float3 tip = F3Add(base, (float3){ out.x * reach, height, out.z * reach });
        AddStalk(&parts[2], base, tip, 0.028f, 0.018f);
        float3 midrib = { tip.x, tip.y + 0.006f, tip.z };
        AddLeaf(&parts[0], tip, out, 0.46f, 0.14f, 0.2f, 0.28f, 0.22f, 0.07f);
        AddLeaf(&parts[2], midrib, out, 0.36f, 0.109f, 0.125f, 0.03f, 0.0f, 0.0f);
    }
}

// a big ribbed orange gourd with a stalk, a small one beside it, wide leaves around them
static void BuildPumpkinPlant(PropPart* parts, u32* rng)
{
    AddBody(&parts[1], (float3){ 0.05f, 0.34f, 0.0f }, 0.52f, 0.36f, 10u, 0.14f, 0.0f);
    AddBody(&parts[1], (float3){ -0.52f, 0.14f, 0.34f }, 0.21f, 0.15f, 9u, 0.14f, 0.0f);
    AddStalk(&parts[2], (float3){ 0.05f, 0.66f, 0.0f }, (float3){ 0.09f, 0.83f, 0.01f }, 0.075f, 0.05f);
    AddStalk(&parts[2], (float3){ 0.09f, 0.83f, 0.01f }, (float3){ 0.2f, 0.9f, 0.03f }, 0.05f, 0.035f);
    AddStalk(&parts[2], (float3){ -0.52f, 0.27f, 0.34f }, (float3){ -0.5f, 0.36f, 0.35f }, 0.035f, 0.025f);
    // a low carpet of big toothed leaves in two rings, the outer ones lie almost on the ground
    for (u32 f = 0; f < 13u; f++)
    {
        bool inner = f >= 7u;
        float3 out = Around(2.0f * MATH_PI * (f32)f / (inner ? 6.0f : 7.0f) + (inner ? 0.05f : 0.5f) + PropRand(rng, -0.25f, 0.25f));
        f32 from = inner ? PropRand(rng, 0.42f, 0.55f) : PropRand(rng, 0.7f, 0.95f);
        float3 at = { out.x * from, inner ? PropRand(rng, 0.2f, 0.34f) : PropRand(rng, 0.07f, 0.16f), out.z * from };
        float3 elbow = { at.x * 0.6f, at.y + 0.05f, at.z * 0.6f };
        AddStalk(&parts[0], (float3){ 0.0f, 0.02f, 0.0f }, elbow, 0.03f, 0.022f);
        AddStalk(&parts[0], elbow, at, 0.022f, 0.012f);
        f32 size = PropRand(rng, 0.4f, 0.54f);
        AddLeaf(&parts[0], at, out, size, 0.12f, 0.16f, size * 1.1f, 0.3f, 0.2f);
    }
}

//------------------------------------------------------------------------
// the textures of the crops, made here: brightness that the color of the material is multiplied with

#define CROP_TEXTURE 128u
typedef enum CropTexture_ { CropTexture_Leaf, CropTexture_Rib, CropTexture_Root, CropTexture_Count } CropTexture;

static f32 CropHash(u32 x, u32 y, u32 seed) { return (f32)(WangHash(x + y * 131u + seed * 7919u) & 0xFFFFu) * (1.0f / 65535.0f); }

// smooth noise that repeats across the texture, cells a side
static f32 CropNoise(f32 u, f32 v, u32 cells, u32 seed)
{
    f32 x = u * (f32)cells, y = v * (f32)cells;
    u32 x0 = (u32)x, y0 = (u32)y;
    f32 fx = x - (f32)x0, fy = y - (f32)y0;
    fx = fx * fx * (3.0f - 2.0f * fx);
    fy = fy * fy * (3.0f - 2.0f * fy);
    u32 xa = x0 % cells, xb = (x0 + 1u) % cells, ya = y0 % cells, yb = (y0 + 1u) % cells;
    f32 top = CropHash(xa, ya, seed) + (CropHash(xb, ya, seed) - CropHash(xa, ya, seed)) * fx;
    f32 bottom = CropHash(xa, yb, seed) + (CropHash(xb, yb, seed) - CropHash(xa, yb, seed)) * fx;
    return top + (bottom - top) * fy;
}

static TextureRef CropImage(SceneBundle* bundle, CropTexture kind)
{
    static u32 pixels[CROP_TEXTURE * CROP_TEXTURE];
    for (u32 y = 0; y < CROP_TEXTURE; y++)
        for (u32 x = 0; x < CROP_TEXTURE; x++)
        {
            f32 u = (f32)x / (f32)CROP_TEXTURE, v = (f32)y / (f32)CROP_TEXTURE;
            f32 mottle = CropNoise(u, v, 8u, 1u) * 0.6f + CropNoise(u, v, 32u, 2u) * 0.4f - 0.5f;
            f32 r, g, b;
            if (kind == CropTexture_Leaf) // u across with the midrib in the middle, v from the stem to the tip
            {
                f32 across = Absf32(u - 0.5f) * 2.0f;
                f32 light = 0.86f + mottle * 0.3f - across * across * 0.14f;
                f32 side = (v - across * 0.22f) * 6.0f;
                side -= (f32)(s32)(side + 4.0f) - 4.0f;
                if (side < 0.1f && across < 0.85f) light += 0.17f * (1.0f - across);
                if (across < 0.05f) light = 1.0f - v * 0.12f;
                f32 dry = Saturatef32((across - 0.75f) * 4.0f) * Saturatef32(CropNoise(u, v, 6u, 3u) * 3.0f - 1.6f);
                r = light + dry * 0.35f; g = light + dry * 0.08f; b = light * (1.0f - dry * 0.4f);
            }
            else if (kind == CropTexture_Rib) // one rib: dark in the grooves at both sides, streaks along it
            {
                f32 ridge = Sqrtf(Maxf32(Sin(MATH_PI * u), 0.0f));
                f32 streak = CropNoise(u, v * 0.125f, 24u, 4u) - 0.5f;
                f32 light = 0.6f + 0.36f * ridge + streak * 0.2f + mottle * 0.16f;
                f32 pale = Saturatef32(CropNoise(u, v, 40u, 5u) * 4.0f - 3.0f);
                r = light + pale * 0.1f; g = light + pale * 0.22f; b = light;
            }
            else // a root or a tuber: faint rings, dirt and pits
            {
                f32 ring = CropNoise(u * 0.25f, v, 24u, 6u) - 0.5f;
                f32 pit = Saturatef32(CropNoise(u, v, 40u, 7u) * 5.0f - 3.8f);
                f32 light = 0.9f + ring * 0.24f + mottle * 0.28f - pit * 0.35f;
                r = light; g = light * 0.99f; b = light * 0.97f;
            }
            pixels[y * CROP_TEXTURE + x] = PackColorToUint((u32)(Saturatef32(r) * 255.0f), (u32)(Saturatef32(g) * 255.0f),
                                                           (u32)(Saturatef32(b) * 255.0f), 255u);
        }
    return SceneBundle_AddImageMemory(bundle, pixels, CROP_TEXTURE, CROP_TEXTURE);
}

static SceneBundle* GenerateCropPlant(u32 prop, const char* name)
{
    PropPart parts[CROP_PARTS];
    for (u32 i = 0; i < CROP_PARTS; i++) PartInit(&parts[i]);
    u32 kind = prop - ItemProp_CarrotPlant;
    u32 rng = 77u + 14u * kind;
    static void (*const builders[4])(PropPart*, u32*) = { BuildCarrotPlant, BuildPotatoPlant, BuildBeetPlant, BuildPumpkinPlant };
    builders[kind](parts, &rng);

    // a part of a mesh may not be empty, the carrot has no detail
    u32 numParts = parts[2].numIndices ? CROP_PARTS : CROP_PARTS - 1u;
    SceneBundle* bundle = BuildBundle(parts, numParts, name, NULL);
    const u32 colors[4][CROP_PARTS] = {
        // earthy rather than pure hues, they stand next to the grass and the soil
        { PackColorToUint(118, 158,  66, 255), PackColorToUint(226, 112,  38, 255), PackColorToUint(255, 255, 255, 255) },
        { PackColorToUint( 94, 134,  62, 255), PackColorToUint(190, 156, 108, 255), PackColorToUint(240, 238, 228, 255) },
        { PackColorToUint( 98, 136,  64, 255), PackColorToUint(122,  34,  62, 255), PackColorToUint(166,  48,  76, 255) },
        { PackColorToUint(112, 144,  62, 255), PackColorToUint(214, 116,  34, 255), PackColorToUint(134, 126,  76, 255) }
    };
    // leaves, then what gives the plant away, then the detail
    const CropTexture textures[4][CROP_PARTS] = {
        { CropTexture_Leaf, CropTexture_Root, CropTexture_Root }, { CropTexture_Leaf, CropTexture_Root, CropTexture_Leaf },
        { CropTexture_Leaf, CropTexture_Root, CropTexture_Leaf }, { CropTexture_Leaf, CropTexture_Rib, CropTexture_Root }
    };
    TextureRef images[CropTexture_Count] = { TEXTURE_REF_NONE, TEXTURE_REF_NONE, TEXTURE_REF_NONE };
    for (u32 i = 0; i < numParts; i++)
    {
        CropTexture t = textures[kind][i];
        if (images[t] == TEXTURE_REF_NONE) images[t] = CropImage(bundle, t);
        MaterialDesc material = MaterialDesc_Default();
        material.baseColorTexture = images[t];
        material.baseColor   = colors[kind][i];
        material.metallic    = 0.0f;
        material.roughness   = t == CropTexture_Rib ? 0.6f : 0.95f;
        material.doubleSided = true;
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, i, SceneBundle_AddMaterial(bundle, &material));
    }
    for (u32 i = 0; i < CROP_PARTS; i++) PartFree(&parts[i]);
    return bundle;
}

// The shapes below are written in meters. The character model stands about 3.5 world units tall, so a meter next to
// it is about 1.8 units, and the items are made larger still to read from the third person camera in the grass
static const f32 itemSizes[ItemProp_Count] = {
    [ItemProp_Stone] = 2.4f, [ItemProp_Stick]   = 2.5f, [ItemProp_Branch] = 2.5f, [ItemProp_Wood] = 2.2f,
    [ItemProp_Clay]  = 2.2f, [ItemProp_Berries] = 2.2f, [ItemProp_Fiber]  = 2.2f, [ItemProp_Sack] = 2.0f
};

// the bottom of every item sits at y = 0, sticks lie along x
SceneBundle* GenerateItemProp(u32 prop)
{
    static const char* names[ItemProp_Count] = {
        "ItemStone", "ItemStick", "ItemBranch", "ItemWood", "ItemClay", "ItemBerries", "ItemFiber", "ItemSack",
        "ItemCarrotPlant", "ItemPotatoPlant", "ItemBeetPlant", "ItemPumpkinPlant"
    };
    if (prop >= ItemProp_Count) { AX_WARN("unknown item prop %u", prop); return NULL; }
    if (prop >= ItemProp_CarrotPlant) return GenerateCropPlant(prop, names[prop]);

    PropPart parts[2];
    for (u32 i = 0; i < 2u; i++) PartInit(&parts[i]);
    u32 numParts = 1u;

    switch (prop)
    {
        case ItemProp_Stone: AddStone(&parts[0], (float3){ 0.0f, 0.06f, 0.0f }, (float3){ 0.15f, 0.1f, 0.13f }, 3u); break;
        case ItemProp_Clay:  AddStone(&parts[0], (float3){ 0.0f, 0.04f, 0.0f }, (float3){ 0.17f, 0.08f, 0.15f }, 11u); break;
        case ItemProp_Sack:  AddStone(&parts[0], (float3){ 0.0f, 0.11f, 0.0f }, (float3){ 0.16f, 0.13f, 0.16f }, 29u); break;
        case ItemProp_Stick:
            numParts = 2u;
            AddLog(&parts[0], &parts[1], (float3){ -0.36f, 0.035f, 0.0f }, (float3){ 0.36f, 0.05f, 0.03f }, 0.042f, 1u);
            AddLog(&parts[0], &parts[1], (float3){ 0.04f, 0.04f, 0.01f }, (float3){ 0.22f, 0.055f, -0.16f }, 0.026f, 2u);
            break;
        case ItemProp_Branch:
            numParts = 2u;
            AddLog(&parts[0], &parts[1], (float3){ -0.65f, 0.055f, 0.0f }, (float3){ 0.6f, 0.08f, 0.05f }, 0.068f, 4u);
            AddLog(&parts[0], &parts[1], (float3){ -0.1f, 0.06f, 0.02f }, (float3){ 0.25f, 0.095f, -0.34f }, 0.04f, 5u);
            AddLog(&parts[0], &parts[1], (float3){ 0.2f, 0.065f, 0.04f }, (float3){ 0.55f, 0.11f, 0.3f }, 0.034f, 6u);
            break;
        case ItemProp_Wood:
            numParts = 2u;
            AddLog(&parts[0], &parts[1], (float3){ -0.25f, 0.085f, -0.09f }, (float3){ 0.25f, 0.085f, -0.08f }, 0.085f, 7u);
            AddLog(&parts[0], &parts[1], (float3){ -0.22f, 0.075f, 0.09f }, (float3){ 0.28f, 0.075f, 0.11f }, 0.075f, 8u);
            break;
        case ItemProp_Berries:
            for (u32 i = 0; i < 6u; i++)
            {
                f32 angle = 2.0f * MATH_PI * (f32)i / 6.0f;
                f32 ring = i ? 0.075f : 0.0f;
                AddStone(&parts[0], (float3){ Cos(angle) * ring, i ? 0.045f : 0.1f, Sin(angle) * ring },
                         (float3){ 0.045f, 0.045f, 0.045f }, 41u + i);
            }
            break;
        case ItemProp_Fiber:
            numParts = 2u;
            for (u32 i = 0; i < 5u; i++)
            {
                f32 z = ((f32)i - 2.0f) * 0.035f;
                AddLog(&parts[0], &parts[1], (float3){ -0.26f, 0.025f + 0.008f * (f32)(i & 1u), z * 1.6f },
                       (float3){ 0.26f, 0.025f, z * 0.5f }, 0.015f, 50u + i);
            }
            break;
        default: break;
    }

    for (u32 i = 0; i < numParts; i++)
        for (u32 v = 0; v < parts[i].numVertices; v++)
            parts[i].positions[v] = F3MulF(parts[i].positions[v], itemSizes[prop]);
    // bark and rock keep their grain size, the second part is the log ends with one ring texture each
    for (u32 v = 0; v < parts[0].numVertices; v++)
        parts[0].uvs[v] = (float2){ parts[0].uvs[v].x * itemSizes[prop], parts[0].uvs[v].y * itemSizes[prop] };

    SceneBundle* bundle = BuildBundle(parts, numParts, names[prop], NULL);
    u32 first, second = 0u;
    if (prop == ItemProp_Stone)
        first = AddMaterial(bundle, ROCK_ALBEDO, ROCK_NORMAL, ROCK_MR, UCOLOR_WHITE);
    else if (prop == ItemProp_Clay)
        first = AddMaterial(bundle, ROCK_ALBEDO, ROCK_NORMAL, ROCK_MR, PackColorToUint(230, 135, 100, 255));
    else if (prop == ItemProp_Sack)
        first = AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(120, 92, 58, 255));
    else if (prop == ItemProp_Berries)
        first = AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(150, 30, 70, 255));
    else if (prop == ItemProp_Fiber)
    {
        first  = AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(118, 150, 66, 255));
        second = AddMaterial(bundle, NULL, NULL, NULL, PackColorToUint(150, 170, 90, 255));
    }
    else
    {
        first  = AddMaterial(bundle, BARK_ALBEDO, BARK_NORMAL, BARK_ROUGHNESS, PackColorToUint(225, 200, 170, 255));
        second = AddMaterial(bundle, WOOD_RINGS, NULL, NULL, UCOLOR_WHITE);
    }
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, 0u, first);
    if (numParts > 1u) SceneBundle_SetPrimitiveMaterial(bundle, 0u, 1u, second);

    for (u32 i = 0; i < 2u; i++) PartFree(&parts[i]);
    return bundle;
}
