// transform gizmo for the picked objects. all primitives of a spawned node share one
// sparse id (a skinned spawn shares one for the whole character), so a gizmo target is
// "every entity with that sparse id": the object and its parts move as one. multiple
// targets (ctrl click) manipulate together around the merged aabb center.
//
// keys: 1 translate, 2 rotate, 3 scale, g local/global axes, ctrl+f focus the camera,
// escape deselects. rotation uses a linear tangent drag (reference: unity runtime
// transform gizmo), handles render as camera facing quads so the lines have thickness
#include "Include/UIWindow.h"
#include "EditorInternal.h"
#include "Include/Scene.h"
#include "Include/Camera.h"
#include "Include/Rendering.h"
#include "Include/Platform.h"
#include "Include/Slug.h"
#include "Math/Quaternion.h"
#include "Math/Bitpack.h"
#include "Math/Color.h"
#include <SDL3/SDL_timer.h>

#define GIZMO_HOT_COLOR    0xFF00FFFFu
#define GIZMO_CENTER_COLOR 0xFFCCCCCCu
#define GIZMO_MAX_TARGETS 2048
#define GIZMO_MAX_MEMBERS 2048

typedef enum GizmoMode_
{
    GizmoMode_Translate,
    GizmoMode_Rotate,
    GizmoMode_Scale
} GizmoMode;

typedef enum GizmoAxis_ {
    GizmoAxis_None    = -1,
    GizmoAxis_X       = 0,
    GizmoAxis_Y       = 1,
    GizmoAxis_Z       = 2,
    GizmoAxis_Uniform = 3,
    GizmoAxis_PlaneX  = 4, // plane normal x, drags on yz
    GizmoAxis_PlaneY  = 5,
    GizmoAxis_PlaneZ  = 6
} GizmoAxis;

// one entity of the manipulated objects, captured fresh every idle frame and frozen
// during a drag
typedef struct GizmoMember_
{
    u32 skinned;
    u32 groupIdx;
    EntityID entityID;
    v128f startPos;
    v128f startRot;
    v128f startScale01;  // stored 0..1 form
    v128f localCenter; // group aabb center in entity local space
    v128f startCenter; // world aabb center
} GizmoMember;

typedef struct GizmoState_
{
    GizmoMode mode;
    bool localSpace;      // g toggles, translate/rotate axes follow the picked rotation
    s32  hotAxis;
    bool dragging;
    f32  dragStart;       // delta to apply: axis offset, accumulated angle or scale factor
    f32  dragReference;   // axis param / mouse y at the drag start
    v128f startPivot;
    v128f startPlaneHit; // plane translate start, also the previous drag-plane hit for rotation
    v128f planeDelta;
    v128f rotateTangent; // ring tangent at the grab point, world space
} GizmoState;

static GizmoState gizmo = { .hotAxis = GizmoAxis_None };
static GizmoMember gizmoMembers[GIZMO_MAX_MEMBERS];
static u32 gizmoNumMembers;
static f32 gizmoFocusRadius; // rough world radius of the selection, for camera focus
static EntityID gizmoTargets[GIZMO_MAX_TARGETS];
static u32 gizmoNumTargets;

// a bare scene owned position (light, reflection probe) instead of entities: translate, and scale
// when it has box half extents. a handle resolved through EditorPointTargetResolve every frame, so
// deleting it or an element before it never retargets the gizmo
static struct
{
    u32 kind;  // EditorPointKind
    u32 handle;
    f32 startPos[3];
    f32 startExtents[3];
} gizmoPoint;

static const u32 kGizmoAxisColors[3] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u }; // r g b

/*//////////////////////////////////////////////////////////////////////////*/
/*                                Targets                                   */
/*//////////////////////////////////////////////////////////////////////////*/

void EditorGizmoClear(void)
{
    gizmoNumTargets = 0;
    gizmoPoint.kind = EditorPoint_None;
    gizmo.dragging = false;
    gizmo.hotAxis = GizmoAxis_None;
    RendererSetGizmoLines(NULL, 0);
    RendererClearOutlineTarget();
}

static void RecAddEntity(EntityID id, const RenderSet* set, const Scene* scene)
{
    gizmoTargets[gizmoNumTargets++] = id;
    u32 sparseId = EntityIDSparse(id);
    const SparseData* sparse = set->sparseData + sparseId;
    for (s32 c = 0; c < sparse->subNodeCount; c++)
    {
        s32 child = sparseId + set->subNodes[sparse->subNodeOffset + c];
        RecAddEntity(EntityIDFromSparseData(scene, &set->sparseData[child]), set, scene);
    }
}

void EditorGizmoSetPointTarget(u32 kind, u32 handle)
{
    gizmo.dragging = false;
    gizmo.hotAxis = GizmoAxis_None;
    gizmoNumTargets = 0;
    RendererClearOutlineTarget();
    gizmoPoint.kind = kind;
    gizmoPoint.handle = handle;
}

bool EditorGizmoPointTarget(u32* kind, u32* handle)
{
    if (gizmoPoint.kind == EditorPoint_None) return false;
    *kind = gizmoPoint.kind;
    *handle = gizmoPoint.handle;
    return true;
}

void EditorGizmoSetTarget(EntityID id)
{
    gizmo.dragging = false;
    gizmo.hotAxis = GizmoAxis_None;
    gizmoNumTargets = 0;
    gizmoPoint.kind = EditorPoint_None;
    Scene* scene = GetActiveScene();
    RecAddEntity(id, Scene_GetEntityRenderSet(scene, id), scene);
}

