// Procedural trees: trunk and branch tubes plus leaf cards.
// Ported from cosmo_tree_gen, Copyright (c) 2026 CosmonautFrog, MIT License
// (Assets/Foliage/CosmoTree/LICENSE.md). https://github.com/FrogCosmonaut/cosmo_tree_gen
#include "TreeGenInternal.h"
#include "Include/Random.h"
#include "Include/FileSystem.h"
#include "Include/Algorithm.h"
#include "Math/Perlin.h"

#define TREE_MAX_RADIAL 36u // sides of the thickest tube, see BuildBark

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


// scratch memory of the generator: the global arena on the main thread, a private one on a worker
static AX_THREAD_LOCAL Arena* tTreeArena;

Arena* TreeArena(void)
{
    return tTreeArena ? tTreeArena : &GlobalArena;
}

void TreeGen_SetThreadArena(Arena* arena)
{
    tTreeArena = arena;
}

// stands in for an empty lod, zero index counts upset the bvh and the validation
void AppendDegenerate(TreePart* part)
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

void GrowSkeleton(TreeSkeleton* skeleton, const TreeDesc* desc)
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
    // four vertices at a time, the lanes past the end repeat the last one and are not written back
    for (u32 i = 0; i < count; i += 4u)
    {
        u32 index[4];
        for (u32 k = 0; k < 4u; k++) index[k] = Minu32(i + k, count - 1u);
        v128f x = VecSetR(vertices[index[0]].x, vertices[index[1]].x, vertices[index[2]].x, vertices[index[3]].x);
        v128f y = VecSetR(vertices[index[0]].y, vertices[index[1]].y, vertices[index[2]].y, vertices[index[3]].y);
        v128f z = VecSetR(vertices[index[0]].z, vertices[index[1]].z, vertices[index[2]].z, vertices[index[3]].z);
        v128f s = VecMin(VecSub(VecOne(), VecMulf(y, 1.0f / reach)), VecOne());
        u32 flared = (u32)VecMovemask(VecCmpGt(s, VecZero()));
        if (!flared) continue;

        v128f ox = VecSubf(x, center.x), oz = VecSubf(z, center.z);
        v128f invLen = VecDiv(VecOne(), VecMax(VecSqrt(VecFmadd(ox, ox, VecMul(oz, oz))), VecSet1(1.0e-5f)));
        // sampled on a unit circle so it wraps around the trunk without a seam
        Vec2W p = Vec2WFromV(VecFmadd(VecMul(ox, invLen), VecSet1(1.3f), VecSet1(7.3f)),
                             VecFmadd(VecMul(oz, invLen), VecSet1(1.3f), VecSet1(3.1f)));
        v128f lobe = Perlin2FBM(p, 1, 0.5f, 2.0f, seed);
        v128f s3 = VecMul(VecMul(s, s), s);
        v128f grow = VecFmadd(VecMul(VecMulf(s3, trunk->flare), VecFmadd(lobe, VecSet1(2.0f * trunk->flareLobes), VecOne())),
                              VecOne(), VecOne());

        ALIGNSIMD f32 newX[4], newZ[4];
        VecStore(newX, VecFmadd(ox, grow, VecSet1(center.x)));
        VecStore(newZ, VecFmadd(oz, grow, VecSet1(center.z)));
        for (u32 k = 0; k < 4u && i + k < count; k++)
        {
            if (!(flared & (1u << k))) continue; // above the flare nothing moves
            vertices[i + k].x = newX[k];
            vertices[i + k].z = newZ[k];
        }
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

    // every ring has the same shape, its angles are worked out once
    f32 ringCos[TREE_MAX_RADIAL], ringSin[TREE_MAX_RADIAL];
    radial = Minu32(radial, TREE_MAX_RADIAL);
    for (u32 j = 0; j < radial; j++)
    {
        f32 angle = MATH_PI * 2.0f * (f32)j / (f32)radial;
        ringCos[j] = Cos(angle);
        ringSin[j] = Sin(angle);
    }

    for (u32 i = 0; i < count; i++)
    {
        tangent = F3NormSafe(F3Sub(points[Minu32(i + 1u, count - 1u)], points[i > 0u ? i - 1u : 0u]));
        normal = F3NormSafe(F3Sub(normal, F3MulF(tangent, F3Dot(normal, tangent))));
        v128f n = Vec3Load(&normal.x);
        v128f b = Vec3Cross(n, Vec3Load(&tangent.x));
        v128f c = Vec3Load(&points[i].x);
        float3* row = vertices + i * ring;
        for (u32 j = 0; j < radial; j++)
            row[j] = Vec3Get(VecFmadd(n, VecSet1(ringCos[j] * radii[i]), VecFmadd(b, VecSet1(ringSin[j] * radii[i]), c)));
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
    for (u32 v = 0; v < numVertex; v++) normals[v] = Vec3Get(Vec3NormVSafe(Vec3Load(&normals[v].x)));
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
            step += VecGetX(Vec3LenV(VecSub(Vec3Load(&row[j].x), Vec3Load(&vertices[(i - 1u) * ring + j].x))));
        length += step / (f32)radial;

        for (u32 j = 0; j < ring; j++)
        {
            // u and v decrease so the texture is upright and not mirrored seen from outside
            u32 v = i * ring + j;
            uvs[v] = (float2){ (1.0f - (f32)j / (f32)radial) * repeats + offsetU, -length * density + offsetV };
            v128f along = VecSub(Vec3Load(&row[(j + radial - 1u) % radial].x), Vec3Load(&row[(j + 1u) % radial].x));
            v128f n = Vec3Load(&normals[v].x);
            along = VecSub(along, VecMul(n, Vec3DotV(along, n)));
            tangents[v] = Vec3Get(Vec3NormVSafe(along));
        }
    }
    uvs[apex] = (float2){ repeats * 0.5f + offsetU, -(length + radii[count - 1u]) * density + offsetV };
    tangents[apex] = TreeSide(normals[apex], 0.0f);

    part->numVertices += numVertex;
    part->numIndices  += ni;
}

