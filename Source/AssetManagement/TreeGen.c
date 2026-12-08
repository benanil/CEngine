// Procedural trees: trunk and branch tubes plus leaf cards.
// Ported from cosmo_tree_gen, Copyright (c) 2026 CosmonautFrog, MIT License
// (Assets/Foliage/CosmoTree/LICENSE.md). https://github.com/FrogCosmonaut/cosmo_tree_gen
#include "Include/AssetManager.h"
#include "Include/SceneBundleAuthoring.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Random.h"
#include "Include/FileSystem.h"
#include "Include/Algorithm.h"
#include "Math/Perlin.h"
#include "Extern/stb/stb_image.h"

#define TREE_MAX_BRANCHES      1024u
#define TREE_MAX_POINTS        24u     // trunk: 3 * quality + 1, branch: segments + 1
#define TREE_MAX_TUBE_POINTS   96u     // branch plus its chain of terminal branches
#define TREE_MAX_PART_VERTICES (1u << 17)
#define TREE_MAX_PART_INDICES  (TREE_MAX_PART_VERTICES * 3u)
#define TREE_FLARE_RINGS       4u
#define TREE_MAX_PARTS         3u      // bark, leaves, impostor
// lods switch like a mesh of this many indices: lod 1 around 45 m, the impostor around 90 m
#define TREE_LOD_REFERENCE     12000u
#define TREE_LEAF_KEEP         0.4f    // leaves kept on lod 1
#define TREE_IMPOSTOR_VIEWS    3u      // crossed planes, 60 degrees apart
#define TREE_IMPOSTOR_SIZE     256u    // texels of one view
#define TREE_IMPOSTOR_SUPER    2u      // supersampling, gives the alpha its coverage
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
    u32     lodIndices[MESH_LOD_COUNT];
} TreePart;

const char* TreeBarkTextureNames[TREE_NUM_BARK_TEXTURES] = { "Pine", "Brown ridges" };

// color with ao, normal, roughness, all from Scripts/BakeBarkAO.py. roughness is grayscale so it reads as the green channel, metallic factor is 0
static const char* treeBarkPaths[TREE_NUM_BARK_TEXTURES][3] = {
    { TREE_ASSET_DIR "PineBark_Albedo.png", TREE_ASSET_DIR "PineBark_Normal.png", TREE_ASSET_DIR "PineBark_RoughnessSmall.png" },
    { TREE_ASSET_DIR "Bark014_Albedo.png", TREE_ASSET_DIR "Bark014_Normal.png", TREE_ASSET_DIR "Bark014_RoughnessSmall.png" }
};

// texture repeats per meter, lower is coarser detail
static const f32 treeBarkDensity[TREE_NUM_BARK_TEXTURES] = { 0.5f, 0.4f };

const char* TreeLeafTextureNames[TREE_NUM_LEAF_TEXTURES] = {
    "Pinnate", "Bare twigs", "Small leaves", "Broad leaves", "Fern", "Spruce", "Pine"
};

static const char* treeLeafPaths[TREE_NUM_LEAF_TEXTURES] = {
    TREE_ASSET_DIR "branchlet_01.png", TREE_ASSET_DIR "branchlet_02.png", TREE_ASSET_DIR "branchlet_03.png",
    TREE_ASSET_DIR "branchlet_04.png", TREE_ASSET_DIR "branchlet_05.png", TREE_ASSET_DIR "branchlet_06.png",
    TREE_ASSET_DIR "branchlet_07.png"
};

// width / height of the textures
static const f32 treeLeafAspect[TREE_NUM_LEAF_TEXTURES] = { 0.642f, 0.693f, 0.38f, 0.669f, 0.683f, 1.135f, 0.754f };


// stands in for an empty lod, zero index counts upset the bvh and the validation
static void AppendDegenerate(TreePart* part)
{
    for (u32 i = 0; i < 3u && part->numIndices < TREE_MAX_PART_INDICES; i++)
        part->indices[part->numIndices++] = 0u;
}

static f32 TreeRand01(u32* state)
{
    *state += 0x9E3779B9u;
    return NextFloat01(WangHash(*state));
}

static f32 TreeRandRange(u32* state, f32 min, f32 max)
{
    return min + (max - min) * TreeRand01(state);
}

static float3 TreeRotate(float3 v, float3 axis, f32 angle)
{
    f32 s = Sin(angle), c = Cos(angle);
    float3 r = F3Add(F3MulF(v, c), F3MulF(F3Cross(axis, v), s));
    return F3Add(r, F3MulF(axis, F3Dot(axis, v) * (1.0f - c)));
}

// perpendicular to tangent, azimuth radians around it
static float3 TreeSide(float3 tangent, f32 azimuth)
{
    float3 helper = Absf32(tangent.y) > 0.9f ? (float3){ 1.0f, 0.0f, 0.0f } : F3Up();
    return TreeRotate(F3NormSafe(F3Cross(tangent, helper)), tangent, azimuth);
}

// godot Curve evaluation, empty curve is 1
static f32 TreeCurveSample(const TreeCurve* curve, f32 x)
{
    if (curve->numPoints == 0u) return 1.0f;
    if (x <= curve->points[0].x) return curve->points[0].y;

    for (u32 i = 1; i < curve->numPoints; i++)
    {
        TreeCurvePoint a = curve->points[i - 1], b = curve->points[i];
        if (x > b.x) continue;
        f32 width = b.x - a.x;
        if (width <= 1.0e-6f) return b.y;
        f32 t = (x - a.x) / width, u = 1.0f - t;
        f32 c0 = a.y + width * (1.0f / 3.0f) * a.rightTangent;
        f32 c1 = b.y - width * (1.0f / 3.0f) * b.leftTangent;
        return a.y * u * u * u + c0 * 3.0f * u * u * t + c1 * 3.0f * u * t * t + b.y * t * t * t;
    }
    return curve->points[curve->numPoints - 1].y;
}

static u32 BranchSegment(const TreeBranch* b, f32 t, f32* frac)
{
    f32 index = Saturatef32(t) * (f32)(b->numPoints - 1u);
    u32 i = Minu32((u32)index, b->numPoints - 2u);
    *frac = index - (f32)i;
    return i;
}

static float3 BranchSample(const TreeBranch* b, f32 t)
{
    f32 f; u32 i = BranchSegment(b, t, &f);
    return F3Lerp(b->points[i], b->points[i + 1], f);
}

static f32 BranchRadius(const TreeBranch* b, f32 t)
{
    f32 f; u32 i = BranchSegment(b, t, &f);
    return Lerpf32(b->radii[i], b->radii[i + 1], f);
}

static float3 BranchTangent(const TreeBranch* b, f32 t)
{
    f32 f; u32 i = BranchSegment(b, t, &f);
    return F3NormSafe(F3Sub(b->points[i + 1], b->points[i]));
}

static f32 BranchLength(const TreeBranch* b)
{
    f32 total = 0.0f;
    for (u32 i = 0; i + 1u < b->numPoints; i++)
        total += F3Len(F3Sub(b->points[i + 1], b->points[i]));
    return total;
}

static TreeBranch* PushBranch(TreeSkeleton* skeleton)
{
    if (skeleton->numBranches >= TREE_MAX_BRANCHES) return NULL;
    TreeBranch* b = &skeleton->branches[skeleton->numBranches++];
    b->numPoints  = 0u;
    b->level      = 0u;
    b->terminal   = -1;
    b->isTerminal = false;
    b->isBroken   = false;
    return b;
}