// ctrl click: toggles the object in the selection
void EditorGizmoAddTarget(EntityID id)
{
    Scene* scene = GetActiveScene();
    if (!scene) return;

    for (u32 i = 0; i < gizmoNumTargets; i++)
    {
        if (gizmoTargets[i] == id)
        {
            gizmoTargets[i] = gizmoTargets[--gizmoNumTargets]; // toggle off
            return;
        }
    }
    gizmoPoint.kind = EditorPoint_None;
    if (gizmoNumTargets < GIZMO_MAX_TARGETS)
        gizmoTargets[gizmoNumTargets++] = id;
}

bool EditorGizmoDuplicateSelected(void)
{
    Scene* scene = GetActiveScene();
    if (!scene || gizmoNumTargets == 0u) return false;

    static EntityID newTargets[GIZMO_MAX_TARGETS];
    u32 numNewTargets = 0u;

    for (u32 t = 0u; t < gizmoNumTargets && numNewTargets < GIZMO_MAX_TARGETS; t++)
    {
        Entity* target = Scene_GetEntity(scene, gizmoTargets[t]);
        if (!target) { AX_LOG("cannot duplicate entity!"); continue; }

        v128f pos = VecAdd(target->position, VecSetR(1.0f, 0.0f, 0.0f, 0.0f));
        RenderSet* set = Scene_GetEntityRenderSet(scene, gizmoTargets[t]);

        SparseData* sparse;
        if (GetKeyDown(SDLK_LSHIFT)) {
            BundleHandle bundle = Scene_BundleFromRenderIdx(scene, set->skinned ? RenderKind_Skinned : RenderKind_Surface,
                                                            EntityGetBundleId(set, target));
            sparse = Scene_Spawn(scene, bundle, pos, EntityGetRotation(target), 
                                 EntityGetScaleV(target), (EntityFlags)(EntityGetFlags(target) & ~EntityFlags_Transient)).sparse;
        }
        else {
            sparse = RenderSet_DuplicateEntity(set, target, pos);
        }
        if (!sparse) { AX_WARN("duplicate failed, entity set is full"); break; }
        newTargets[numNewTargets++] = EntityIDFromSparseData(scene, sparse);
    }

    if (numNewTargets == 0u) return false;
    MemCopy(gizmoTargets, newTargets, numNewTargets * sizeof(EntityID));
    gizmoNumTargets = numNewTargets;
    gizmo.hotAxis = GizmoAxis_None;
    scene->renderDataDirty = 1;
    return true;
}

bool EditorGizmoDeleteSelected(void)
{
    Scene* scene = GetActiveScene();
    if (!scene || gizmoNumTargets == 0u) return false;

    // the parents, read before the removal resets the records
    static u32 parents[GIZMO_MAX_TARGETS];
    for (u32 t = 0u; t < gizmoNumTargets; t++)
    {
        RenderSet* set = Scene_GetEntityRenderSet(scene, gizmoTargets[t]);
        u32 sparseId = EntityIDSparse(gizmoTargets[t]);
        u32 up = set->sparseData[sparseId].parent;
        parents[t] = up ? sparseId - up : INVALID_ENTITY;
        RenderSet_RemoveEntityStaged(set, sparseId);
    }

    // empty nodes that lost their last child go too, they would stay in the hierarchy with nothing to show
    for (u32 t = 0u; t < gizmoNumTargets; t++)
    {
        RenderSet* set = Scene_GetEntityRenderSet(scene, gizmoTargets[t]);
        u32 sparseId = parents[t];
        while (sparseId != INVALID_ENTITY)
        {
            const SparseData* node = &set->sparseData[sparseId];
            if (node->id == INVALID_ENTITY || node->subNodeCount) break;
            if (!(EntityGetFlags(&set->entities[node->id]) & EntityFlags_NoMesh)) break;
            u32 up = node->parent;
            RenderSet_RemoveEntityStaged(set, sparseId);
            sparseId = up ? sparseId - up : INVALID_ENTITY;
        }
    }

    RenderSet_CompactEntities(&scene->surfaceSet);
    RenderSet_CompactEntities(&scene->skinnedSet);

    gizmoNumTargets = 0u;
    gizmo.dragging = false;
    gizmo.hotAxis = GizmoAxis_None;
    scene->renderDataDirty = 1;
    RendererSetGizmoLines(NULL, 0);
    RendererClearOutlineTarget();
    return true;
}

// gathers every entity of every target and the merged center of their aabb centers.
// out: number of members, 0 when nothing resolves anymore
static u32 GizmoCollectMembers(Scene* scene, v128f* outCenter)
{
    gizmoNumMembers = 0;
    gizmoFocusRadius = 0.0f;
    v128f bmin = VecSet1(1.0e30f);
    v128f bmax = VecSet1(-1.0e30f);

    for (u32 t = 0; t < gizmoNumTargets; t++)
    {
        EntityID target = gizmoTargets[t];
        const RenderSet* set = EntityIDIsSkinned(target) ? &scene->skinnedSet : &scene->surfaceSet;
        const Entity* entity = Scene_GetEntity(scene, target);
        
        if (entity == NULL) continue; // likely deleted
        const PrimitiveGroup* group = &set->primitiveGroups[EntityGetPrimitiveID(entity)];
        v128f mn = group->aabbMin;
        v128f mx = group->aabbMax;
        v128f localCenter = VecMulf(VecAdd(mn, mx), 0.5f);
        v128f localExtent = VecMulf(VecSub(mx, mn), 0.5f);
        
        GizmoMember* member = &gizmoMembers[gizmoNumMembers++];
        member->skinned = EntityIDIsSkinned(target);
        member->groupIdx = EntityGetPrimitiveID(entity);
        member->entityID = target;
        member->startPos = EntityGetPosV(entity);
        member->startRot = EntityGetRotation(entity);
        member->startScale01 = UnpackUnorm16x4(entity->scale);
        member->localCenter = localCenter;
        
        v128f worldScale = VecMulf(member->startScale01, 10.0f);
        v128f rotation = member->startRot;
        v128f center = VecAdd(QMulVec3V(VecMul(localCenter, worldScale), rotation), EntityGetPosV(entity));
        member->startCenter = center;
        bmin = VecMin(bmin, center);
        bmax = VecMax(bmax, center);
        
        v128f worldExtent = VecMul(localExtent, worldScale);
        gizmoFocusRadius = Maxf32(gizmoFocusRadius, Sqrtf(Vec3DotfV(worldExtent, worldExtent)));
    }
    if (gizmoNumMembers == 0) return 0;

    v128f spread = VecMulf(VecSub(bmax, bmin), 0.5f);
    gizmoFocusRadius += Sqrtf(Vec3DotfV(spread, spread));
    *outCenter = VecMulf(VecAdd(bmin, bmax), 0.5f);
    return gizmoNumMembers;
}


