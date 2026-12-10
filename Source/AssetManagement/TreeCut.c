// Trees under the axe: the trunk split into a stump, a band of wedge pieces and the rest of the tree, and the log mesh
#include "TreeGenInternal.h"
#include "Math/Perlin.h"

//------------------------------------------------------------------------
// pieces of a tree under the axe. the trunk is split into a stump, a band of wedge pieces the axe knocks out one by one
// and the rest of the tree. the edges of the band are bumpy so the break is not a clean saw cut. every part keeps
// the origin of the tree, so the cut tree spawns where the standing one was

#define TREE_CUT_MAX_SEGMENTS  4096u
#define TREE_LOG_SIDES         16u
#define TREE_CUT_SECTORS       64u     // bark distance lookup around the trunk
#define TREE_PIECE_VERTICES    16384u
#define TREE_PIECE_INDICES     (TREE_PIECE_VERTICES * 3u)
#define TREE_SMALL_VERTICES    4096u
#define TREE_SMALL_INDICES     (TREE_SMALL_VERTICES * 3u)
#define TREE_CUT_PARTS         (2u + TREE_CUT_PIECES * 2u + 3u) // stump bark and cap, pieces bark and sides, upper bark, cap and leaves
#define TREE_MAX_CLIP_SURFACES 4u
#define TREE_CLIP_MAX_POLY     (3u + TREE_MAX_CLIP_SURFACES)
#define TREE_CAP_RINGS         4u     // rings of a cap fan, carry the bumps of the cut surface
#define TREE_SIDE_STEPS        6u     // steps along the radius of a piece side
#define TREE_CUT_ROUGHNESS     0.22f  // meters, height of the bumps on the cut surfaces
#define TREE_CUT_BUMP_SIZE     0.045f // meters between bumps
#define TREE_LOG_ROUGHNESS     0.08f  // log lengths, height of the bumps on the log ends
#define TREE_LOG_BUMP_SIZE     0.13f  // log radii between bumps

typedef enum TreeMaterialKind_
{
    TreeMaterial_Bark,
    TreeMaterial_Wood, // end grain with growth rings, Scripts/GenerateWoodRings.py
    TreeMaterial_Pale, // fresh wood along the grain, the sides of a knocked out piece
    TreeMaterial_Leaf,
    TreeMaterial_Count
} TreeMaterialKind;

typedef struct CutSegment_
{
    float3 a, b;
} CutSegment;

typedef struct ClipVertex_
{
    float3 p, n, t;
    float2 uv;
} ClipVertex;

// one side of a cut, kept where distance >= 0. a horizontal surface is bumpy, the bumps grow from nothing at the axis
// to full height at the bark so the fans of the caps and the radial faces follow it exactly
typedef struct ClipSurface_
{
    float3 axis;      // point on the trunk axis, y unused
    float3 normal;    // vertical planes through the axis
    f32    baseY;     // horizontal surfaces
    f32    roughness; // height of the perlin bumps, mesh units
    f32    frequency; // of the bumps, per mesh unit
    f32    radius;    // full bump height from this distance on
    u32    seed;
    f32    sign;      // 1 keeps above or in front, -1 below or behind
    const f32* vertexY; // surface height under every vertex of the part being clipped, NULL to compute it
    bool   horizontal;
} ClipSurface;

static const f32 treeWoodColor[4] = { 0.62f, 0.46f, 0.27f, 1.0f };

static u32 AddFlatMaterial(SceneBundle* bundle, const f32 color[4])
{
    MaterialDesc material = MaterialDesc_Default();
    material.baseColor = PackColor4PtrToUint(color);
    material.metallic  = 0.0f;
    material.roughness = 0.85f;
    material.doubleSided = true; // a hole in a cut would show the inside of the trunk
    return SceneBundle_AddMaterial(bundle, &material);
}

static u32 AddRingsMaterial(SceneBundle* bundle)
{
    MaterialDesc material = MaterialDesc_Default();
    material.baseColorTexture = SceneBundle_AddImageFile(bundle, TREE_ASSET_DIR "WoodRings.png");
    material.metallic  = 0.0f;
    material.roughness = 0.85f;
    material.doubleSided = true;
    return SceneBundle_AddMaterial(bundle, &material);
}