static void GrowTrunks(TreeSkeleton* skeleton, const TreeDesc* desc)
{
    const TreeTrunkDesc* trunk = &desc->trunk;
    u32 rng = WangHash(desc->seed);
    f32 startAngle = TreeRand01(&rng) * MATH_PI * 2.0f;
    u32 rings = Minu32(3u * Maxu32(trunk->quality, 1u), TREE_MAX_POINTS - 1u);
    u32 amount = Maxu32(trunk->amount, 1u);

    for (u32 k = 0; k < amount; k++)
    {
        TreeBranch* b = PushBranch(skeleton);
        b->seed = desc->seed + k;
        f32 jitter = k > 0u ? TreeRandRange(&rng, -0.25f, 0.25f) : 0.0f;
        f32 angle = startAngle + MATH_PI * 2.0f * ((f32)k + jitter) / (f32)amount;
        float3 dir = { Cos(angle), 0.0f, Sin(angle) };
        float3 base = F3Zero();
        if (amount > 1u)
            base = F3MulF(dir, trunk->spread * trunk->radiusBottom / Sin(MATH_PI / (f32)amount));

        for (u32 i = 0; i <= rings; i++)
        {
            f32 t = (f32)i / (f32)rings;
            float3 center = F3Add(base, F3MulF(dir, trunk->lean * t * t));
            center.y += trunk->height * t;
            f32 wobble = trunk->wobble * Sin(MATH_PI * t);
            f32 x = t * trunk->height * 0.5f;
            center.x += wobble * VecGetX(Perlin1(VecSet1(x), VeciSet1(b->seed)));
            center.z += wobble * VecGetX(Perlin1(VecSet1(x + 50.0f), VeciSet1(b->seed)));
            b->points[b->numPoints]  = center;
            b->radii[b->numPoints++] = Lerpf32(trunk->radiusBottom, trunk->radiusTop, t);
        }
    }
    skeleton->numTrunks = skeleton->numBranches;
}

static void GrowBranch(TreeBranch* b, const TreeBranchLevel* level, u32* rng,
                       float3 origin, float3 dir, f32 radius, f32 step)
{
    b->isBroken = TreeRand01(rng) < level->brokenChance;

    u32 segments = Clampu32(level->segments, 1u, TREE_MAX_POINTS - 1u);
    f32 extent = b->isBroken ? TreeRandRange(rng, 0.33f, 0.66f) : 1.0f;
    f32 length = Maxf32(step, 0.01f) * extent;
    f32 upForce = b->isBroken ? -Absf32(level->upForce) : level->upForce;
    float3 pos = origin;

    for (u32 i = 0; i <= segments; i++)
    {
        f32 progress = (f32)i / (f32)segments * extent;
        b->points[b->numPoints]  = pos;
        b->radii[b->numPoints++] = Lerpf32(radius, radius * 0.2f, progress);

        float3 bend;
        bend.x = TreeRandRange(rng, -1.0f, 1.0f) * level->gnarl;
        bend.y = TreeRandRange(rng, -1.0f, 1.0f) * level->gnarl + upForce;
        bend.z = TreeRandRange(rng, -1.0f, 1.0f) * level->gnarl;
        dir = F3NormSafe(F3Add(dir, F3MulF(bend, 1.0f / (f32)segments)));
        pos = F3Add(pos, F3MulF(dir, length));
    }
}

static void GrowChildren(TreeSkeleton* skeleton, u32 parentIdx, const TreeBranchLevel* level)
{
    TreeBranch* parent = &skeleton->branches[parentIdx]; // fixed array, pushing never moves it
    if (parent->isBroken) return;

    f32 step = BranchLength(parent) * level->length / (f32)Maxu32(level->segments, 1u);

    for (u32 k = 0; k < level->count; k++)
    {
        u32 seed = WangHash(parent->seed ^ WangHash(k + 1u));
        u32 rng = seed;
        f32 t = Lerpf32(level->start, level->end, ((f32)k + TreeRand01(&rng)) / (f32)level->count);
        float3 tangent = BranchTangent(parent, t);
        float3 side = TreeSide(tangent, (f32)k * TREE_GOLDEN_ANGLE + TreeRandRange(&rng, -0.3f, 0.3f));
        f32 tilt = level->angle * (MATH_PI / 180.0f);
        float3 dir = F3Add(F3MulF(tangent, Cos(tilt)), F3MulF(side, Sin(tilt)));
        f32 branchStep = step * TreeCurveSample(&level->lengthCurve, t);
        if (branchStep <= 0.0f) continue;

        TreeBranch* b = PushBranch(skeleton);
        if (!b) return;
        b->seed  = seed;
        b->level = parent->level + 1u;
        GrowBranch(b, level, &rng, BranchSample(parent, t), dir,
                   BranchRadius(parent, t) * Minf32(level->radius, 0.8f), branchStep);
    }

    // terminal branch continues the parent from the tip, same direction and radius
    if (!level->terminal) return;
    TreeBranch* b = PushBranch(skeleton);
    if (!b) return;
    u32 rng = WangHash(parent->seed ^ 0x7E3A11D5u);
    b->seed       = rng;
    b->level      = parent->level + 1u;
    b->isTerminal = true;
    parent->terminal = (s32)(skeleton->numBranches - 1u);
    GrowBranch(b, level, &rng, parent->points[parent->numPoints - 1u], BranchTangent(parent, 1.0f),
               BranchRadius(parent, 1.0f), step * TreeCurveSample(&level->lengthCurve, 1.0f));
}

static void GrowSkeleton(TreeSkeleton* skeleton, const TreeDesc* desc)
{
    GrowTrunks(skeleton, desc);

    u32 first = 0u, end = skeleton->numBranches;
    for (u32 l = 0; l < desc->numLevels; l++)
    {
        for (u32 p = first; p < end; p++)
            GrowChildren(skeleton, p, &desc->levels[l]);
        if (skeleton->numBranches == end) break;
        first = end;
        end = skeleton->numBranches;
    }
    skeleton->numCrown = skeleton->numBranches;

    // roots get no foliage
    if (desc->hasRoots)
        for (u32 t = 0; t < skeleton->numTrunks; t++)
            GrowChildren(skeleton, t, &desc->roots);

    if (skeleton->numBranches >= TREE_MAX_BRANCHES)
        AX_WARN("tree branch capacity reached, tree is truncated");
}

// widens the trunk base with noise lobes
static void FlareBase(float3* vertices, u32 count, float3 center, u32 seed, const TreeTrunkDesc* trunk)
{
    f32 reach = trunk->height * trunk->flareHeight;
    for (u32 i = 0; i < count; i++)
    {
        f32 s = Minf32(1.0f - vertices[i].y / reach, 1.0f);
        if (s <= 0.0f) continue;

        f32 ox = vertices[i].x - center.x, oz = vertices[i].z - center.z;
        f32 invLen = 1.0f / Maxf32(Sqrtf(ox * ox + oz * oz), 1.0e-5f);
        // sampled on a unit circle so it wraps around the trunk without a seam
        Vec2W p = Vec2WFromV(VecSet1(ox * invLen * 1.3f + 7.3f), VecSet1(oz * invLen * 1.3f + 3.1f));
        f32 lobe = VecGetX(Perlin2FBM(p, 1, 0.5f, 2.0f, seed));
        f32 grow = 1.0f + trunk->flare * s * s * s * (1.0f + 2.0f * trunk->flareLobes * lobe);
        vertices[i].x = center.x + ox * grow;
        vertices[i].z = center.z + oz * grow;
    }
}