static v128f GizmoGetMembersCenter(Scene* scene)
{
    v128f bmin = VecSet1(1.0e30f), bmax = VecSet1(-1.0e30f);
    for (u32 t = 0; t < gizmoNumTargets; t++)
    {
        const RenderSet* set = Scene_GetEntityRenderSet(scene, gizmoTargets[t]);
        const Entity* entity = Scene_GetEntity(scene, gizmoTargets[t]);
        if (entity == NULL) continue; // likely deleted
        const PrimitiveGroup* group = &set->primitiveGroups[EntityGetPrimitiveID(entity)];
        v128f localCenter = VecMulf(VecAdd(group->aabbMin, group->aabbMax), 0.5f);
        v128f center = VecAdd(QMulVec3V(VecMul(localCenter, EntityGetScaleV(entity)), EntityGetRotation(entity)), EntityGetPosV(entity));
        bmin = VecMin(bmin, center), bmax = VecMax(bmax, center);
    }
    return VecMulf(VecAdd(bmin, bmax), 0.5f);
}
/*//////////////////////////////////////////////////////////////////////////*/
/*                              Intersection                                */
/*//////////////////////////////////////////////////////////////////////////*/

// closest parameter on the axis line to the ray, both directions unit length
static f32 GizmoAxisParam(v128f rayOrigin, v128f rayDir, v128f axisOrigin, v128f axisDir)
{
    v128f w0 = VecSub(rayOrigin, axisOrigin);
    f32 b = Vec3DotfV(rayDir, axisDir);
    f32 d = Vec3DotfV(rayDir, w0);
    f32 e = Vec3DotfV(axisDir, w0);
    f32 denom = 1.0f - b * b;
    if (denom < 1.0e-6f) return e;
    return (e - b * d) / denom;
}

// distance between the ray and the closest point of the axis segment [0, length]
static f32 GizmoAxisDistance(v128f rayOrigin, v128f rayDir, v128f axisOrigin, v128f axisDir, f32 length, f32* outParam)
{
    f32 t = Clampf32(GizmoAxisParam(rayOrigin, rayDir, axisOrigin, axisDir), 0.0f, length);
    v128f axisPoint = VecAdd(axisOrigin, VecMulf(axisDir, t));
    f32 s = Maxf32(Vec3DotfV(VecSub(axisPoint, rayOrigin), rayDir), 0.0f);
    v128f rayPoint = VecAdd(rayOrigin, VecMulf(rayDir, s));
    v128f delta = VecSub(axisPoint, rayPoint);
    *outParam = t;
    return Sqrtf(Vec3DotfV(delta, delta));
}

// stable perpendicular basis of a rotation ring
static void GizmoRingBasis(v128f axis, v128f* u, v128f* v)
{
    v128f up = Absf32(VecGetY(axis)) > 0.9f ? VecSetR(1.0f, 0.0f, 0.0f, 0.0f) : VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
    *u = Vec3NormV(Vec3Cross(axis, up));
    *v = Vec3NormV(Vec3Cross(axis, *u));
}

// ray vs the ring plane. out: angle of the hit around the axis and distance to the ring
static bool GizmoRingHit(v128f rayOrigin, v128f rayDir, v128f center, v128f axis, f32 radius, f32* outAngle, f32* outRingDist)
{
    v128f hitPoint;
    if (!RayPlaneHit(rayOrigin, rayDir, center, axis, &hitPoint)) return false;
    v128f rel = VecSub(hitPoint, center);
    v128f u, v;
    GizmoRingBasis(axis, &u, &v);
    *outAngle = ATan2(Vec3DotfV(rel, v), Vec3DotfV(rel, u));
    *outRingDist = Absf32(Sqrtf(Vec3DotfV(rel, rel)) - radius);
    return true;
}

/*//////////////////////////////////////////////////////////////////////////*/
/*                                Drawing                                   */
/*//////////////////////////////////////////////////////////////////////////*/

static LineVertex gizmoVerts[MAX_GIZMO_VERTICES];
static OutlineTarget gizmoOutlines[GIZMO_MAX_MEMBERS];
static u32 gizmoNumVerts;
static v128f gizmoCamPos;
static f32 gizmoLineWidth;

static void GizmoVertex(v128f p, u32 color)
{
    gizmoVerts[gizmoNumVerts++] = (LineVertex){ VecGetX(p), VecGetY(p), VecGetZ(p), color };
}

void GizmoSetLineWidth(f32 width)
{
    gizmoLineWidth = width;
}

void GizmoQuad(v128f a, v128f b, v128f c, v128f d, u32 color)
{
    if (gizmoNumVerts + 6u > MAX_GIZMO_VERTICES) return;
    GizmoVertex(a, color); GizmoVertex(b, color); GizmoVertex(c, color);
    GizmoVertex(a, color); GizmoVertex(c, color); GizmoVertex(d, color);
}