// a triangle with its own vertices, the winding flips when it doesn't face the given direction
static void AppendTriangle(TreePart* part, const float3 p[3], const float3 n[3], const float2 uv[3],
                           const float3 t[3], float3 facing)
{
    if (part->numVertices + 3u > part->maxVertices || part->numIndices + 3u > part->maxIndices) return;
    u32 first = part->numVertices;
    bool flip = F3Dot(F3Cross(F3Sub(p[1], p[0]), F3Sub(p[2], p[0])), facing) < 0.0f;
    for (u32 k = 0; k < 3u; k++)
    {
        part->positions[first + k] = p[k];
        part->normals[first + k]   = n[k];
        part->texCoords[first + k] = uv[k];
        part->tangents[first + k]  = t[k];
    }
    part->indices[part->numIndices++] = first;
    part->indices[part->numIndices++] = first + (flip ? 2u : 1u);
    part->indices[part->numIndices++] = first + (flip ? 1u : 2u);
    part->numVertices += 3u;
}

// height of a horizontal surface at four points: perlin bumps that fade in from the axis, where the fans of the caps meet
static v128f SurfaceY4(const ClipSurface* s, v128f x, v128f z)
{
    v128f dx = VecSubf(x, s->axis.x), dz = VecSubf(z, s->axis.z);
    v128f fade = VecMin(VecMulf(VecSqrt(VecFmadd(dx, dx, VecMul(dz, dz))), 1.0f / Maxf32(s->radius, 1.0e-4f)), VecOne());
    Vec2W at = { VecMulf(x, s->frequency), VecMulf(z, s->frequency) };
    v128f bumps = Perlin2(at, VeciSet1(s->seed));
    return VecAddf(VecMul(bumps, VecMulf(fade, s->roughness)), s->baseY);
}

static f32 SurfaceY(const ClipSurface* s, f32 x, f32 z)
{
    return VecGetX(SurfaceY4(s, VecSet1(x), VecSet1(z)));
}

// the surface height under every vertex of a part, four at a time. padded to a multiple of four
static f32* SurfaceAtVertices(const ClipSurface* s, const TreePart* part)
{
    u32 count = (part->numVertices + 3u) & ~3u;
    f32* out = (f32*)TreeAlloc(sizeof(f32) * Maxu32(count, 4u));
    for (u32 v = 0; v < count; v += 4u)
    {
        const float3* p = part->positions;
        u32 last = part->numVertices - 1u;
        u32 i0 = Minu32(v, last), i1 = Minu32(v + 1u, last), i2 = Minu32(v + 2u, last), i3 = Minu32(v + 3u, last);
        v128f x = VecSetR(p[i0].x, p[i1].x, p[i2].x, p[i3].x);
        v128f z = VecSetR(p[i0].z, p[i1].z, p[i2].z, p[i3].z);
        VecStore(out + v, SurfaceY4(s, x, z));
    }
    return out;
}

static f32 ClipDistance(const ClipSurface* s, float3 p)
{
    if (!s->horizontal) return s->sign * ((p.x - s->axis.x) * s->normal.x + (p.z - s->axis.z) * s->normal.z);
    return s->sign * (p.y - SurfaceY(s, p.x, p.z));
}

// distance of a vertex of the source part, the horizontal surfaces read their precomputed heights
static f32 VertexDistance(const ClipSurface* s, const TreePart* src, u32 v)
{
    if (s->horizontal && s->vertexY) return s->sign * (src->positions[v].y - s->vertexY[v]);
    return ClipDistance(s, src->positions[v]);
}

static ClipVertex ClipLoad(const TreePart* src, u32 v)
{
    return (ClipVertex){ src->positions[v], src->normals[v], src->tangents[v], src->texCoords[v] };
}

static ClipVertex ClipLerp(const ClipVertex* a, const ClipVertex* b, f32 s)
{
    ClipVertex out;
    out.p  = F3Lerp(a->p, b->p, s);
    out.n  = F3NormSafe(F3Lerp(a->n, b->n, s));
    out.t  = F3NormSafe(F3Lerp(a->t, b->t, s));
    out.uv = (float2){ Lerpf32(a->uv.x, b->uv.x, s), Lerpf32(a->uv.y, b->uv.y, s) };
    return out;
}

static u32 ClipStore(TreePart* dst, const ClipVertex* v)
{
    if (dst->numVertices >= dst->maxVertices - 2u) return 0u; // the last two hold the shared bounds
    u32 i = dst->numVertices++;
    dst->positions[i] = v->p;
    dst->normals[i]   = v->n;
    dst->tangents[i]  = v->t;
    dst->texCoords[i] = v->uv;
    return i;
}