// meshes a branch and its terminal branches as one tube
static void AppendTube(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc, u32 branchIdx, u32 radial)
{
    const TreeBranch* branch = &skeleton->branches[branchIdx];
    const TreeTrunkDesc* trunk = &desc->trunk;
    bool isTrunk = branchIdx < skeleton->numTrunks;
    bool flared = isTrunk && trunk->flare > 0.0f;

    float3 points[TREE_MAX_TUBE_POINTS];
    f32    radii[TREE_MAX_TUBE_POINTS];
    u32    count = 0u;

    if (isTrunk && trunk->sinkDepth > 0.0f)
    {
        points[count]  = F3Sub(branch->points[0], (float3){ 0.0f, trunk->sinkDepth, 0.0f });
        radii[count++] = branch->radii[0];
    }
    points[count]  = branch->points[0];
    radii[count++] = branch->radii[0];
    if (flared) // bunched towards the ground, where the flare changes the most
    {
        for (u32 k = 0; k < TREE_FLARE_RINGS; k++)
        {
            f32 s = (f32)(k + 1u) / (f32)(TREE_FLARE_RINGS + 1u);
            points[count]  = F3Lerp(branch->points[0], branch->points[1], s * s);
            radii[count++] = Lerpf32(branch->radii[0], branch->radii[1], s * s);
        }
    }
    for (const TreeBranch* b = branch; b; b = b->terminal >= 0 ? &skeleton->branches[b->terminal] : NULL)
    {
        for (u32 i = 1; i < b->numPoints && count < TREE_MAX_TUBE_POINTS; i++)
        {
            points[count]  = b->points[i];
            radii[count++] = b->radii[i];
        }
    }

    u32 ring = radial + 1u; // extra vertex per ring for the uv seam
    u32 numVertex = count * ring + 1u;
    u32 numIndex  = (count - 1u) * radial * 6u + radial * 3u;
    if (part->numVertices + numVertex > TREE_MAX_PART_VERTICES || part->numIndices + numIndex > TREE_MAX_PART_INDICES)
    {
        AX_WARN("tree bark capacity reached");
        return;
    }

    u32 base = part->numVertices;
    float3* vertices = part->positions + base;
    float3 tangent = F3NormSafe(F3Sub(points[1], points[0]));
    // uv seam is at angle 0, starts underneath unless the tube is near vertical
    float3 normal = Absf32(tangent.y) > 0.9f ? F3Cross(tangent, (float3){ 1.0f, 0.0f, 0.0f })
                                             : F3Sub(F3MulF(tangent, tangent.y), F3Up());
    normal = F3NormSafe(normal);

    for (u32 i = 0; i < count; i++)
    {
        tangent = F3NormSafe(F3Sub(points[Minu32(i + 1u, count - 1u)], points[i > 0u ? i - 1u : 0u]));
        normal = F3NormSafe(F3Sub(normal, F3MulF(tangent, F3Dot(normal, tangent))));
        float3 binormal = F3Cross(normal, tangent);
        float3* row = vertices + i * ring;
        for (u32 j = 0; j < radial; j++)
        {
            f32 angle = MATH_PI * 2.0f * (f32)j / (f32)radial;
            float3 offset = F3Add(F3MulF(normal, Cos(angle)), F3MulF(binormal, Sin(angle)));
            row[j] = F3Add(points[i], F3MulF(offset, radii[i]));
        }
        row[radial] = row[0];
    }
    u32 apex = count * ring;
    vertices[apex] = F3Add(points[count - 1u], F3MulF(tangent, radii[count - 1u]));

    if (flared)
        FlareBase(vertices, numVertex, branch->points[0], branch->seed, trunk);

    u32* indices = part->indices + part->numIndices;
    u32 ni = 0u;
    for (u32 i = 0; i + 1u < count; i++)
    {
        for (u32 j = 0; j < radial; j++)
        {
            u32 a = i * ring + j, b = a + 1u, c = a + ring, d = c + 1u;
            indices[ni++] = a; indices[ni++] = c; indices[ni++] = d;
            indices[ni++] = a; indices[ni++] = d; indices[ni++] = b;
        }
    }
    for (u32 j = 0; j < radial; j++)
    {
        u32 last = (count - 1u) * ring;
        indices[ni++] = apex; indices[ni++] = last + j + 1u; indices[ni++] = last + j;
    }

    // smooth normals
    float3* normals = part->normals + base;
    for (u32 v = 0; v < numVertex; v++) normals[v] = F3Zero();
    for (u32 i = 0; i < ni; i += 3u)
    {
        u32 a = indices[i], b = indices[i + 1u], c = indices[i + 2u];
        float3 face = F3Cross(F3Sub(vertices[b], vertices[a]), F3Sub(vertices[c], vertices[a]));
        normals[a] = F3Add(normals[a], face);
        normals[b] = F3Add(normals[b], face);
        normals[c] = F3Add(normals[c], face);
    }
    for (u32 i = 0; i < count; i++) // weld the seam
    {
        float3 welded = F3Add(normals[i * ring], normals[i * ring + radial]);
        normals[i * ring] = normals[i * ring + radial] = welded;
    }
    for (u32 v = 0; v < numVertex; v++) normals[v] = F3NormSafe(normals[v]);
    for (u32 i = 0; i < ni; i++) indices[i] += base;

    // whole number of repeats around the tube so there is no seam. v keeps the texels square at the
    // average radius and is measured after the flare so it doesn't stretch there
    float2* uvs = part->texCoords + base;
    float3* tangents = part->tangents + base;
    u32 rng = branch->seed;
    f32 offsetU = TreeRand01(&rng), offsetV = TreeRand01(&rng);
    f32 circumference = Maxf32(MATH_PI * (radii[0] + radii[count - 1u]) * desc->scale, 0.01f);
    f32 barkDensity = treeBarkDensity[Minu32(desc->barkTexture, TREE_NUM_BARK_TEXTURES - 1u)];
    f32 repeats = (f32)Maxu32((u32)(circumference * barkDensity + 0.5f), 1u);
    // capped, thin twigs would run out of half float uv precision
    f32 density = Minf32(repeats / circumference, barkDensity * 2.0f) * desc->scale;
    f32 length = 0.0f;
    for (u32 i = 0; i < count; i++)
    {
        const float3* row = vertices + i * ring;
        f32 step = 0.0f;
        for (u32 j = 0; i > 0u && j < radial; j++)
            step += F3Len(F3Sub(row[j], vertices[(i - 1u) * ring + j]));
        length += step / (f32)radial;

        for (u32 j = 0; j < ring; j++)
        {
            // u and v decrease so the texture is upright and not mirrored seen from outside
            u32 v = i * ring + j;
            uvs[v] = (float2){ (1.0f - (f32)j / (f32)radial) * repeats + offsetU, -length * density + offsetV };
            float3 along = F3Sub(row[(j + radial - 1u) % radial], row[(j + 1u) % radial]);
            along = F3Sub(along, F3MulF(normals[v], F3Dot(along, normals[v])));
            tangents[v] = F3NormSafe(along);
        }
    }
    uvs[apex] = (float2){ repeats * 0.5f + offsetU, -(length + radii[count - 1u]) * density + offsetV };
    tangents[apex] = TreeSide(normals[apex], 0.0f);

    part->numVertices += numVertex;
    part->numIndices  += ni;
}

// lod 0 is the full skeleton, lod 1 drops sides, the last lod is the impostor
static void BuildBark(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc)
{
    u32 trunkRadial = Clampu32(6u * Maxu32(desc->trunk.quality, 1u), 3u, 36u);
    const u32 trunkSides[2] = { trunkRadial, Maxu32(trunkRadial / 2u, 5u) };
    const u32 limbSides[2]  = { Maxu32(trunkRadial * 2u / 3u, 5u), 4u }; // first branch level and roots
    const u32 twigSides[2]  = { 4u, 3u };

    for (u32 lod = 0; lod < 2u; lod++)
    {
        u32 start = part->numIndices;
        for (u32 b = 0; b < skeleton->numBranches; b++)
        {
            const TreeBranch* branch = &skeleton->branches[b];
            // terminal branches are meshed inside the tube of the branch they continue
            if (branch->isTerminal) continue;
            u32 sides = branch->level == 1u ? limbSides[lod] : twigSides[lod];
            AppendTube(part, skeleton, desc, b, b < skeleton->numTrunks ? trunkSides[lod] : sides);
        }
        part->lodIndices[lod] = part->numIndices - start;
    }
    AppendDegenerate(part);
    part->lodIndices[2] = 3u;
}

static void AppendQuadIndices(TreePart* part, u32 first)
{
    static const u32 quad[6] = { 0u, 2u, 3u, 0u, 1u, 2u };
    for (u32 i = 0; i < 6u; i++)
        part->indices[part->numIndices++] = first + quad[i];
}

static bool QuadFits(const TreePart* part)
{
    return part->numVertices + 4u <= TREE_MAX_PART_VERTICES && part->numIndices + 6u <= TREE_MAX_PART_INDICES;
}