// lod 0 is the full skeleton, lod 1 drops sides, the last lod is the impostor
void BuildBark(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc)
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

void AppendQuadIndices(TreePart* part, u32 first)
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

// p is relative to the canopy center and scaled by the inverse radii, a unit sphere around the canopy
static v128f CanopyDirection(v128f p)
{
    v128f outward = Vec3NormVSafe(p);
    f32 t = Saturatef32(VecGetX(Vec3LenV(p)) * 2.0f);
    return Vec3NormVSafe(VecLerp(VecSetR(0.0f, 1.0f, 0.0f, 0.0f), outward, t * t * (3.0f - 2.0f * t)));
}

// card normals blend towards an ellipsoid around all leaves so the canopy is lit as one volume,
// vertex color is a fake ao, darker in the center
static void CanopyShading(TreePart* part, const TreeFoliageDesc* foliage)
{
    if (part->numVertices == 0u) return;
    v128f mn, mx;
    PartBoundsV(part, 1u, &mn, &mx);
    v128f center = VecMulf(VecAdd(mn, mx), 0.5f);
    v128f invRadii = VecDiv(VecOne(), VecMax(VecMulf(VecSub(mx, mn), 0.5f), VecSet1(0.01f)));

    for (u32 q = 0; q < part->numVertices; q += 4u)
    {
        v128f p[4];
        for (u32 k = 0; k < 4u; k++) p[k] = Vec3Load(&part->positions[q + k].x);
        v128f card = Vec3NormVSafe(Vec3Cross(VecSub(p[1], p[0]), VecSub(p[3], p[0])));
        v128f mid = VecMul(VecSub(VecMulf(VecAdd(p[0], p[2]), 0.5f), center), invRadii);
        if (Vec3DotfV(card, CanopyDirection(mid)) < 0.0f) card = VecNeg(card);

        for (u32 k = 0; k < 4u; k++)
        {
            v128f local = VecMul(VecSub(p[k], center), invRadii);
            v128f normal = VecLerp(card, CanopyDirection(local), foliage->canopyNormals);
            part->normals[q + k] = Vec3Get(Vec3NormVSafe(normal));
            f32 depth = Minf32(VecGetX(Vec3LenV(local)), 1.0f);
            part->colors[q + k] = MakeRGBGrayScale((u8)(Lerpf32(foliage->innerAO, 1.0f, depth) * 255.0f + 0.5f));
        }
    }
}

void BuildLeaves(TreePart* part, const TreeSkeleton* skeleton, const TreeDesc* desc)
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

#define BERRY_CLUSTERS     48u
#define BERRY_PER_CLUSTER  4u
#define BERRY_RADIUS       0.055f // world units, the character is about 3.5 tall