static void ClipPush(TreePart* dst, u32 a, u32 b, u32 c)
{
    if (dst->numIndices + 3u > dst->maxIndices) return;
    dst->indices[dst->numIndices++] = a;
    dst->indices[dst->numIndices++] = b;
    dst->indices[dst->numIndices++] = c;
}

// copies the lod 0 triangles inside every surface, triangles across one get cut. segments, when given, collects
// where the first surface crosses the mesh, the outline of a cap
static void ClipPart(const TreePart* src, TreePart* dst, const ClipSurface* surfaces, u32 numSurfaces, u32* remap,
                     CutSegment* segments, u32* numSegments)
{
    for (u32 v = 0; v < src->numVertices; v++) remap[v] = ~0u;

    for (u32 i = 0; i + 2u < src->lodIndices[0]; i += 3u)
    {
        ClipVertex poly[TREE_CLIP_MAX_POLY];
        u32 n = 3u;
        bool inside = true, outside = false;
        for (u32 k = 0; k < 3u; k++) poly[k] = ClipLoad(src, src->indices[i + k]);
        for (u32 s = 0; s < numSurfaces && !outside; s++)
        {
            u32 numIn = 0u;
            for (u32 k = 0; k < 3u; k++) numIn += VertexDistance(&surfaces[s], src, src->indices[i + k]) >= 0.0f ? 1u : 0u;
            inside  = inside && numIn == 3u;
            outside = numIn == 0u;
        }
        if (outside) continue;

        if (inside)
        {
            u32 out[3];
            for (u32 k = 0; k < 3u; k++)
            {
                u32 v = src->indices[i + k];
                if (remap[v] == ~0u) remap[v] = ClipStore(dst, &poly[k]);
                out[k] = remap[v];
            }
            ClipPush(dst, out[0], out[1], out[2]);
            continue;
        }

        for (u32 s = 0; s < numSurfaces && n >= 3u; s++)
        {
            ClipVertex next[TREE_CLIP_MAX_POLY];
            float3 crossing[2];
            u32 m = 0u, numCrossing = 0u;
            for (u32 k = 0; k < n; k++)
            {
                const ClipVertex* a = &poly[k];
                const ClipVertex* b = &poly[(k + 1u) % n];
                f32 da = ClipDistance(&surfaces[s], a->p), db = ClipDistance(&surfaces[s], b->p);
                if (da >= 0.0f && m < TREE_CLIP_MAX_POLY) next[m++] = *a;
                if ((da >= 0.0f) == (db >= 0.0f) || m >= TREE_CLIP_MAX_POLY) continue;
                next[m] = ClipLerp(a, b, da / (da - db));
                if (numCrossing < 2u) crossing[numCrossing++] = next[m].p;
                m++;
            }
            if (s == 0u && segments && numCrossing == 2u && *numSegments < TREE_CUT_MAX_SEGMENTS)
                segments[(*numSegments)++] = (CutSegment){ crossing[0], crossing[1] };
            MemCopy(poly, next, sizeof(ClipVertex) * m);
            n = m;
        }
        if (n < 3u) continue;

        u32 first = ClipStore(dst, &poly[0]);
        u32 previous = ClipStore(dst, &poly[1]);
        for (u32 k = 2u; k < n; k++)
        {
            u32 next = ClipStore(dst, &poly[k]);
            ClipPush(dst, first, previous, next);
            previous = next;
        }
    }
}