static void AppendQuad(TreePart* part, float3 base, float3 up, float3 right)
{
    if (!QuadFits(part)) return;
    u32 first = part->numVertices;
    float3 half = F3MulF(right, 0.5f);
    float3* p = part->positions + first;
    p[0] = F3Sub(base, half);
    p[1] = F3Add(base, half);
    p[2] = F3Add(p[1], up);
    p[3] = F3Add(p[0], up);
    float2* uv = part->texCoords + first;
    uv[0] = (float2){ 0.0f, 1.0f };
    uv[1] = (float2){ 1.0f, 1.0f };
    uv[2] = (float2){ 1.0f, 0.0f };
    uv[3] = (float2){ 0.0f, 0.0f };
    AppendQuadIndices(part, first);
    part->numVertices += 4u;
}

static void AppendLeaf(TreePart* part, const TreeFoliageDesc* foliage, float3 origin, float3 tangent,
                       f32 azimuth, f32 size, f32 tilt)
{
    float3 side = TreeSide(tangent, azimuth);
    float3 dir = F3Add(F3MulF(tangent, Cos(tilt)), F3MulF(side, Sin(tilt)));
    float3 up = dir;
    float3 right = F3NormSafe(F3Cross(tangent, side));

    // hang towards the ground
    float3 axis = F3Cross(dir, (float3){ 0.0f, -1.0f, 0.0f });
    if (foliage->gravity > 0.0f && F3Dot(axis, axis) > 1.0e-8f)
    {
        axis = F3NormSafe(axis);
        f32 angle = ACos(Clampf32(-dir.y, -1.0f, 1.0f)) * foliage->gravity;
        up = TreeRotate(up, axis, angle);
        right = TreeRotate(right, axis, angle);
    }
    f32 aspect = treeLeafAspect[Minu32(foliage->texture, TREE_NUM_LEAF_TEXTURES - 1u)] * foliage->width;
    up = F3MulF(up, size);
    right = F3MulF(right, size * aspect);
    AppendQuad(part, origin, up, right);
    if (foliage->crossed)
        AppendQuad(part, origin, up, F3MulF(F3NormSafe(F3Cross(up, right)), size * aspect));
}

static f32 LeafSize(u32* rng, const TreeFoliageDesc* foliage, f32 t, f32 lengthInfluence)
{
    f32 size = foliage->size * lengthInfluence * (1.0f + TreeRandRange(rng, -1.0f, 1.0f) * foliage->sizeVariance);
    return size * TreeCurveSample(&foliage->sizeCurve, t);
}

static void AppendBranchLeaves(TreePart* part, const TreeBranch* branch, const TreeFoliageDesc* foliage, f32 lengthInfluence)
{
    if (branch->isBroken) return;
    u32 rng = WangHash(branch->seed ^ 0x1EAF5EEDu);
    f32 tilt = foliage->angle * (MATH_PI / 180.0f);

    for (u32 k = 0; k < foliage->count; k++)
    {
        f32 t = Lerpf32(foliage->start, 1.0f, ((f32)k + TreeRand01(&rng)) / (f32)foliage->count);
        float3 origin = F3Add(BranchSample(branch, t), foliage->offset);
        f32 azimuth = (f32)k * TREE_GOLDEN_ANGLE + TreeRandRange(&rng, -0.3f, 0.3f);
        f32 size = LeafSize(&rng, foliage, t, lengthInfluence);
        if (size > 0.0f)
            AppendLeaf(part, foliage, origin, BranchTangent(branch, t), azimuth, size, tilt);
    }

    // after the loop so it doesn't reshuffle the other leaves
    if (!foliage->tipLeaf) return;
    f32 size = LeafSize(&rng, foliage, 1.0f, lengthInfluence);
    f32 azimuth = TreeRand01(&rng) * MATH_PI * 2.0f - MATH_PI * 0.5f;
    float3 origin = F3Add(branch->points[branch->numPoints - 1u], foliage->offset);
    if (size > 0.0f)
        AppendLeaf(part, foliage, origin, BranchTangent(branch, 1.0f), azimuth, size, 0.0f);
}

static float3 CanopyDirection(float3 p, float3 radii)
{
    float3 outward = F3NormSafe((float3){ p.x / radii.x, p.y / radii.y, p.z / radii.z });
    f32 t = Saturatef32(F3Len(p) * 2.0f);
    return F3NormSafe(F3Lerp(F3Up(), outward, t * t * (3.0f - 2.0f * t)));
}

// card normals blend towards an ellipsoid around all leaves so the canopy is lit as one volume,
// vertex color is a fake ao, darker in the center
static void CanopyShading(TreePart* part, const TreeFoliageDesc* foliage)
{
    if (part->numVertices == 0u) return;
    float3 mn = part->positions[0], mx = part->positions[0];
    for (u32 v = 1; v < part->numVertices; v++)
    {
        float3 p = part->positions[v];
        mn = (float3){ Minf32(mn.x, p.x), Minf32(mn.y, p.y), Minf32(mn.z, p.z) };
        mx = (float3){ Maxf32(mx.x, p.x), Maxf32(mx.y, p.y), Maxf32(mx.z, p.z) };
    }
    float3 center = F3MulF(F3Add(mn, mx), 0.5f);
    float3 radii = F3MulF(F3Sub(mx, mn), 0.5f);
    radii = (float3){ Maxf32(radii.x, 0.01f), Maxf32(radii.y, 0.01f), Maxf32(radii.z, 0.01f) };

    for (u32 q = 0; q < part->numVertices; q += 4u)
    {
        const float3* p = part->positions + q;
        float3 card = F3NormSafe(F3Cross(F3Sub(p[1], p[0]), F3Sub(p[3], p[0])));
        float3 mid = F3Sub(F3MulF(F3Add(p[0], p[2]), 0.5f), center);
        mid = (float3){ mid.x / radii.x, mid.y / radii.y, mid.z / radii.z };
        if (F3Dot(card, CanopyDirection(mid, radii)) < 0.0f)
            card = F3MulF(card, -1.0f);

        for (u32 k = 0; k < 4u; k++)
        {
            float3 local = F3Sub(p[k], center);
            local = (float3){ local.x / radii.x, local.y / radii.y, local.z / radii.z };
            part->normals[q + k] = F3NormSafe(F3Lerp(card, CanopyDirection(local, radii), foliage->canopyNormals));
            u32 ao = (u32)(Lerpf32(foliage->innerAO, 1.0f, Minf32(F3Len(local), 1.0f)) * 255.0f + 0.5f);
            part->colors[q + k] = ao | (ao << 8u) | (ao << 16u) | 0xFF000000u;
        }
    }
}

static void BuildLeaves(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc)
{
    const TreeFoliageDesc* foliage = &desc->foliage;
    u32 lastLevel = 0u;
    for (u32 b = 0; b < skeleton->numCrown; b++)
        lastLevel = Maxu32(lastLevel, skeleton->branches[b].level);

    // leaves grow on the last branch level, on the trunks only when there are no branches
    f32 longest = 1.0e-3f;
    for (u32 b = 0; b < skeleton->numCrown; b++)
        if (skeleton->branches[b].level == lastLevel)
            longest = Maxf32(longest, BranchLength(&skeleton->branches[b]));

    for (u32 b = 0; b < skeleton->numCrown; b++)
    {
        const TreeBranch* branch = &skeleton->branches[b];
        if (branch->level != lastLevel) continue;
        f32 influence = Lerpf32(1.0f, BranchLength(branch) / longest, foliage->lengthInfluence);
        AppendBranchLeaves(part, branch, foliage, influence);
    }
    CanopyShading(part, foliage);
    part->lodIndices[0] = part->numIndices;

    // lod 1 keeps a fraction of the leaves and grows them to cover the same area
    u32 cardsPerLeaf = foliage->crossed ? 2u : 1u;
    u32 numLeaves = part->numVertices / 4u / cardsPerLeaf;
    if (numLeaves == 0u) return;

    u32 start = part->numIndices;
    f32 keep = Clampf32(TREE_LEAF_KEEP, 1.0f / (f32)numLeaves, 1.0f);
    f32 scale = Sqrtf(1.0f / keep);
    for (u32 leaf = 0; leaf < numLeaves; leaf++)
    {
        f32 spread = (f32)leaf * TREE_GOLDEN_CONJUGATE;
        if (spread - (f32)(u32)spread >= keep) continue;

        for (u32 card = 0; card < cardsPerLeaf && QuadFits(part); card++)
        {
            u32 src = (leaf * cardsPerLeaf + card) * 4u;
            u32 first = part->numVertices;
            float3 center = F3MulF(F3Add(part->positions[src], part->positions[src + 2u]), 0.5f);
            for (u32 k = 0; k < 4u; k++)
            {
                part->positions[first + k] = F3Add(center, F3MulF(F3Sub(part->positions[src + k], center), scale));
                part->normals[first + k]   = part->normals[src + k];
                part->texCoords[first + k] = part->texCoords[src + k];
                part->colors[first + k]    = part->colors[src + k];
            }
            AppendQuadIndices(part, first);
            part->numVertices += 4u;
        }
    }
    part->lodIndices[1] = part->numIndices - start;
    AppendDegenerate(part);
    part->lodIndices[2] = 3u;
}