static void AppendBerry(TreePart* part, float3 center, f32 radius, u32 shade)
{
    static const u8 faces[20][3] = {
        { 0, 11, 5 }, { 0, 5, 1 }, { 0, 1, 7 }, { 0, 7, 10 }, { 0, 10, 11 }, { 1, 5, 9 }, { 5, 11, 4 },
        { 11, 10, 2 }, { 10, 7, 6 }, { 7, 1, 8 }, { 3, 9, 4 }, { 3, 4, 2 }, { 3, 2, 6 }, { 3, 6, 8 },
        { 3, 8, 9 }, { 4, 9, 5 }, { 2, 4, 11 }, { 6, 2, 10 }, { 8, 6, 7 }, { 9, 8, 1 }
    };
    const f32 g = 1.61803398875f;
    const float3 corners[12] = {
        { -1.0f, g, 0.0f }, { 1.0f, g, 0.0f }, { -1.0f, -g, 0.0f }, { 1.0f, -g, 0.0f },
        { 0.0f, -1.0f, g }, { 0.0f, 1.0f, g }, { 0.0f, -1.0f, -g }, { 0.0f, 1.0f, -g },
        { g, 0.0f, -1.0f }, { g, 0.0f, 1.0f }, { -g, 0.0f, -1.0f }, { -g, 0.0f, 1.0f }
    };
    if (part->numVertices + 12u > part->maxVertices || part->numIndices + 60u > part->maxIndices) return;
    u32 first = part->numVertices;
    for (u32 i = 0; i < 12u; i++)
    {
        float3 n = F3Norm(corners[i]);
        part->positions[first + i] = F3Add(center, F3MulF(n, radius));
        part->normals[first + i]   = n;
        part->texCoords[first + i] = (float2){ 0.0f, 0.0f };
        part->colors[first + i]    = MakeRGBGrayScale((u8)shade);
    }
    for (u32 f = 0; f < 20u; f++)
        for (u32 k = 0; k < 3u; k++) part->indices[part->numIndices++] = first + faces[f][k];
    part->numVertices += 12u;
}

// bunches of berries on the outside of the leaf cloud, so they show
static void BuildBerries(TreePart* part, const TreePart* leaves, const TreeDesc* desc)
{
    u32 numCards = leaves->lodIndices[0] / 6u;
    if (numCards == 0u) return;
    float3 mn, mx;
    PartBounds(leaves, 1u, &mn, &mx);
    float3 center = F3MulF(F3Add(mn, mx), 0.5f);
    float3 radii = F3MulF(F3Sub(mx, mn), 0.5f);
    f32 radius = BERRY_RADIUS / Maxf32(desc->scale, 0.01f);
    u32 rng = WangHash(desc->seed ^ 0xBE55135u);

    u32 numClusters = 0u;
    u32 clusterStart[BERRY_CLUSTERS];
    for (u32 attempt = 0; attempt < BERRY_CLUSTERS * 8u && numClusters < BERRY_CLUSTERS; attempt++)
    {
        u32 card = Minu32((u32)(TreeRand01(&rng) * (f32)numCards), numCards - 1u);
        const float3* p = leaves->positions + card * 4u;
        float3 mid = F3MulF(F3Add(p[0], p[2]), 0.5f);
        float3 out = F3Sub(mid, center);
        float3 unit = { out.x / Maxf32(radii.x, 0.01f), out.y / Maxf32(radii.y, 0.01f), out.z / Maxf32(radii.z, 0.01f) };
        // the outer shell, not under the bush
        if (F3Dot(unit, unit) < 0.4f || unit.y < -0.45f) continue;
        mid = F3Add(mid, F3MulF(F3NormSafe(out), radius * 2.0f));

        clusterStart[numClusters++] = part->numVertices;
        for (u32 b = 0; b < BERRY_PER_CLUSTER; b++)
        {
            float3 offset = { TreeRandRange(&rng, -1.4f, 1.4f), TreeRandRange(&rng, -1.4f, 0.6f), TreeRandRange(&rng, -1.4f, 1.4f) };
            AppendBerry(part, F3Add(mid, F3MulF(offset, radius)), radius * TreeRandRange(&rng, 0.8f, 1.15f),
                        (u32)TreeRandRange(&rng, 190.0f, 255.0f));
        }
    }
    if (part->numIndices == 0u) return;
    part->lodIndices[0] = part->numIndices;

    // lod 1 keeps the first two berries of every bunch, they reuse the vertices
    u32 start = part->numIndices;
    for (u32 c = 0; c < numClusters; c++)
    {
        u32 firstBerry = (clusterStart[c] / 12u) * 60u;
        for (u32 i = 0; i < 2u * 60u && firstBerry + i < part->lodIndices[0] && part->numIndices < part->maxIndices; i++)
            part->indices[part->numIndices++] = part->indices[firstBerry + i];
    }
    part->lodIndices[1] = part->numIndices - start;
    AppendDegenerate(part);
    part->lodIndices[2] = 3u;
}