// camera facing thick line, two triangles
void GizmoLine(v128f a, v128f b, u32 color)
{
    v128f dir = VecSub(b, a);
    f32 len = Sqrtf(Vec3DotfV(dir, dir));
    if (len < 1.0e-6f) return;
    dir = VecMulf(dir, 1.0f / len);

    v128f view = VecSub(VecMulf(VecAdd(a, b), 0.5f), gizmoCamPos);
    v128f side = Vec3Cross(dir, view);
    f32 sideLen = Sqrtf(Vec3DotfV(side, side));
    if (sideLen < 1.0e-6f) return;
    side = VecMulf(side, gizmoLineWidth * 0.5f / sideLen);

    GizmoQuad(VecAdd(a, side), VecAdd(b, side), VecSub(b, side), VecSub(a, side), color);
}

void GizmoArrow(v128f center, v128f axisDir, f32 size, u32 color)
{
    v128f tip = VecAdd(center, VecMulf(axisDir, size));
    GizmoLine(center, tip, color);

    v128f u, v;
    GizmoRingBasis(axisDir, &u, &v);
    v128f back = VecSub(tip, VecMulf(axisDir, size * 0.15f));
    GizmoLine(tip, VecAdd(back, VecMulf(u, size * 0.06f)), color);
    GizmoLine(tip, VecSub(back, VecMulf(u, size * 0.06f)), color);
    GizmoLine(tip, VecAdd(back, VecMulf(v, size * 0.06f)), color);
    GizmoLine(tip, VecSub(back, VecMulf(v, size * 0.06f)), color);
}

// filled quad between [start, end] on the two axes spanning the plane
void GizmoPlane(v128f center, v128f spanA, v128f spanB, f32 start, f32 end, u32 color)
{
    v128f a = VecAdd(center, VecAdd(VecMulf(spanA, start), VecMulf(spanB, start)));
    v128f b = VecAdd(center, VecAdd(VecMulf(spanA, end),   VecMulf(spanB, start)));
    v128f c = VecAdd(center, VecAdd(VecMulf(spanA, end),   VecMulf(spanB, end)));
    v128f d = VecAdd(center, VecAdd(VecMulf(spanA, start), VecMulf(spanB, end)));
    GizmoQuad(a, b, c, d, color);
}

void GizmoDrawScaleHandle(v128f center, v128f axisDir, f32 size, u32 color)
{
    v128f tip = VecAdd(center, VecMulf(axisDir, size));
    GizmoLine(center, tip, color);

    v128f u, v;
    GizmoRingBasis(axisDir, &u, &v);
    f32 s = size * 0.06f;
    GizmoQuad(VecAdd(tip, VecAdd(VecMulf(u,  s), VecMulf(v,  s))),
              VecAdd(tip, VecAdd(VecMulf(u,  s), VecMulf(v, -s))),
              VecAdd(tip, VecAdd(VecMulf(u, -s), VecMulf(v, -s))),
              VecAdd(tip, VecAdd(VecMulf(u, -s), VecMulf(v,  s))), color);
}

void GizmoRing(v128f center, v128f axis, f32 radius, u32 color)
{
    enum { Segments = 32 };
    v128f u, v;
    GizmoRingBasis(axis, &u, &v);
    v128f prev = VecAdd(center, VecMulf(u, radius));
    for (int i = 1; i <= Segments; i++)
    {
        f32 angle = (f32)i * (MATH_TwoPI / (f32)Segments);
        v128f point = VecAdd(center, VecAdd(VecMulf(u, Cos(angle) * radius), VecMulf(v, Sin(angle) * radius)));
        GizmoLine(prev, point, color);
        prev = point;
    }
}


// two great circles: the horizontal one shows the radius on the ground plane, the vertical one faces the
// camera so the outline reads as a sphere from any view direction
void GizmoSphere(v128f center, f32 radius, u32 color)
{
    if (radius <= 0.0f) return;
    v128f up = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
    GizmoRing(center, up, radius, color);
    v128f toCamera = VecSub(F3toV128(g_Camera.position), center);
    VecSetY(toCamera, 0.0f); // horizontal, keeps the second ring vertical
    VecSetW(toCamera, 0.0f);
    if (VecLenf(toCamera) < 1e-4f) toCamera = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
    GizmoRing(center, VecNorm(toCamera), radius, color);
}

void GizmoCapsule(v128f a, v128f b, f32 radius, u32 color)
{
    if (radius <= 0.0f) return;

    enum { RingSegments = 8, CapSegments = 4 };

    v128f axis = VecSub(b, a);
    f32 length = Sqrtf(Vec3DotfV(axis, axis));

    // Degenerate capsule: draw a sphere.
    if (length < 1.0e-6f)
    {
        v128f x = VecSetR(1.0f, 0.0f, 0.0f, 0.0f);
        v128f y = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
        v128f z = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
        GizmoRing(a, x, radius, color);
        GizmoRing(a, y, radius, color);
        GizmoRing(a, z, radius, color);
        return;
    }

    axis = VecMulf(axis, 1.0f / length);

    v128f u, v;
    GizmoRingBasis(axis, &u, &v);

    // Draw cylinder boundary rings.
    GizmoRing(a, axis, radius, color);
    GizmoRing(b, axis, radius, color);

    for (int i = 0; i < RingSegments; ++i)
    {
        f32 angle = (f32)i * (MATH_TwoPI / (f32)RingSegments);
        f32 cs = Cos(angle);
        f32 sn = Sin(angle);

        v128f radial = VecAdd(VecMulf(u, cs), VecMulf(v, sn));
        v128f p1 = VecAdd(a, VecMulf(radial, radius));
        v128f p2 = VecAdd(b, VecMulf(radial, radius));

        // Cylinder side.
        GizmoLine(p1, p2, color);

        // Bottom hemisphere.
        v128f prev = p1;
        for (int j = 1; j <= CapSegments; ++j)
        {
            f32 t = (f32)j * (MATH_PI * 0.5f / (f32)CapSegments);

            v128f point = VecAdd(a, VecSub(
                VecMulf(radial, radius * Cos(t)),
                VecMulf(axis, radius * Sin(t))
            ));

            GizmoLine(prev, point, color);
            prev = point;
        }

        // Top hemisphere.
        prev = p2;
        for (int j = 1; j <= CapSegments; ++j)
        {
            f32 t = (f32)j * (MATH_PI * 0.5f / (f32)CapSegments);

            v128f point = VecAdd(b, VecAdd(
                VecMulf(radial, radius * Cos(t)),
                VecMulf(axis, radius * Sin(t))
            ));

            GizmoLine(prev, point, color);
            prev = point;
        }
    }
}