static void AllocPart(TreePart* part, bool colored)
{
    MemSet(part, 0, sizeof(*part));
    part->positions = (float3*)ArenaAllocGlobal(sizeof(float3) * TREE_MAX_PART_VERTICES);
    part->normals   = (float3*)ArenaAllocGlobal(sizeof(float3) * TREE_MAX_PART_VERTICES);
    part->texCoords = (float2*)ArenaAllocGlobal(sizeof(float2) * TREE_MAX_PART_VERTICES);
    part->indices   = (u32*)ArenaAllocGlobal(sizeof(u32) * TREE_MAX_PART_INDICES);
    if (colored)
        part->colors = (u32*)ArenaAllocGlobal(sizeof(u32) * TREE_MAX_PART_VERTICES);
    else
        part->tangents = (float3*)ArenaAllocGlobal(sizeof(float3) * TREE_MAX_PART_VERTICES);
}

//------------------------------------------------------------------------
// impostor: the lod 0 tree rendered on the cpu from three sides into an atlas, drawn as crossed planes

typedef struct TreeCapture_
{
    u32* color;  // rgb of covered samples, alpha 255
    f32* depth;
    u32  size;
} TreeCapture;

// textures are sampled nearest, the supersampling hides it. tint and shade are linear
static void RasterTriangle(TreeCapture* capture, const float3 p[3], const float2 uv[3], f32 shade,
                           const u8* texture, s32 width, s32 height, const f32 tint[3])
{
    f32 area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[1].y - p[0].y) * (p[2].x - p[0].x);
    if (Absf32(area) < 1.0e-6f) return;
    f32 invArea = 1.0f / area;
    s32 size = (s32)capture->size;
    s32 x0 = Clamps32((s32)Minf32(p[0].x, Minf32(p[1].x, p[2].x)), 0, size - 1);
    s32 x1 = Clamps32((s32)Maxf32(p[0].x, Maxf32(p[1].x, p[2].x)) + 1, 0, size - 1);
    s32 y0 = Clamps32((s32)Minf32(p[0].y, Minf32(p[1].y, p[2].y)), 0, size - 1);
    s32 y1 = Clamps32((s32)Maxf32(p[0].y, Maxf32(p[1].y, p[2].y)) + 1, 0, size - 1);

    for (s32 y = y0; y <= y1; y++)
    {
        for (s32 x = x0; x <= x1; x++)
        {
            f32 px = (f32)x + 0.5f, py = (f32)y + 0.5f;
            f32 w0 = ((p[1].x - px) * (p[2].y - py) - (p[1].y - py) * (p[2].x - px)) * invArea;
            f32 w1 = ((p[2].x - px) * (p[0].y - py) - (p[2].y - py) * (p[0].x - px)) * invArea;
            f32 w2 = 1.0f - w0 - w1;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
            s32 i = y * size + x;
            f32 depth = p[0].z * w0 + p[1].z * w1 + p[2].z * w2;
            if (depth <= capture->depth[i]) continue;

            f32 u = uv[0].x * w0 + uv[1].x * w1 + uv[2].x * w2;
            f32 v = uv[0].y * w0 + uv[1].y * w1 + uv[2].y * w2;
            u -= Floorf32(u);
            v -= Floorf32(v);
            s32 tx = Clamps32((s32)(u * (f32)width), 0, width - 1);
            s32 ty = Clamps32((s32)(v * (f32)height), 0, height - 1);
            const u8* texel = texture + (size_t)(ty * width + tx) * 4u;
            if (texel[3] < 128u) continue;

            u32 packed = 0xFF000000u;
            for (u32 c = 0; c < 3u; c++)
            {
                // gamma 2 is close enough to srgb for a distant impostor
                f32 value = (f32)texel[c] * (1.0f / 255.0f);
                value = Sqrtf(Saturatef32(value * value * tint[c] * shade));
                packed |= (u32)(value * 255.0f + 0.5f) << (c * 8u);
            }
            capture->color[i] = packed;
            capture->depth[i] = depth;
        }
    }
}

static void RasterPart(TreeCapture* capture, const TreePart* part, const char* path, const f32 tint[3],
                       float3 right, float3 forward, f32 radius, f32 bottom, f32 top)
{
    s32 width = 0, height = 0, channels = 0;
    u8* texture = stbi_load(path, &width, &height, &channels, 4);
    if (!texture) { AX_WARN("impostor texture load failed: %s", path); return; }

    f32 size = (f32)capture->size;
    for (u32 i = 0; i + 2u < part->lodIndices[0]; i += 3u)
    {
        float3 p[3];
        float2 uv[3];
        f32 shade = 0.0f;
        for (u32 k = 0; k < 3u; k++)
        {
            u32 v = part->indices[i + k];
            float3 pos = part->positions[v];
            p[k].x = (F3Dot(pos, right) / (2.0f * radius) + 0.5f) * size;
            p[k].y = (top - pos.y) / (top - bottom) * size;
            p[k].z = F3Dot(pos, forward);
            uv[k] = part->texCoords[v];
            shade += part->colors ? (f32)(part->colors[v] & 0xFFu) * (1.0f / (255.0f * 3.0f)) : 1.0f / 3.0f;
        }
        RasterTriangle(capture, p, uv, shade, texture, width, height, tint);
    }
    stbi_image_free(texture);
}

// box filters one supersampled view into its column of the atlas. alpha is the coverage, empty texels take
// the average color so mips do not bleed dark edges
static void ResolveView(const TreeCapture* capture, u32* atlas, u32 view)
{
    u64 sum[3] = { 0u, 0u, 0u };
    u32 covered = 0u;
    for (u32 i = 0; i < capture->size * capture->size; i++)
    {
        u32 c = capture->color[i];
        if (!(c >> 24u)) continue;
        sum[0] += c & 0xFFu;
        sum[1] += (c >> 8u) & 0xFFu;
        sum[2] += (c >> 16u) & 0xFFu;
        covered++;
    }
    covered = Maxu32(covered, 1u);
    u32 average = (u32)(sum[0] / covered) | ((u32)(sum[1] / covered) << 8u) | ((u32)(sum[2] / covered) << 16u);

    for (u32 y = 0; y < TREE_IMPOSTOR_SIZE; y++)
    {
        for (u32 x = 0; x < TREE_IMPOSTOR_SIZE; x++)
        {
            u32 r = 0u, g = 0u, b = 0u, hits = 0u;
            for (u32 k = 0; k < TREE_IMPOSTOR_SUPER * TREE_IMPOSTOR_SUPER; k++)
            {
                u32 sx = x * TREE_IMPOSTOR_SUPER + k % TREE_IMPOSTOR_SUPER;
                u32 sy = y * TREE_IMPOSTOR_SUPER + k / TREE_IMPOSTOR_SUPER;
                u32 c = capture->color[sy * capture->size + sx];
                if (!(c >> 24u)) continue;
                r += c & 0xFFu;
                g += (c >> 8u) & 0xFFu;
                b += (c >> 16u) & 0xFFu;
                hits++;
            }
            u32 texel = average;
            if (hits)
            {
                u32 alpha = hits * 255u / (TREE_IMPOSTOR_SUPER * TREE_IMPOSTOR_SUPER);
                texel = (r / hits) | ((g / hits) << 8u) | ((b / hits) << 16u) | (alpha << 24u);
            }
            atlas[y * TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS + view * TREE_IMPOSTOR_SIZE + x] = texel;
        }
    }
}