// end grain of a cut, a fan around the axis over the segments that belong to the trunk. every fan triangle is split
// into rings so the bumps of the surface show inside the cap. the uvs map the outline onto the ring texture, a disc of
// radius 0.5
static void BuildCap(TreePart* cap, const CutSegment* segments, u32 numSegments, const ClipSurface* surface, f32 normalY)
{
    // the flare bulges the trunk well past its radius, only far away crossings (roots, branches) are skipped
    f32 limit = surface->radius * 4.0f + 0.05f;
    float3 normal = { 0.0f, normalY, 0.0f };
    float3 tangent = { 1.0f, 0.0f, 0.0f };
    float3 center = { surface->axis.x, surface->baseY, surface->axis.z }; // the wave is flat at the axis

    f32 outline = 0.0f;
    for (u32 s = 0; s < numSegments; s++)
    {
        f32 dx = segments[s].a.x - center.x, dz = segments[s].a.z - center.z;
        f32 d2 = dx * dx + dz * dz;
        if (d2 < limit * limit) outline = Maxf32(outline, Sqrtf(d2));
    }
    f32 uvScale = 0.5f / Maxf32(outline, 1.0e-4f);
    const float3 n[3] = { normal, normal, normal };
    const float3 t[3] = { tangent, tangent, tangent };

    for (u32 s = 0; s < numSegments; s++)
    {
        f32 dx = segments[s].a.x - center.x, dz = segments[s].a.z - center.z;
        if (dx * dx + dz * dz >= limit * limit) continue;

        // ring points between the center and the two ends of the segment, the outer ones are the segment itself
        float3 ring[TREE_CAP_RINGS + 1u][2];
        for (u32 r = 0; r <= TREE_CAP_RINGS; r++)
        {
            f32 f = (f32)r / (f32)TREE_CAP_RINGS;
            for (u32 e = 0; e < 2u; e++)
            {
                float3 end = e ? segments[s].b : segments[s].a;
                float3 p = F3Lerp(center, end, f);
                if (r > 0u && r < TREE_CAP_RINGS) p.y = SurfaceY(surface, p.x, p.z);
                ring[r][e] = p;
            }
        }
        for (u32 r = 0; r < TREE_CAP_RINGS; r++)
        {
            float3 quad[4] = { ring[r][0], ring[r][1], ring[r + 1u][1], ring[r + 1u][0] };
            float2 uv[4];
            for (u32 k = 0; k < 4u; k++)
                uv[k] = (float2){ 0.5f + (quad[k].x - center.x) * uvScale, 0.5f + (quad[k].z - center.z) * uvScale };
            const float3 p0[3] = { quad[0], quad[2], quad[3] };
            const float2 u0[3] = { uv[0], uv[2], uv[3] };
            AppendTriangle(cap, p0, n, u0, t, normal);
            if (r == 0u) continue; // the innermost ring is a triangle
            const float3 p1[3] = { quad[0], quad[1], quad[2] };
            const float2 u1[3] = { uv[0], uv[1], uv[2] };
            AppendTriangle(cap, p1, n, u1, t, normal);
        }
    }
}

// trunk axis point and radius at a height
static void TrunkAt(const TreeBranch* trunk, f32 y, float3* axis, f32* radius)
{
    u32 last = trunk->numPoints - 1u;
    *axis   = trunk->points[last];
    *radius = trunk->radii[last];
    for (u32 i = 0; i < last; i++)
    {
        f32 y0 = trunk->points[i].y, y1 = trunk->points[i + 1u].y;
        if (y < y0 || y > y1 || y1 - y0 < 1.0e-5f) continue;
        f32 s = (y - y0) / (y1 - y0);
        *axis   = F3Lerp(trunk->points[i], trunk->points[i + 1u], s);
        *radius = Lerpf32(trunk->radii[i], trunk->radii[i + 1u], s);
        return;
    }
}

// distance from the axis to the bark around the trunk at a height, where the lod 0 triangles cross it
static void MeasureBark(const TreePart* bark, f32 y, float3 axis, f32 radius, f32* sectors)
{
    f32 limit = radius * 4.0f + 0.05f;
    for (u32 s = 0; s < TREE_CUT_SECTORS; s++) sectors[s] = 0.0f;
    for (u32 i = 0; i + 2u < bark->lodIndices[0]; i += 3u)
    {
        for (u32 e = 0; e < 3u; e++)
        {
            float3 p = bark->positions[bark->indices[i + e]];
            float3 q = bark->positions[bark->indices[i + (e + 1u) % 3u]];
            f32 dp = p.y - y, dq = q.y - y;
            if (dp * dq >= 0.0f) continue;
            float3 x = F3Lerp(p, q, dp / (dp - dq));
            f32 dx = x.x - axis.x, dz = x.z - axis.z;
            f32 distance = Sqrtf(dx * dx + dz * dz);
            if (distance > limit) continue;
            u32 s = (u32)((ATan2(dz, dx) + MATH_PI) * (1.0f / (2.0f * MATH_PI)) * (f32)TREE_CUT_SECTORS) % TREE_CUT_SECTORS;
            sectors[s] = Maxf32(sectors[s], distance);
        }
    }
    for (u32 s = 0; s < TREE_CUT_SECTORS; s++)
        if (sectors[s] <= 0.0f) sectors[s] = radius; // directions nothing crossed
}