void GizmoCapsuleAt(v128f position, f32 height, f32 radius, u32 color)
{
    if (height <= 0.0f || radius <= 0.0f) return;
    radius = Minf32(radius, height * 0.5f);
    v128f up = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
    v128f a = VecAdd(position, VecMulf(up, radius));
    v128f b = VecAdd(position, VecMulf(up, height - radius));
    GizmoCapsule(a, b, radius, color);
}

void GizmoAABB(v128f worldMin, v128f worldMax, u32 color)
{
    if (gizmoNumVerts + (24 * 3) > MAX_GIZMO_VERTICES)
        return;
    v128f p000 = VecSetR(VecGetX(worldMin), VecGetY(worldMin), VecGetZ(worldMin), 0.0f);
    v128f p100 = VecSetR(VecGetX(worldMax), VecGetY(worldMin), VecGetZ(worldMin), 0.0f);
    v128f p010 = VecSetR(VecGetX(worldMin), VecGetY(worldMax), VecGetZ(worldMin), 0.0f);
    v128f p110 = VecSetR(VecGetX(worldMax), VecGetY(worldMax), VecGetZ(worldMin), 0.0f);

    v128f p001 = VecSetR(VecGetX(worldMin), VecGetY(worldMin), VecGetZ(worldMax), 0.0f);
    v128f p101 = VecSetR(VecGetX(worldMax), VecGetY(worldMin), VecGetZ(worldMax), 0.0f);
    v128f p011 = VecSetR(VecGetX(worldMin), VecGetY(worldMax), VecGetZ(worldMax), 0.0f);
    v128f p111 = VecSetR(VecGetX(worldMax), VecGetY(worldMax), VecGetZ(worldMax), 0.0f);

    GizmoLine(p000, p100, color);
    GizmoLine(p100, p110, color);
    GizmoLine(p110, p010, color);
    GizmoLine(p010, p000, color);
                          
    GizmoLine(p001, p101, color);
    GizmoLine(p101, p111, color);
    GizmoLine(p111, p011, color);
    GizmoLine(p011, p001, color);
                          
    GizmoLine(p000, p001, color);
    GizmoLine(p100, p101, color);
    GizmoLine(p110, p111, color);
    GizmoLine(p010, p011, color);
}

void GizmoCube(v128f position, v128f halfExtend, u32 color)
{
    GizmoAABB(VecSub(position, halfExtend), VecAdd(position, halfExtend), color);
}
/*//////////////////////////////////////////////////////////////////////////*/
/*                                 Update                                   */
/*//////////////////////////////////////////////////////////////////////////*/

// handle directions: world axes, or the picked object's local axes when local space is
// on. scale is always local, entity scale is stored per local axis
static void GizmoHandleAxes(v128f rotation, v128f axes[3])
{
    axes[0] = VecSetR(1.0f, 0.0f, 0.0f, 0.0f);
    axes[1] = VecSetR(0.0f, 1.0f, 0.0f, 0.0f);
    axes[2] = VecSetR(0.0f, 0.0f, 1.0f, 0.0f);
    if (gizmo.localSpace || gizmo.mode == GizmoMode_Scale)
        for (int i = 0; i < 3; i++)
            axes[i] = Vec3NormV(QMulVec3V(axes[i], rotation));
}

// applies the current drag delta to every member around the shared pivot. each member
// keeps its own aabb center pinned to its transformed location
void EditorWarnMaxScale(void)
{
    static u64 nextLog;
    UIStatusMessage("Max supported object scale is 10, value clamped", 3.0f);
    u64 now = SDL_GetTicks();
    if (now < nextLog) return;
    nextLog = now + 3000u;
    AX_WARN("object scale clamped to the max supported value: %.1f", ENTITY_MAX_SCALE);
}