// fills the impostor part and renders its atlas. bark may be NULL
static void BuildImpostor(TreePart* impostor, u32* atlas, const TreePart* bark, const char* barkPath, const f32 barkTint[3],
                          const TreePart* leaves, const char* leafPath, float3 mn, float3 mx)
{
    static const f32 white[3] = { 1.0f, 1.0f, 1.0f };
    // furthest leaf from the trunk axis, every view direction has to fit it
    f32 radiusSqr = 1.0e-4f;
    for (u32 v = 0; v < leaves->numVertices; v++)
    {
        float3 p = leaves->positions[v];
        radiusSqr = Maxf32(radiusSqr, p.x * p.x + p.z * p.z);
    }
    f32 radius = Sqrtf(radiusSqr);
    f32 top = Maxf32(mx.y, mn.y + 0.01f);

    TreeCapture capture;
    capture.size  = TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_SUPER;
    capture.color = (u32*)ArenaAllocGlobal(sizeof(u32) * capture.size * capture.size);
    capture.depth = (f32*)ArenaAllocGlobal(sizeof(f32) * capture.size * capture.size);

    // lod 0 and 1 draw nothing
    AppendDegenerate(impostor);
    AppendDegenerate(impostor);
    impostor->lodIndices[0] = impostor->lodIndices[1] = 3u;

    for (u32 view = 0; view < TREE_IMPOSTOR_VIEWS; view++)
    {
        f32 angle = MATH_PI * (f32)view / (f32)TREE_IMPOSTOR_VIEWS;
        float3 right = { Cos(angle), 0.0f, Sin(angle) };
        float3 forward = { -Sin(angle), 0.0f, Cos(angle) };
        for (u32 i = 0; i < capture.size * capture.size; i++)
        {
            capture.color[i] = 0u;
            capture.depth[i] = -1.0e9f;
        }
        if (bark) RasterPart(&capture, bark, barkPath, barkTint, right, forward, radius, mn.y, top);
        RasterPart(&capture, leaves, leafPath, white, right, forward, radius, mn.y, top);
        ResolveView(&capture, atlas, view);

        u32 first = impostor->numVertices;
        for (u32 k = 0; k < 4u; k++)
        {
            // 0 bottom left, 1 bottom right, 2 top right, 3 top left
            f32 side = (k == 1u || k == 2u) ? 1.0f : -1.0f;
            bool upper = k >= 2u;
            float3 p = F3MulF(right, side * radius);
            p.y = upper ? top : mn.y;
            impostor->positions[first + k] = p;
            // rounded like the canopy so the planes are not lit flat
            float3 rounded = F3MulF(right, side * 0.6f);
            rounded.y = upper ? 1.0f : 0.3f;
            impostor->normals[first + k] = F3NormSafe(rounded);
            // half a texel inside the view, so the neighbours do not bleed in
            f32 inset = 0.5f / (f32)(TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS);
            f32 u = ((f32)view + (side > 0.0f ? 1.0f : 0.0f)) / (f32)TREE_IMPOSTOR_VIEWS - side * inset;
            impostor->texCoords[first + k] = (float2){ u, upper ? 0.0f : 1.0f };
            impostor->colors[first + k] = 0xFFFFFFFFu;
        }
        impostor->numVertices += 4u;
        AppendQuadIndices(impostor, first);
    }
    impostor->lodIndices[2] = 6u * TREE_IMPOSTOR_VIEWS;
}

// every part gets the same bounds from two unused vertices: the lod is picked from the center of the bounds,
// so the parts switch at the same distance
static void ShareBounds(TreePart* parts, u32 numParts, float3 mn, float3 mx)
{
    for (u32 i = 0; i < numParts; i++)
    {
        TreePart* part = &parts[i];
        if (part->numVertices + 2u > TREE_MAX_PART_VERTICES) continue;
        for (u32 k = 0; k < 2u; k++)
        {
            u32 v = part->numVertices++;
            part->positions[v] = k ? mx : mn;
            part->normals[v]   = F3Up();
            part->texCoords[v] = (float2){ 0.0f, 0.0f };
            if (part->colors) part->colors[v] = 0xFFFFFFFFu;
            if (part->tangents) part->tangents[v] = (float3){ 1.0f, 0.0f, 0.0f };
        }
    }
}

// indices hold all lods back to back, MeshBake slices them (AAttribType_AUTHORED_LODS)
static void CopyPart(MeshBuilder* out, const TreePart* part, f32 scale)
{
    for (u32 v = 0; v < part->numVertices; v++)
        out->positions[v] = F3MulF(part->positions[v], scale);
    MemCopy(out->normals, part->normals, sizeof(float3) * part->numVertices);
    MemCopy(out->texCoords, part->texCoords, sizeof(float2) * part->numVertices);
    MemCopy(out->indices, part->indices, sizeof(u32) * part->numIndices);

    for (u32 v = 0; v < part->numVertices; v++)
    {
        float3 n = out->normals[v];
        float3 t = part->tangents ? part->tangents[v] : TreeSide(n, 0.0f);
        out->tangents[v] = VecSetR(t.x, t.y, t.z, 1.0f);
    }

    APrimitive* primitive = out->primitive;
    primitive->attributes |= AAttribType_AUTHORED_LODS;
    primitive->lodPadding = (int)(TREE_LOD_REFERENCE / 16u);
    for (u32 lod = 0; lod < MESH_LOD_COUNT; lod++)
        primitive->lodNumIndices[lod] = (int)part->lodIndices[lod];

    if (!part->colors) return;
    u32* colors = (u32*)Pow2Alloc(out->alloc, sizeof(u32) * part->numVertices);
    MemCopy(colors, part->colors, sizeof(u32) * part->numVertices);
    primitive->Attributes[AAttribIdx_COLOR_0] = colors;
    primitive->attributes |= AAttribType_COLOR_0;
    primitive->colorType   = AComponentType_UNSIGNED_BYTE;
    primitive->colorCount  = 4;
    primitive->colorStride = 4;
}

// seeds of one species differ in brightness and warmth
static u32 BarkColor(const TreeDesc* desc)
{
    u32 rng = WangHash(desc->seed ^ 0xBA2CC010u);
    f32 brightness = TreeRandRange(&rng, 0.75f, 1.2f);
    f32 warmth = TreeRandRange(&rng, -0.1f, 0.1f);
    u32 r = (u32)(Saturatef32(desc->barkColor[0] * brightness * (1.0f + warmth)) * 255.0f + 0.5f);
    u32 g = (u32)(Saturatef32(desc->barkColor[1] * brightness) * 255.0f + 0.5f);
    u32 b = (u32)(Saturatef32(desc->barkColor[2] * brightness * (1.0f - warmth)) * 255.0f + 0.5f);
    return r | (g << 8u) | (b << 16u) | 0xFF000000u;
}