static f32 BarkDistance(const f32* sectors, f32 angle)
{
    f32 u = (angle + MATH_PI) * (1.0f / (2.0f * MATH_PI)) * (f32)TREE_CUT_SECTORS - 0.5f;
    f32 fl = Floorf32(u);
    u32 s0 = (u32)((s32)fl + (s32)TREE_CUT_SECTORS) % TREE_CUT_SECTORS;
    return Lerpf32(sectors[s0], sectors[(s0 + 1u) % TREE_CUT_SECTORS], u - fl);
}

// the flat side of a wedge piece, in the vertical plane at angle from the axis to the bark, between the band edges.
// split along the radius so its edges follow the bumps of the band edges. facing is +1 towards larger angles
static void AppendPieceSide(TreePart* part, const ClipSurface* low, const ClipSurface* high, f32 angle, f32 distance, f32 facing)
{
    float3 dir = { Cos(angle), 0.0f, Sin(angle) };
    float3 normal = F3MulF((float3){ -dir.z, 0.0f, dir.x }, facing);
    const float3 n[3] = { normal, normal, normal };
    const float3 t[3] = { dir, dir, dir };
    f32 reach = distance * 0.99f; // a hair inside the bark

    for (u32 i = 0; i < TREE_SIDE_STEPS; i++)
    {
        float3 column[2][2]; // [inner, outer][bottom, top]
        f32 u[2];
        for (u32 k = 0; k < 2u; k++)
        {
            u[k] = (f32)(i + k) / (f32)TREE_SIDE_STEPS;
            float3 p = F3Add((float3){ low->axis.x, 0.0f, low->axis.z }, F3MulF(dir, reach * u[k]));
            column[k][0] = (float3){ p.x, SurfaceY(low, p.x, p.z), p.z };
            column[k][1] = (float3){ p.x, SurfaceY(high, p.x, p.z), p.z };
        }
        const float3 p0[3] = { column[0][0], column[1][0], column[1][1] };
        const float2 u0[3] = { { u[0], 0.0f }, { u[1], 0.0f }, { u[1], 1.0f } };
        AppendTriangle(part, p0, n, u0, t, normal);
        const float3 p1[3] = { column[0][0], column[1][1], column[0][1] };
        const float2 u1[3] = { { u[0], 0.0f }, { u[1], 1.0f }, { u[0], 1.0f } };
        AppendTriangle(part, p1, n, u1, t, normal);
    }
}