static void GizmoApplyMembers(Scene* scene, const v128f axes[3], f32 mouseY)
{
    v128f pivot = gizmo.startPivot;

    for (u32 m = 0; m < gizmoNumMembers; m++)
    {
        GizmoMember* member = &gizmoMembers[m];
        RenderSet* set = member->skinned ? &scene->skinnedSet : &scene->surfaceSet;
        const PrimitiveGroup* group = &set->primitiveGroups[member->groupIdx];
        Entity* entity = Scene_GetEntity(scene, member->entityID); // &set->entities[group->entityOffset + member->entityIdx];

        v128f startPos    = member->startPos;
        v128f startRot    = member->startRot;
        v128f startCenter = member->startCenter;
        v128f localCenter = member->localCenter;

        if (gizmo.mode == GizmoMode_Translate)
        {
            v128f delta = gizmo.hotAxis >= GizmoAxis_PlaneX
                ? gizmo.planeDelta
                : VecMulf(axes[gizmo.hotAxis], gizmo.dragStart);
            EntitySetPositionV(entity, VecAdd(startPos, delta));
        }
        else if (gizmo.mode == GizmoMode_Rotate)
        {
            v128f deltaQ = QFromAxisAngleV(axes[gizmo.hotAxis], gizmo.dragStart);
            v128f newQ = VecNorm(QMul(startRot, deltaQ)); // extra world rotation
            EntitySetRotation(entity, newQ);

            // the member's center orbits the shared pivot, then its own center pins
            // to that location: T = C' - R' * (localCenter * worldScale)
            v128f newPivot = gizmo.localSpace ? startCenter : pivot;
            v128f newCenter = VecAdd(QMulVec3V(VecSub(startCenter, newPivot), deltaQ), newPivot);
            v128f worldScale = VecMulf(member->startScale01, 10.0f);
            EntitySetPositionV(entity, VecSub(newCenter, QMulVec3V(VecMul(localCenter, worldScale), newQ)));
        }
        else // scale
        {
            f32 factor;
            if (gizmo.hotAxis == GizmoAxis_Uniform)
                factor = 1.0f + (gizmo.dragReference - mouseY) * 0.005f;
            else
                factor = gizmo.dragStart;
            factor = Clampf32(factor, 0.02f, 100.0f);

            v128f scaleFactor = gizmo.hotAxis == GizmoAxis_Uniform
                ? VecSet1(factor)
                : VecSetR(gizmo.hotAxis == 0 ? factor : 1.0f,
                          gizmo.hotAxis == 1 ? factor : 1.0f,
                          gizmo.hotAxis == 2 ? factor : 1.0f,
                          0.0f);
            v128f wanted = VecMul(member->startScale01, scaleFactor);
            if (Maxf32(VecGetX(wanted), Maxf32(VecGetY(wanted), VecGetZ(wanted))) > 1.001f) EditorWarnMaxScale();
            v128f scale = VecClamp(wanted, VecSet1(0.0001f), VecSet1(1.0f));
            VecSetW(scale, 0.0f);
            EntitySetScaleV(entity, VecMulf(scale, ENTITY_MAX_SCALE));

            // the member center moves with the scale: radially for uniform, along the
            // handle's world direction for a single axis
            v128f rel = VecSub(startCenter, pivot);
            if (gizmo.hotAxis == GizmoAxis_Uniform)
                rel = VecMulf(rel, factor);
            else
            {
                f32 along = Vec3DotfV(rel, axes[gizmo.hotAxis]);
                rel = VecAdd(rel, VecMulf(axes[gizmo.hotAxis], along * (factor - 1.0f)));
            }
            v128f newCenter = VecAdd(pivot, rel);
            v128f worldScale = VecMulf(scale, 10.0f);
            EntitySetPositionV(entity, VecSub(newCenter, QMulVec3V(VecMul(localCenter, worldScale), startRot)));
        }

        if (!member->skinned)
            Entity_SyncPhysicsBody(scene, entity);
    }
}

// translate moves the point, scale (box owners only) multiplies the half extents
static void GizmoApplyPoint(const v128f axes[3], f32 mouseY)
{
    f32* position;
    f32* extents;
    if (!EditorPointTargetResolve(gizmoPoint.kind, gizmoPoint.handle, &position, &extents)) return;
    if (gizmo.mode == GizmoMode_Translate)
    {
        v128f delta = gizmo.hotAxis >= GizmoAxis_PlaneX ? gizmo.planeDelta : VecMulf(axes[gizmo.hotAxis], gizmo.dragStart);
        position[0] = gizmoPoint.startPos[0] + VecGetX(delta);
        position[1] = gizmoPoint.startPos[1] + VecGetY(delta);
        position[2] = gizmoPoint.startPos[2] + VecGetZ(delta);
        return;
    }
    if (!extents) return;
    f32 factor = gizmo.hotAxis == GizmoAxis_Uniform ? 1.0f + (gizmo.dragReference - mouseY) * 0.005f : gizmo.dragStart;
    factor = Clampf32(factor, 0.02f, 100.0f);
    for (u32 i = 0; i < 3u; i++)
    {
        bool scaled = gizmo.hotAxis == GizmoAxis_Uniform || gizmo.hotAxis == (s32)i;
        extents[i] = Maxf32(gizmoPoint.startExtents[i] * (scaled ? factor : 1.0f), 0.05f);
    }
}

// point target: center and the drag snapshot, false when the owner is gone
static bool GizmoCollectPoint(v128f* outCenter)
{
    f32* position;
    f32* extents;
    if (!EditorPointTargetResolve(gizmoPoint.kind, gizmoPoint.handle, &position, &extents)) return false;
    // a point has no rotation, and only a box can scale
    if (gizmo.mode == GizmoMode_Rotate || (gizmo.mode == GizmoMode_Scale && !extents)) gizmo.mode = GizmoMode_Translate;
    for (u32 i = 0; i < 3u; i++)
    {
        gizmoPoint.startPos[i] = position[i];
        gizmoPoint.startExtents[i] = extents ? extents[i] : 1.0f;
    }
    gizmoNumMembers = 0;
    gizmoFocusRadius = extents ? Sqrtf(extents[0] * extents[0] + extents[1] * extents[1] + extents[2] * extents[2]) : 1.0f;
    *outCenter = VecSetR(position[0], position[1], position[2], 0.0f);
    return true;
}

void EditorGizmoSubmitLines(void)
{
    RendererSetGizmoLines(gizmoVerts, gizmoNumVerts);
}