void AllocPartSized(TreePart* part, bool colored, u32 maxVertices, u32 maxIndices)
{
    MemSet(part, 0, sizeof(*part));
    part->maxVertices = maxVertices;
    part->maxIndices  = maxIndices;
    part->positions = (float3*)TreeAlloc(sizeof(float3) * maxVertices);
    part->normals   = (float3*)TreeAlloc(sizeof(float3) * maxVertices);
    part->texCoords = (float2*)TreeAlloc(sizeof(float2) * maxVertices);
    part->indices   = (u32*)TreeAlloc(sizeof(u32) * maxIndices);
    if (colored)
        part->colors = (u32*)TreeAlloc(sizeof(u32) * maxVertices);
    else
        part->tangents = (float3*)TreeAlloc(sizeof(float3) * maxVertices);
}

void AllocPart(TreePart* part, bool colored)
{
    AllocPartSized(part, colored, TREE_MAX_PART_VERTICES, TREE_MAX_PART_INDICES);
}

// every part gets the same bounds from two unused vertices: the lod is picked from the center of the bounds,
// so the parts switch at the same distance
void ShareBounds(TreePart* parts, u32 numParts, float3 mn, float3 mx)
{
    for (u32 i = 0; i < numParts; i++)
    {
        TreePart* part = &parts[i];
        if (part->numVertices + 2u > part->maxVertices) continue;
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
void CopyPart(MeshBuilder* out, const TreePart* part, f32 scale)
{
    for (u32 v = 0; v < part->numVertices; v++)
        out->positions[v] = Vec3Get(VecMulf(Vec3Load(&part->positions[v].x), scale));
    MemCopy(out->normals, part->normals, sizeof(float3) * part->numVertices);
    MemCopy(out->texCoords, part->texCoords, sizeof(float2) * part->numVertices);
    MemCopy(out->indices, part->indices, sizeof(u32) * part->numIndices);

    for (u32 v = 0; v < part->numVertices; v++)
    {
        float3 t = part->tangents ? part->tangents[v] : TreeSide(out->normals[v], 0.0f);
        v128f tangent = Vec3Load(&t.x);
        VecSetW(tangent, 1.0f);
        out->tangents[v] = tangent;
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
    v128f shift = VecMulf(VecSetR(1.0f + warmth, 1.0f, 1.0f - warmth, 0.0f), brightness);
    v128f color = VecMul(VecSetR(desc->barkColor[0], desc->barkColor[1], desc->barkColor[2], 0.0f), shift);
    return PackColor4PtrToUintV(color) | 0xFF000000u; // the packer clamps
}

void PartBoundsV(const TreePart* parts, u32 numParts, v128f* outMin, v128f* outMax)
{
    v128f mn = VecSet1(1.0e30f), mx = VecSet1(-1.0e30f);
    for (u32 i = 0; i < numParts; i++)
    {
        for (u32 v = 0; v < parts[i].numVertices; v++)
        {
            v128f p = Vec3Load(&parts[i].positions[v].x);
            mn = VecMin(mn, p);
            mx = VecMax(mx, p);
        }
    }
    bool empty = VecGetX(mn) > VecGetX(mx);
    *outMin = empty ? VecZero() : mn;
    *outMax = empty ? VecZero() : mx;
}

void PartBounds(const TreePart* parts, u32 numParts, float3* outMin, float3* outMax)
{
    v128f mn, mx;
    PartBoundsV(parts, numParts, &mn, &mx);
    *outMin = Vec3Get(mn);
    *outMax = Vec3Get(mx);
}

u32 AddBarkMaterial(SceneBundle* bundle, const TreeDesc* desc)
{
    const char** bark = treeBarkPaths[Minu32(desc->barkTexture, TREE_NUM_BARK_TEXTURES - 1u)];
    MaterialDesc material = MaterialDesc_Default();
    material.baseColorTexture         = SceneBundle_AddImageFile(bundle, bark[0]);
    material.normalTexture            = SceneBundle_AddImageFile(bundle, bark[1]);
    material.metallicRoughnessTexture = SceneBundle_AddImageFile(bundle, bark[2]);
    material.metallic  = 0.0f;
    material.roughness = 1.0f; // scales the roughness texture
    material.baseColor = BarkColor(desc);
    return SceneBundle_AddMaterial(bundle, &material);
}

static void SetBarkMaterial(SceneBundle* bundle, const TreeDesc* desc, u32 part)
{
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, part, AddBarkMaterial(bundle, desc));
}

u32 AddLeafMaterial(SceneBundle* bundle, const TreeDesc* desc)
{
    MaterialDesc material = MaterialDesc_Default();
    material.baseColorTexture = SceneBundle_AddImageFile(bundle, treeLeafPaths[Minu32(desc->foliage.texture, TREE_NUM_LEAF_TEXTURES - 1u)]);
    material.alphaMode   = AMaterialAlphaMode_MaskAllLods;
    material.doubleSided = true;
    return SceneBundle_AddMaterial(bundle, &material);
}

static void SetLeafMaterial(SceneBundle* bundle, const TreeDesc* desc, u32 part)
{
    SceneBundle_SetPrimitiveMaterial(bundle, 0u, part, AddLeafMaterial(bundle, desc));
}

SceneBundle* GenerateTree(const TreeDesc* desc, const char* name)
{
    ArenaMark arenaMark = ArenaSave(TreeArena());
    TreeSkeleton skeleton = { 0 };
    skeleton.branches = (TreeBranch*)TreeAlloc(sizeof(TreeBranch) * TREE_MAX_BRANCHES);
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

    u32 berryPart = TREE_MAX_PARTS;
    if (desc->berryColor && leafPart < TREE_MAX_PARTS)
    {
        AllocPart(&parts[numParts], true);
        BuildBerries(&parts[numParts], &parts[leafPart], desc);
        if (parts[numParts].numVertices) berryPart = numParts++;
    }

    if (numParts == 0u)
    {
        AX_WARN("tree has no geometry: %s", name);
        ArenaRestore(TreeArena(), arenaMark);
        return NULL;
    }

    float3 mn, mx;
    PartBounds(parts, numParts, &mn, &mx);

    // a bare tree gets no impostor, it disappears on the last lod
    u32 impostorPart = TREE_MAX_PARTS;
    u32* atlas = NULL;
    if (leafPart < TREE_MAX_PARTS)
    {
        impostorPart = numParts++;
        AllocPart(&parts[impostorPart], true);
        atlas = (u32*)TreeAlloc(sizeof(u32) * TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS);
        ALIGNSIMD f32 barkTint[4];
        VecStore(barkTint, UnpackColor4Uint(BarkColor(desc)));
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
        if (i == leafPart) { SetLeafMaterial(bundle, desc, i); continue; }
        if (i == berryPart)
        {
            MaterialDesc berry = MaterialDesc_Default();
            berry.baseColor = desc->berryColor;
            berry.metallic  = 0.0f;
            berry.roughness = 0.3f;
            SceneBundle_SetPrimitiveMaterial(bundle, 0u, i, SceneBundle_AddMaterial(bundle, &berry));
            continue;
        }
        if (i != impostorPart) { SetBarkMaterial(bundle, desc, i); continue; }

        MaterialDesc material = MaterialDesc_Default();
        material.baseColorTexture = SceneBundle_AddImageMemoryNamed(bundle, name, atlas, TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS, TREE_IMPOSTOR_SIZE);
        material.alphaMode   = AMaterialAlphaMode_MaskAllLods;
        material.alphaCutoff = 0.35f; // mips thin the coverage out
        material.doubleSided = true;
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, i, SceneBundle_AddMaterial(bundle, &material));
    }
    ArenaRestore(TreeArena(), arenaMark);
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

void FreeRuntimeBundle(SceneBundle* bundle)
{
    if (!bundle) return;
    FreeSceneBundle(bundle);
    DeAllocTLSF(bundle);
}