SceneBundle* GenerateTree(const TreeDesc* desc, const char* name)
{
    ArenaMark arenaMark = ArenaSave(&GlobalArena);
    TreeSkeleton skeleton = { 0 };
    skeleton.branches = (TreeBranch*)ArenaAllocGlobal(sizeof(TreeBranch) * TREE_MAX_BRANCHES);
    GrowSkeleton(&skeleton, desc);

    const char** bark = treeBarkPaths[Minu32(desc->barkTexture, TREE_NUM_BARK_TEXTURES - 1u)];
    const char* leafPath = treeLeafPaths[Minu32(desc->foliage.texture, TREE_NUM_LEAF_TEXTURES - 1u)];
    TreePart parts[TREE_MAX_PARTS];
    u32 numVertex[TREE_MAX_PARTS], numIndex[TREE_MAX_PARTS], numParts = 0u;

    if (desc->createTrunk)
    {
        AllocPart(&parts[numParts], false);
        BuildBark(&parts[numParts], &skeleton, desc);
        numParts++;
    }
    u32 leafPart = numParts;
    AllocPart(&parts[numParts], true);
    BuildLeaves(&parts[numParts], &skeleton, desc);
    if (parts[numParts].numVertices == 0u)
    {
        AX_WARN("tree has no leaves: %s", name);
        leafPart = TREE_MAX_PARTS;
    }
    else numParts++;

    if (numParts == 0u)
    {
        AX_WARN("tree has no geometry: %s", name);
        ArenaRestore(&GlobalArena, arenaMark);
        return NULL;
    }

    float3 mn = parts[0].positions[0], mx = mn;
    for (u32 i = 0; i < numParts; i++)
    {
        for (u32 v = 0; v < parts[i].numVertices; v++)
        {
            float3 p = parts[i].positions[v];
            mn = (float3){ Minf32(mn.x, p.x), Minf32(mn.y, p.y), Minf32(mn.z, p.z) };
            mx = (float3){ Maxf32(mx.x, p.x), Maxf32(mx.y, p.y), Maxf32(mx.z, p.z) };
        }
    }

    // a bare tree gets no impostor, it disappears on the last lod
    u32 impostorPart = TREE_MAX_PARTS;
    u32* atlas = NULL;
    if (leafPart < TREE_MAX_PARTS)
    {
        impostorPart = numParts++;
        AllocPart(&parts[impostorPart], true);
        atlas = (u32*)ArenaAllocGlobal(sizeof(u32) * TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS);
        f32 barkTint[3];
        u32 packed = BarkColor(desc);
        for (u32 c = 0; c < 3u; c++) barkTint[c] = (f32)((packed >> (c * 8u)) & 0xFFu) * (1.0f / 255.0f);
        BuildImpostor(&parts[impostorPart], atlas, desc->createTrunk ? &parts[0] : NULL, bark[0], barkTint,
                      &parts[leafPart], leafPath, mn, mx);
    }
    ShareBounds(parts, numParts, mn, mx);

    for (u32 i = 0; i < numParts; i++)
    {
        numVertex[i] = parts[i].numVertices;
        numIndex[i]  = parts[i].numIndices;
    }
    MeshBuilder builders[TREE_MAX_PARTS];
    MeshBuilder_CreateParts(builders, numParts, numVertex, numIndex, name);
    SceneBundle* bundle = builders[0].bundle;

    for (u32 i = 0; i < numParts; i++)
    {
        CopyPart(&builders[i], &parts[i], desc->scale);
        MaterialDesc material = MaterialDesc_Default();
        if (i == impostorPart)
        {
            material.baseColorTexture = SceneBundle_AddImageMemory(bundle, atlas, TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS, TREE_IMPOSTOR_SIZE);
            material.alphaMode   = AMaterialAlphaMode_MaskAllLods;
            material.alphaCutoff = 0.35f; // mips thin the coverage out
            material.doubleSided = true;
        }
        else if (i == leafPart)
        {
            material.baseColorTexture = SceneBundle_AddImageFile(bundle, leafPath);
            material.alphaMode   = AMaterialAlphaMode_MaskAllLods;
            material.doubleSided = true;
        }
        else
        {
            material.baseColorTexture         = SceneBundle_AddImageFile(bundle, bark[0]);
            material.normalTexture            = SceneBundle_AddImageFile(bundle, bark[1]);
            material.metallicRoughnessTexture = SceneBundle_AddImageFile(bundle, bark[2]);
            material.metallic  = 0.0f;
            material.roughness = 1.0f; // scales the roughness texture
            material.baseColor = BarkColor(desc);
        }
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, i, SceneBundle_AddMaterial(bundle, &material));
    }
    ArenaRestore(&GlobalArena, arenaMark);
    return bundle;
}

static TreeBranchLevel Level(u32 count, bool terminal, f32 start, f32 end, f32 angle,
                             f32 length, f32 radius, u32 segments, f32 gnarl, f32 upForce)
{
    TreeBranchLevel level = { 0 };
    level.count    = count;
    level.terminal = terminal;
    level.start    = start;
    level.end      = end;
    level.angle    = angle;
    level.length   = length;
    level.radius   = radius;
    level.segments = segments;
    level.gnarl    = gnarl;
    level.upForce  = upForce;
    return level;
}

static void Trunk(TreeDesc* desc, u32 quality, f32 height, f32 bottom, f32 top, f32 lean, f32 wobble)
{
    desc->trunk.quality      = quality;
    desc->trunk.height       = height;
    desc->trunk.radiusBottom = bottom;
    desc->trunk.radiusTop    = top;
    desc->trunk.lean         = lean;
    desc->trunk.wobble       = wobble;
}

static void Leaves(TreeDesc* desc, u32 texture, u32 count, bool tipLeaf,
                   f32 size, f32 variance, f32 start, f32 angle)
{
    desc->foliage.texture      = texture;
    desc->foliage.count        = count;
    desc->foliage.tipLeaf      = tipLeaf;
    desc->foliage.size         = size;
    desc->foliage.sizeVariance = variance;
    desc->foliage.start        = start;
    desc->foliage.angle        = angle;
}

static void Bark(TreeDesc* desc, u32 texture, f32 r, f32 g, f32 b)
{
    desc->barkTexture  = texture;
    desc->barkColor[0] = r;
    desc->barkColor[1] = g;
    desc->barkColor[2] = b;
}

static void Shading(TreeDesc* desc, f32 canopyNormals, f32 innerAO)
{
    desc->foliage.canopyNormals = canopyNormals;
    desc->foliage.innerAO       = innerAO;
}

const char* TreePresetName(TreePreset preset)
{
    static const char* names[TreePreset_Count] = {
        "Oak", "Ash", "Pine", "Bush", "Spruce", "Willow", "Cherry", "Laurel", "Fern"
    };
    return names[preset];
}

