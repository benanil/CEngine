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

// The shapes below are written in meters. The character model stands about 3.5 world units tall, so a meter next to
// it is about 1.8 units, and the items are made larger still to read from the third person camera in the grass
static const f32 itemSizes[ItemProp_Count] = {
    [ItemProp_Stone] = 2.4f, [ItemProp_Stick]   = 2.5f, [ItemProp_Branch] = 2.5f, [ItemProp_Wood] = 2.2f,
    [ItemProp_Clay]  = 2.2f, [ItemProp_Berries] = 2.2f, [ItemProp_Fiber]  = 2.2f, [ItemProp_Sack] = 2.0f,
    [ItemProp_CarrotPlant] = 2.4f, [ItemProp_PotatoPlant] = 2.4f, [ItemProp_BeetPlant] = 2.4f, [ItemProp_PumpkinPlant] = 2.4f
};

// the bottom of every item sits at y = 0, sticks lie along x
SceneBundle* GenerateItemProp(u32 prop)
{
    static const char* names[ItemProp_Count] = {
        "ItemStone", "ItemStick", "ItemBranch", "ItemWood", "ItemClay", "ItemBerries", "ItemFiber", "ItemSack",
        "ItemCarrotPlant", "ItemPotatoPlant", "ItemBeetPlant", "ItemPumpkinPlant"
    };
    if (prop >= ItemProp_Count) { AX_WARN("unknown item prop %u", prop); return NULL; }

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
        case ItemProp_CarrotPlant: // a tuft of feathery leaves with the orange shoulder of the root at the middle
        case ItemProp_PotatoPlant: // a lower, broader bush of leaves with a few white flowers
        case ItemProp_BeetPlant:   // broad leaves, the red top of the root at the middle
        case ItemProp_PumpkinPlant: // wide low leaves around a big orange gourd
        {
            // blades, reach, height, radius of the leaves
            static const struct { u32 blades; f32 reachMin, reachMax, heightMin, heightMax, radius; } leaves[] = {
                [0] = { 9u, 0.08f, 0.18f, 0.34f, 0.5f, 0.012f },   // carrot
                [1] = { 7u, 0.14f, 0.28f, 0.2f, 0.32f, 0.02f },    // potato
                [2] = { 7u, 0.1f, 0.2f, 0.26f, 0.4f, 0.024f },     // beet
                [3] = { 6u, 0.22f, 0.4f, 0.1f, 0.2f, 0.026f }      // pumpkin
            };
            u32 kind = prop == ItemProp_CarrotPlant ? 0u : prop == ItemProp_PotatoPlant ? 1u : prop == ItemProp_BeetPlant ? 2u : 3u;
            numParts = 2u;
            u32 rng = 77u + 14u * kind;
            for (u32 i = 0; i < leaves[kind].blades; i++)
            {
                f32 angle = 2.0f * MATH_PI * (f32)i / (f32)leaves[kind].blades + PropRand(&rng, -0.25f, 0.25f);
                f32 reach = PropRand(&rng, leaves[kind].reachMin, leaves[kind].reachMax);
                f32 height = PropRand(&rng, leaves[kind].heightMin, leaves[kind].heightMax);
                AddLog(&parts[0], &parts[1], (float3){ 0.0f, 0.0f, 0.0f }, (float3){ Cos(angle) * reach, height, Sin(angle) * reach },
                       leaves[kind].radius, 60u + i);
            }
            if (kind == 0u || kind == 2u) AddStone(&parts[1], (float3){ 0.0f, 0.03f, 0.0f }, (float3){ 0.045f, 0.035f, 0.045f }, 70u + kind);
            else if (kind == 3u) AddStone(&parts[1], (float3){ 0.04f, 0.09f, 0.0f }, (float3){ 0.13f, 0.1f, 0.12f }, 75u);
            else for (u32 i = 0; i < 3u; i++)
            {
                f32 angle = 2.1f * (f32)i + 0.5f;
                AddStone(&parts[1], (float3){ Cos(angle) * 0.1f, 0.26f + 0.02f * (f32)i, Sin(angle) * 0.1f }, (float3){ 0.03f, 0.025f, 0.03f }, 80u + i);
            }
            break;
        }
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
    else if (prop >= ItemProp_CarrotPlant && prop <= ItemProp_PumpkinPlant)
    {
        const u32 leaf[4]  = { PackColorToUint(96, 148, 62, 255), PackColorToUint(70, 116, 54, 255), PackColorToUint(84, 128, 62, 255), PackColorToUint(88, 132, 58, 255) };
        const u32 shown[4] = { PackColorToUint(226, 120, 36, 255), PackColorToUint(236, 232, 214, 255), PackColorToUint(160, 36, 70, 255), PackColorToUint(232, 128, 34, 255) };
        first  = AddMaterial(bundle, NULL, NULL, NULL, leaf[prop - ItemProp_CarrotPlant]);
        second = AddMaterial(bundle, NULL, NULL, NULL, shown[prop - ItemProp_CarrotPlant]);
    }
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