// unit cylinder along y, the sides are bark and the ends show the rings. the ends are bumpy like the cut of the tree,
// a log is not sawn. the caps are split into rings so the bumps show inside them too
static void BuildLog(TreePart* bark, TreePart* caps, u32 seed)
{
    ClipSurface ends[2] = {
        { .baseY = -0.5f, .roughness = TREE_LOG_ROUGHNESS, .frequency = 1.0f / TREE_LOG_BUMP_SIZE, .radius = 1.0f,
          .seed = seed, .horizontal = true },
        { .baseY =  0.5f, .roughness = TREE_LOG_ROUGHNESS, .frequency = 1.0f / TREE_LOG_BUMP_SIZE, .radius = 1.0f,
          .seed = seed + 1u, .horizontal = true }
    };
    const float3 tangent = { 1.0f, 0.0f, 0.0f };
    const float3 tc[3] = { tangent, tangent, tangent };

    for (u32 j = 0; j < TREE_LOG_SIDES; j++)
    {
        f32 a[2] = { MATH_PI * 2.0f * (f32)j / (f32)TREE_LOG_SIDES, MATH_PI * 2.0f * (f32)(j + 1u) / (f32)TREE_LOG_SIDES };
        float3 normal[2], tan[2], rim[2][2]; // [side][bottom, top]
        f32 u[2] = { (1.0f - (f32)j / (f32)TREE_LOG_SIDES) * 2.0f, (1.0f - (f32)(j + 1u) / (f32)TREE_LOG_SIDES) * 2.0f };
        for (u32 k = 0; k < 2u; k++)
        {
            normal[k] = (float3){ Cos(a[k]), 0.0f, Sin(a[k]) };
            tan[k]    = (float3){ -normal[k].z, 0.0f, normal[k].x };
            for (u32 e = 0; e < 2u; e++)
                rim[k][e] = (float3){ normal[k].x, SurfaceY(&ends[e], normal[k].x, normal[k].z), normal[k].z };
        }
        float3 facing = F3Add(normal[0], normal[1]);
        const float3 pa[3] = { rim[0][0], rim[0][1], rim[1][0] };
        const float3 na[3] = { normal[0], normal[0], normal[1] };
        const float3 ta[3] = { tan[0], tan[0], tan[1] };
        const float2 ua[3] = { { u[0], 1.2f }, { u[0], 0.0f }, { u[1], 1.2f } };
        AppendTriangle(bark, pa, na, ua, ta, facing);
        const float3 pb[3] = { rim[1][0], rim[0][1], rim[1][1] };
        const float3 nb[3] = { normal[1], normal[0], normal[1] };
        const float3 tb[3] = { tan[1], tan[0], tan[1] };
        const float2 ub[3] = { { u[1], 1.2f }, { u[0], 0.0f }, { u[1], 0.0f } };
        AppendTriangle(bark, pb, nb, ub, tb, facing);

        for (u32 e = 0; e < 2u; e++)
        {
            float3 up = { 0.0f, e ? 1.0f : -1.0f, 0.0f };
            const float3 nc[3] = { up, up, up };
            // ring points from the center out, the outer ones are the rim of the bark
            float3 ring[TREE_CAP_RINGS + 1u][2];
            for (u32 r = 0; r <= TREE_CAP_RINGS; r++)
            {
                f32 f = (f32)r / (f32)TREE_CAP_RINGS;
                for (u32 k = 0; k < 2u; k++)
                {
                    f32 x = normal[k].x * f, z = normal[k].z * f;
                    ring[r][k] = r == TREE_CAP_RINGS ? rim[k][e] : (float3){ x, SurfaceY(&ends[e], x, z), z };
                }
            }
            for (u32 r = 0; r < TREE_CAP_RINGS; r++)
            {
                float3 quad[4] = { ring[r][0], ring[r][1], ring[r + 1u][1], ring[r + 1u][0] };
                float2 uv[4];
                for (u32 k = 0; k < 4u; k++) uv[k] = (float2){ 0.5f + 0.5f * quad[k].x, 0.5f + 0.5f * quad[k].z };
                const float3 p0[3] = { quad[0], quad[2], quad[3] };
                const float2 u0[3] = { uv[0], uv[2], uv[3] };
                AppendTriangle(caps, p0, nc, u0, tc, up);
                if (r == 0u) continue; // the innermost ring is a triangle
                const float3 p1[3] = { quad[0], quad[1], quad[2] };
                const float2 u1[3] = { uv[0], uv[1], uv[2] };
                AppendTriangle(caps, p1, nc, u1, tc, up);
            }
        }
    }
}

// the pieces share one lod over and over, they are always close to the player
static void FinishSingleLod(TreePart* part)
{
    if (part->numIndices == 0u) AppendDegenerate(part);
    u32 count = Minu32(part->numIndices, part->maxIndices / MESH_LOD_COUNT);
    count -= count % 3u;
    for (u32 lod = 1; lod < MESH_LOD_COUNT; lod++)
        MemCopy(part->indices + count * lod, part->indices, sizeof(u32) * count);
    part->numIndices = count * MESH_LOD_COUNT;
    for (u32 lod = 0; lod < MESH_LOD_COUNT; lod++) part->lodIndices[lod] = count;
}

static SceneBundle* BuildPartsBundle(TreePart* parts, const TreeMaterialKind* kinds, u32 numParts,
                                     const TreeDesc* desc, f32 scale, const char* name)
{
    float3 mn, mx;
    PartBounds(parts, numParts, &mn, &mx);

    ShareBounds(parts, numParts, mn, mx);
    u32 numVertex[TREE_CUT_PARTS], numIndex[TREE_CUT_PARTS];
    for (u32 i = 0; i < numParts; i++)
    {
        if (kinds[i] != TreeMaterial_Leaf) FinishSingleLod(&parts[i]);
        numVertex[i] = parts[i].numVertices;
        numIndex[i]  = parts[i].numIndices;
    }
    MeshBuilder builders[TREE_CUT_PARTS];
    MeshBuilder_CreateParts(builders, numParts, numVertex, numIndex, name);
    SceneBundle* bundle = builders[0].bundle;

    // parts of one kind share a material
    u32 materials[TreeMaterial_Count] = { ~0u, ~0u, ~0u, ~0u };
    for (u32 i = 0; i < numParts; i++)
    {
        CopyPart(&builders[i], &parts[i], scale);
        u32* material = &materials[kinds[i]];
        if (*material == ~0u)
        {
            switch (kinds[i])
            {
                case TreeMaterial_Bark: *material = AddBarkMaterial(bundle, desc); break;
                case TreeMaterial_Wood: *material = AddRingsMaterial(bundle); break;
                case TreeMaterial_Pale: *material = AddFlatMaterial(bundle, treeWoodColor); break;
                default:                *material = AddLeafMaterial(bundle, desc); break;
            }
        }
        SceneBundle_SetPrimitiveMaterial(bundle, 0u, i, *material);
    }
    return bundle;
}