TreeDesc TreeDescPreset(TreePreset preset)
{
    TreeDesc d = { 0 };
    d.seed        = 1337u + (u32)preset * 101u;
    d.scale       = TREE_DEFAULT_SCALE;
    d.createTrunk = true;
    d.trunk.amount      = 1u;
    d.trunk.spread      = 1.0f;
    d.trunk.flareHeight = 0.15f;
    d.trunk.flareLobes  = 0.6f;
    d.foliage.crossed   = true;
    d.foliage.width     = 1.0f;
    Shading(&d, 0.8f, 0.35f);
    Bark(&d, 1u, 0.85f, 0.78f, 0.7f);

    switch (preset)
    {
        case TreePreset_Oak:
            Bark(&d, 1u, 0.8f, 0.75f, 0.68f); // dark brown
            Trunk(&d, 2, 3.5f, 0.45f, 0.1f, 0.4f, 0.3f);
            d.trunk.flare = 0.7f; d.trunk.sinkDepth = 0.1f;
            d.hasRoots = true;
            d.roots = Level(7, false, 0.0f, 0.02f, 90.0f, 0.8f, 0.6f, 5, 0.8f, -0.796f);
            d.numLevels = 3;
            d.levels[0] = Level(5, true, 0.45f, 1.0f, 60.0f, 0.9f, 0.75f, 5, 0.8f, 0.2f);
            d.levels[1] = Level(4, true, 0.2f, 1.0f, 50.0f, 0.5f, 0.6f, 3, 0.8f, 0.15f);
            d.levels[2] = Level(3, true, 0.3f, 1.0f, 50.0f, 0.45f, 0.6f, 2, 0.6f, 0.3f);
            Leaves(&d, 3u, 5, true, 0.7f, 0.3f, 0.2f, 45.0f);
            Shading(&d, 0.8f, 0.4f);
            break;

        case TreePreset_Ash:
            Bark(&d, 0u, 0.85f, 0.85f, 0.83f); // slightly greyed
            Trunk(&d, 2, 5.5f, 0.28f, 0.04f, 0.3f, 0.15f);
            d.trunk.flare = 0.7f; d.trunk.flareHeight = 0.32f; d.trunk.flareLobes = 1.0f; d.trunk.sinkDepth = 0.14f;
            d.hasRoots = true;
            d.roots = Level(6, false, 0.0f, 0.03f, 90.0f, 0.271f, 0.6f, 5, 1.2f, -0.837f);
            d.numLevels = 3;
            d.levels[0] = Level(7, true, 0.382f, 0.92f, 52.0f, 0.5f, 0.65f, 3, 0.25f, 0.2f);
            d.levels[1] = Level(4, true, 0.048f, 1.0f, 45.0f, 0.406f, 0.6f, 2, 0.4f, 0.5f);
            d.levels[2] = Level(3, true, 0.121f, 0.94f, 50.0f, 0.487f, 0.6f, 1, 0.3f, 0.4f);
            Leaves(&d, 0u, 4, true, 0.54f, 0.25f, 0.2f, 55.0f);
            break;

        case TreePreset_Bush:
            d.createTrunk = false;
            d.scale = 1.5f;
            Trunk(&d, 1, 0.2f, 0.04f, 0.0f, 0.0f, 0.0f);
            d.numLevels = 1;
            d.levels[0] = Level(10, false, 0.0f, 1.0f, 52.844f, 0.461f, 1.0f, 1, 0.0f, 0.5f);
            Leaves(&d, 2u, 14, false, 0.76f, 0.322f, 0.0f, 40.0f);
            Shading(&d, 0.8f, 0.35f);
            break;

        case TreePreset_Pine:
            Bark(&d, 0u, 0.75f, 0.55f, 0.42f); // reddish
            Trunk(&d, 2, 4.0f, 0.2f, 0.01f, 0.473f, 0.0f);
            d.numLevels = 1;
            d.levels[0] = Level(51, false, 0.421f, 1.0f, 90.0f, 0.356f, 0.6f, 3, 0.676f, -0.587f);
            d.levels[0].lengthCurve = (TreeCurve){ 3, {{ 0.0f, 1.0f }, { 0.37f, 1.0f }, { 1.0f, 0.265f }} };
            Leaves(&d, 6u, 12, false, 0.49f, 0.3f, 0.0f, 40.0f);
            d.foliage.lengthInfluence = 0.762f;
            break;

        case TreePreset_Spruce:
            Bark(&d, 1u, 0.7f, 0.6f, 0.52f); // darker brown
            Trunk(&d, 2, 8.0f, 0.25f, 0.01f, 0.05f, 0.05f);
            d.numLevels = 1;
            d.levels[0] = Level(60, false, 0.2f, 0.97f, 88.0f, 0.429f, 0.6f, 3, 0.1f, -0.6f);
            d.levels[0].lengthCurve = (TreeCurve){ 2, {{ 0.0f, 0.88f, 0.0f, -0.1416f }, { 1.0f, 0.0f, -0.5594f, 0.0f }} };
            Leaves(&d, 5u, 11, true, 1.0f, 0.2f, 0.05f, 25.0f);
            d.foliage.sizeCurve = (TreeCurve){ 2, {{ 0.0f, 1.0f }, { 0.939f, 0.605f }} };
            d.foliage.lengthInfluence = 0.33f;
            Shading(&d, 0.5f, 0.5f);
            break;

        case TreePreset_Willow:
            Trunk(&d, 2, 3.2f, 0.4f, 0.12f, 0.5f, 0.3f);
            d.trunk.sinkDepth = 0.12f;
            d.numLevels = 2;
            d.levels[0] = Level(7, true, 0.8f, 1.0f, 60.0f, 0.95f, 0.703f, 3, 0.3f, 0.078f);
            d.levels[1] = Level(3, true, 0.1f, 1.0f, 67.955f, 0.828f, 0.8f, 8, 0.1f, -3.059f);
            Leaves(&d, 3u, 12, true, 2.48f, 0.2f, 0.0f, 40.0f);
            d.foliage.offset = (float3){ 0.0f, 0.3f, 0.0f };
            d.foliage.gravity = 0.9f;
            d.foliage.width = 0.45f;
            Shading(&d, 0.7f, 0.4f);
            break;

        case TreePreset_Cherry:
            Trunk(&d, 2, 5.5f, 0.24f, 0.03f, 0.2f, 0.1f);
            d.numLevels = 2;
            d.levels[0] = Level(10, true, 0.3f, 0.95f, 55.0f, 0.4f, 0.6f, 3, 0.25f, 0.35f);
            d.levels[1] = Level(4, true, 0.2f, 1.0f, 45.0f, 0.5f, 0.6f, 2, 0.3f, 0.3f);
            Leaves(&d, 2u, 8, true, 1.3f, 0.25f, 0.2f, 40.0f);
            Shading(&d, 0.8f, 0.4f);
            break;

        case TreePreset_Laurel:
            Trunk(&d, 2, 4.0f, 0.18f, 0.03f, 0.15f, 0.2f);
            d.numLevels = 2;
            d.levels[0] = Level(12, true, 0.12f, 0.95f, 42.0f, 0.45f, 0.6f, 3, 0.3f, 0.4f);
            d.levels[1] = Level(4, true, 0.2f, 1.0f, 45.0f, 0.45f, 0.6f, 2, 0.3f, 0.3f);
            Leaves(&d, 3u, 9, true, 0.45f, 0.2f, 0.1f, 35.0f);
            Shading(&d, 0.9f, 0.3f);
            break;

        case TreePreset_Fern:
        default:
            Trunk(&d, 2, 3.2f, 0.2f, 0.16f, 0.25f, 0.1f);
            Leaves(&d, 4u, 12, true, 2.3f, 0.2f, 0.95f, 62.0f);
            Shading(&d, 0.6f, 0.5f);
            break;
    }
    return d;
}

typedef struct TreeFileHeader_
{
    u32 version;
    u32 size;
} TreeFileHeader;

static void TreeFilePath(TreePreset preset, char* out)
{
    char* p = WStr(out, TREE_ASSET_DIR);
    p = WStr(p, TreePresetName(preset));
    p = WStr(p, ".tree");
    *p = '\0';
}

TreeDesc TreeDescLoad(TreePreset preset)
{
    TreeDesc desc = TreeDescPreset(preset);
    char path[256];
    TreeFilePath(preset, path);
    if (!FileExist(path)) return desc;

    AFile file = AFileOpen(path, AOpenFlag_ReadBinary);
    if (!AFileExist(file)) { AX_WARN("tree file open failed: %s", path); return desc; }
    TreeFileHeader header = { 0 };
    TreeDesc saved;
    AFileRead(&header, sizeof(header), file, 1);
    if (header.version == TREE_FILE_VERSION && header.size == sizeof(TreeDesc))
    {
        AFileRead(&saved, sizeof(saved), file, 1);
        desc = saved;
    }
    else AX_WARN("tree file is outdated, using the preset: %s", path);
    AFileClose(file);
    return desc;
}

bool TreeDescSave(TreePreset preset, const TreeDesc* desc)
{
    char path[256];
    TreeFilePath(preset, path);
    AFile file = AFileOpen(path, AOpenFlag_WriteBinary);
    if (!AFileExist(file)) { AX_WARN("tree file write failed: %s", path); return false; }
    TreeFileHeader header = { TREE_FILE_VERSION, sizeof(TreeDesc) };
    AFileWrite(&header, sizeof(header), file, 1);
    AFileWrite(desc, sizeof(*desc), file, 1);
    AFileClose(file);
    return true;
}

void TreeDescRemove(TreePreset preset)
{
    char path[256];
    TreeFilePath(preset, path);
    if (FileExist(path)) RemoveFile(path);
}

void FreeTreeBundle(SceneBundle* bundle)
{
    if (!bundle) return;
    FreeSceneBundle(bundle);
    DeAllocTLSF(bundle);
}