// out: true while the gizmo owns the mouse, the caller skips picking then
bool EditorGizmoUpdate(Camera* camera)
{
    Scene* scene = GetActiveScene();
    gizmoNumVerts = 0;
    gizmoLineWidth = 0.1f;
    bool point = gizmoPoint.kind != EditorPoint_None;
    if ((gizmoNumTargets == 0 && !point) || !scene)
        return false;

    if (GetKeyPressed(27) && !gizmo.dragging) // escape deselects
    {
        EditorGizmoClear();
        return false;
    }
    static float transientTime = 0.0f;
    static char transientText[128] = { 0 };

    if (GetKeyPressed('1')) gizmo.mode = GizmoMode_Translate;
    if (GetKeyPressed('2')) gizmo.mode = GizmoMode_Rotate;
    if (GetKeyPressed('3')) gizmo.mode = GizmoMode_Scale;
    if (GetKeyPressed('g'))
    {
        gizmo.localSpace = !gizmo.localSpace;
        transientTime = 1.0f;
        const char* space = gizmo.localSpace ? "local\0" : "global\0";
        AX_LOG("gizmo space: %s", space);
        MemCopy(transientText, space, StringLength(space)+1);
    }

    if (transientTime > 0.0f)
    {
        transientTime -= GetDeltaTime() * 0.5f;
        f32 w = UIScreenW(), h = UIScreenH();
        s32 textLen = StringLength(transientText);
        float2 txtSz = SlugCalcTextSizeN(NULL, transientText, textLen, 32.0f);
        u32 color = MultiplyU32Colors(gizmo.localSpace ? UCOLOR_LIME : UCOLOR_BLUE,
                                      MakeRGBAGrayScale(transientTime * transientTime * 255));
        SlugAppendText2DN(NULL, transientText, textLen, (float2){ (w * 0.5f) - (txtSz.x * 0.5f), h * 0.8f }, 32.0f, color);
    }

    // while idle re-collect the members and the merged center every frame, a drag works
    // on the captured snapshot and keeps the pivot fixed
    v128f center;
    if (!gizmo.dragging)
    {
        if (point ? !GizmoCollectPoint(&center) : !GizmoCollectMembers(scene, &center))
        {
            EditorGizmoClear();
            return false;
        }
        gizmo.startPivot = center;
    }
    else
        center = gizmo.startPivot;

    // every member outlines, the whole selection highlights
    {
        for (u32 m = 0; m < gizmoNumMembers; m++)
            gizmoOutlines[m] = (OutlineTarget){ gizmoMembers[m].skinned, gizmoMembers[m].groupIdx, gizmoMembers[m].entityID };
        RendererSetOutlineTargets(gizmoOutlines, gizmoNumMembers);
    }

    // ctrl+f focuses the camera on the selection
    if (GetKeyDown(SDLK_LCTRL) && GetKeyPressed('f'))
    {
        f32 focusDistance = Maxf32(gizmoFocusRadius * 2.5f, 1.0f);
        camera->position.x = VecGetX(center) - camera->front.x * focusDistance;
        camera->position.y = VecGetY(center) - camera->front.y * focusDistance;
        camera->position.z = VecGetZ(center) - camera->front.z * focusDistance;
        Camera_RecalculateView(camera);
    }

    v128f pickedRotation = point ? QIdentity() : gizmoMembers[0].startRot;
    v128f camPos = VecLoad(&camera->position.x);
    v128f toCenter = VecSub(center, camPos);
    f32 size = Maxf32(Vec3LenfV(toCenter) * 0.2, 0.05f);

    v128f axes[3];
    GizmoHandleAxes(pickedRotation, axes);

    float2 sceneMouse = EditorSceneMouse();
    f32 mx = sceneMouse.x, my = sceneMouse.y;
    RayV ray = ScreenPointToRay(camera, sceneMouse);

    bool consumed = false;
    if (gizmo.dragging)
    {
        if (!GetMouseDown(MouseButton_Left))
        {
            gizmo.dragging = false;
        }
        else
        {
            v128f startPivot = gizmo.startPivot;
            bool apply = false;

            if (gizmo.hotAxis >= GizmoAxis_PlaneX) // plane translate, free in two axes
            {
                v128f normal = axes[gizmo.hotAxis - GizmoAxis_PlaneX];
                v128f hitPoint;
                if (RayPlaneHit(ray.origin, ray.dir, startPivot, normal, &hitPoint))
                {
                    gizmo.planeDelta = VecSub(hitPoint, gizmo.startPlaneHit);
                    apply = true;
                }
            }
            else if (gizmo.mode == GizmoMode_Translate || (gizmo.mode == GizmoMode_Scale && gizmo.hotAxis != GizmoAxis_Uniform))
            {
                f32 t = GizmoAxisParam(ray.origin, ray.dir, startPivot, axes[gizmo.hotAxis]);
                if (gizmo.mode == GizmoMode_Translate)
                    gizmo.dragStart = t - gizmo.dragReference;
                else
                    gizmo.dragStart = Clampf32(1.0f + (t - gizmo.dragReference) / Maxf32(size * 0.5f, 1.0e-4f), 0.02f, 100.0f);
                apply = true;
            }
            else if (gizmo.mode == GizmoMode_Rotate)
            {
                // linear rotation drag: the mouse hit on a camera facing plane (never
                // edge on) moves along the ring tangent of the grab point, each frame
                // adds a small increment to the accumulated angle
                v128f planeNormal = Vec3NormV(VecSub(camPos, startPivot));
                v128f hitPoint;
                if (RayPlaneHit(ray.origin, ray.dir, startPivot, planeNormal, &hitPoint))
                {
                    v128f hitDelta = VecSub(hitPoint, gizmo.startPlaneHit);
                    gizmo.startPlaneHit = hitPoint;
                    f32 along = Vec3DotfV(hitDelta, gizmo.rotateTangent);
                    gizmo.dragStart += along / Maxf32(size, 1.0e-4f) * 2.5f;
                    apply = true;
                }
            }
            else // uniform scale, vertical mouse delta
                apply = true;

            if (apply)
            {
                if (point) GizmoApplyPoint(axes, my);
                else       GizmoApplyMembers(scene, axes, my);
            }
            consumed = true;
        }
    }
    else
    {
        // hover test, nearest handle wins. axis handles win over the uniform center
        gizmo.hotAxis = GizmoAxis_None;
        f32 best = size * 0.1f; // pick threshold
        f32 bestRef = 0.0f;
        v128f planeHit = VecZero();

        for (int i = 0; i < 3; i++)
        {
            if (gizmo.mode == GizmoMode_Rotate)
            {
                f32 angle, ringDist;
                if (GizmoRingHit(ray.origin, ray.dir, center, axes[i], size, &angle, &ringDist) && ringDist < best)
                {
                    best = ringDist;
                    bestRef = angle;
                    gizmo.hotAxis = i;
                }
            }
            else
            {
                f32 t, dist;
                dist = GizmoAxisDistance(ray.origin, ray.dir, center, axes[i], size, &t);
                if (dist < best)
                {
                    best = dist;
                    bestRef = t;
                    gizmo.hotAxis = i;
                }
            }
        }

        if (gizmo.mode == GizmoMode_Translate && gizmo.hotAxis == GizmoAxis_None)
        {
            // plane handles between 30% and 60% of the gizmo size on both spanning axes
            for (int i = 0; i < 3; i++)
            {
                v128f hitPoint;
                if (!RayPlaneHit(ray.origin, ray.dir, center, axes[i], &hitPoint)) continue;
                v128f rel = VecSub(hitPoint, center);
                f32 a = Vec3DotfV(rel, axes[(i + 1) % 3]);
                f32 b = Vec3DotfV(rel, axes[(i + 2) % 3]);
                if (a >= size * 0.3f && a <= size * 0.6f && b >= size * 0.3f && b <= size * 0.6f)
                {
                    gizmo.hotAxis = GizmoAxis_PlaneX + i;
                    planeHit = hitPoint;
                    break;
                }
            }
        }

        if (gizmo.mode == GizmoMode_Scale && gizmo.hotAxis == GizmoAxis_None)
        {
            // center handle: distance of the ray to the gizmo center
            v128f toC = VecSub(center, ray.origin);
            v128f closest = VecAdd(ray.origin, VecMulf(ray.dir, Maxf32(Vec3DotfV(toC, ray.dir), 0.0f)));
            v128f d = VecSub(center, closest);
            if (Sqrtf(Vec3DotfV(d, d)) < size * 0.15f)
                gizmo.hotAxis = GizmoAxis_Uniform;
        }

        if (gizmo.hotAxis != GizmoAxis_None && GetMousePressed(MouseButton_Left) && EditorSceneInteractAllowed())
        {
            // members and pivot were captured by the collect above this frame
            gizmo.dragging = true;
            gizmo.startPlaneHit = planeHit;
            gizmo.dragReference = gizmo.hotAxis == GizmoAxis_Uniform ? my : bestRef;
            gizmo.dragStart = 0.0f;

            if (gizmo.mode == GizmoMode_Rotate)
            {
                // ring tangent at the grab point drives the linear rotation drag
                v128f u, v;
                GizmoRingBasis(axes[gizmo.hotAxis], &u, &v);
                v128f grabDir = VecAdd(VecMulf(u, Cos(bestRef)), VecMulf(v, Sin(bestRef)));
                gizmo.rotateTangent = Vec3Cross(axes[gizmo.hotAxis], grabDir);

                v128f planeNormal = Vec3NormV(VecSub(camPos, center));
                v128f hitPoint = center;
                RayPlaneHit(ray.origin, ray.dir, center, planeNormal, &hitPoint);
                gizmo.startPlaneHit = hitPoint;
            }
            consumed = true;
        }
    }

    // draw, the active or hovered handle highlights
    gizmoCamPos = camPos;
    gizmoLineWidth = size * 0.02f;
    v128f gizmoCenter = center;
    if (point)
    {
        f32* position;
        f32* extents;
        if (EditorPointTargetResolve(gizmoPoint.kind, gizmoPoint.handle, &position, &extents))
        {
            gizmoCenter = VecSetR(position[0], position[1], position[2], 0.0f);
            if (extents) GizmoCube(gizmoCenter, VecSetR(extents[0], extents[1], extents[2], 0.0f), GIZMO_CENTER_COLOR);
        }
    }
    else gizmoCenter = GizmoGetMembersCenter(scene);
    for (int i = 0; i < 3; i++)
    {
        u32 color = gizmo.hotAxis == i ? GIZMO_HOT_COLOR : kGizmoAxisColors[i];
        if (gizmo.mode == GizmoMode_Translate)   GizmoArrow(gizmoCenter, axes[i], size, color);
        else if (gizmo.mode == GizmoMode_Rotate) GizmoRing(gizmoCenter, axes[i], size, color);
        else                                     GizmoDrawScaleHandle(gizmoCenter, axes[i], size, color);
    }
    if (gizmo.mode == GizmoMode_Translate)
    {
        for (int i = 0; i < 3; i++)
        {
            u32 color = gizmo.hotAxis == GizmoAxis_PlaneX + i ? GIZMO_HOT_COLOR : kGizmoAxisColors[i];
            GizmoPlane(gizmoCenter, axes[(i + 1) % 3], axes[(i + 2) % 3], size * 0.3f, size * 0.6f, color);
        }
    }
    if (gizmo.mode == GizmoMode_Scale)
    {
        v128f camForward = Vec3NormV(VecSub(gizmoCenter, camPos));
        GizmoRing(gizmoCenter, camForward, size * 0.15f,
                      gizmo.hotAxis == GizmoAxis_Uniform ? GIZMO_HOT_COLOR : GIZMO_CENTER_COLOR);
    }
    return consumed;
}