static void ResetPart(TreePart* part)
{
    part->numVertices = 0u;
    part->numIndices  = 0u;
    MemSet(part->lodIndices, 0, sizeof(part->lodIndices));
}

bool GenerateTreeCut(const TreeDesc* desc, const char* name, TreeCutBundles* out)
{
    *out = (TreeCutBundles){ 0 };
    if (!desc->createTrunk) { AX_WARN("tree has no trunk to cut: %s", name); return false; }

    ArenaMark arenaMark = ArenaSave(TreeArena());
    TreeSkeleton skeleton = { 0 };
    skeleton.branches = (TreeBranch*)TreeAlloc(sizeof(TreeBranch) * TREE_MAX_BRANCHES);
    GrowSkeleton(&skeleton, desc);
    if (skeleton.numTrunks == 0u)
    {
        AX_WARN("tree has no trunk skeleton: %s", name);
        ArenaRestore(TreeArena(), arenaMark);
        return false;
    }

    // band of pieces around the cut height, in mesh units
    const TreeBranch* trunk = &skeleton.branches[0];
    f32 scale = desc->scale;
    f32 topY  = trunk->points[trunk->numPoints - 1u].y;
    f32 midY  = Minf32(TREE_CUT_HEIGHT / scale, topY * 0.4f);
    f32 lowY  = midY - TREE_CUT_BAND * 0.5f / scale;
    f32 highY = midY + TREE_CUT_BAND * 0.5f / scale;
    float3 axis, highAxis;
    f32 radius, highRadius;
    TrunkAt(trunk, midY, &axis, &radius);
    TrunkAt(trunk, highY, &highAxis, &highRadius);

    TreePart bark, leaves;
    AllocPart(&bark, false);
    BuildBark(&bark, &skeleton, desc);
    AllocPart(&leaves, true);
    BuildLeaves(&leaves, &skeleton, desc);

    f32 sectors[TREE_CUT_SECTORS];
    MeasureBark(&bark, midY, axis, radius, sectors);

    ClipSurface below = { .axis = axis, .baseY = lowY, .roughness = TREE_CUT_ROUGHNESS / scale, .frequency = scale / TREE_CUT_BUMP_SIZE,
                          .radius = radius, .seed = desc->seed, .sign = -1.0f, .horizontal = true };
    ClipSurface above = below;
    above.baseY = highY;
    above.seed  = desc->seed + 1u;
    above.sign  = 1.0f;
    // the bumpy surfaces are the expensive part of every clip, the bark vertices are measured once
    below.vertexY = SurfaceAtVertices(&below, &bark);
    above.vertexY = SurfaceAtVertices(&above, &bark);

    TreePart parts[TREE_CUT_PARTS];
    TreeMaterialKind kinds[TREE_CUT_PARTS];
    u32 numParts = 0u;
    u32* remap = (u32*)TreeAlloc(sizeof(u32) * bark.numVertices);
    CutSegment* segments = (CutSegment*)TreeAlloc(sizeof(CutSegment) * TREE_CUT_MAX_SEGMENTS);
    u32 numSegments = 0u;

    // stump, its top follows the lower band edge
    AllocPart(&parts[numParts], false);
    kinds[numParts] = TreeMaterial_Bark;
    ClipPart(&bark, &parts[numParts++], &below, 1u, remap, segments, &numSegments);
    AllocPartSized(&parts[numParts], false, TREE_SMALL_VERTICES, TREE_SMALL_INDICES);
    kinds[numParts] = TreeMaterial_Wood;
    BuildCap(&parts[numParts++], segments, numSegments, &below, 1.0f);

    // wedge pieces of the band, each one between two vertical planes through the axis
    f32 step = 2.0f * MATH_PI / (f32)TREE_CUT_PIECES;
    for (u32 k = 0; k < TREE_CUT_PIECES; k++)
    {
        f32 a0 = -MATH_PI + (f32)k * step, a1 = a0 + step;
        ClipSurface surfaces[TREE_MAX_CLIP_SURFACES] = { below, above, below, below };
        surfaces[0].sign = 1.0f;   // above the lower edge
        surfaces[1].sign = -1.0f;  // below the upper edge
        surfaces[2] = (ClipSurface){ .axis = axis, .normal = { -Sin(a0), 0.0f, Cos(a0) }, .sign = 1.0f };
        surfaces[3] = (ClipSurface){ .axis = axis, .normal = { -Sin(a1), 0.0f, Cos(a1) }, .sign = -1.0f };

        AllocPartSized(&parts[numParts], false, TREE_PIECE_VERTICES, TREE_PIECE_INDICES);
        kinds[numParts] = TreeMaterial_Bark;
        ClipPart(&bark, &parts[numParts++], surfaces, TREE_MAX_CLIP_SURFACES, remap, NULL, NULL);

        AllocPartSized(&parts[numParts], false, TREE_SMALL_VERTICES, TREE_SMALL_INDICES);
        kinds[numParts] = TreeMaterial_Pale;
        AppendPieceSide(&parts[numParts], &below, &above, a0, BarkDistance(sectors, a0), -1.0f);
        AppendPieceSide(&parts[numParts], &below, &above, a1, BarkDistance(sectors, a1), 1.0f);
        numParts++;
    }

    // the rest of the tree, its bottom follows the upper band edge
    u32 firstUpper = numParts;
    numSegments = 0u;
    AllocPart(&parts[numParts], false);
    kinds[numParts] = TreeMaterial_Bark;
    ClipPart(&bark, &parts[numParts++], &above, 1u, remap, segments, &numSegments);
    AllocPartSized(&parts[numParts], false, TREE_SMALL_VERTICES, TREE_SMALL_INDICES);
    kinds[numParts] = TreeMaterial_Wood;
    ClipSurface upperCap = above;
    upperCap.axis = highAxis;
    BuildCap(&parts[numParts++], segments, numSegments, &upperCap, -1.0f);
    if (leaves.numVertices > 0u)
    {
        parts[numParts] = leaves;
        kinds[numParts++] = TreeMaterial_Leaf;
    }

    f32 topOfTree = highY;
    for (u32 i = firstUpper; i < numParts; i++)
        for (u32 v = 0; v < parts[i].numVertices; v++) topOfTree = Maxf32(topOfTree, parts[i].positions[v].y);

    char partName[64];
    SDL_snprintf(partName, sizeof(partName), "%sCut", name);
    out->tree = BuildPartsBundle(parts, kinds, numParts, desc, scale, partName);

    // the small parts were copied into the bundle, reuse two for the log
    TreePart logParts[2] = { parts[1], parts[3] };
    ResetPart(&logParts[0]);
    ResetPart(&logParts[1]);
    BuildLog(&logParts[0], &logParts[1], desc->seed + 2u);
    static const TreeMaterialKind logKinds[2] = { TreeMaterial_Bark, TreeMaterial_Wood };
    SDL_snprintf(partName, sizeof(partName), "%sLog", name);
    out->log = BuildPartsBundle(logParts, logKinds, 2u, desc, 1.0f, partName);

    out->info = (TreeCutInfo){
        .bandLow       = lowY * scale,
        .bandHigh      = highY * scale,
        .axis          = F3MulF((float3){ axis.x, midY, axis.z }, scale),
        .pivot         = F3MulF((float3){ highAxis.x, highY, highAxis.z }, scale),
        .radius        = radius * scale,
        .topRadius     = trunk->radii[trunk->numPoints - 1u] * scale,
        .trunkLength   = (topY - highY) * scale,
        .upperHeight   = (topOfTree - highY) * scale,
        .numStumpParts = 2u,
        .numPieceParts = 2u,
        .numUpperParts = numParts - firstUpper
    };
    ArenaRestore(TreeArena(), arenaMark);
    return out->tree && out->log;
}

void FreeTreeCut(TreeCutBundles* cut)
{
    FreeRuntimeBundle(cut->tree);
    FreeRuntimeBundle(cut->log);
    *cut = (TreeCutBundles){ 0 };
}

