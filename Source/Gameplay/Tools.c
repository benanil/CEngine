
#include "Tools.h"
#include "Placeables.h"

#include <SDL3/SDL_log.h>

#include "Include/Platform.h"
#include "Include/Editor.h"
#include "Include/UIRenderer.h"

static const char* socketNames[NumTools] = { NULL, "Socket_Axe", "Socket_Pickaxe", "Socket_Shovel", "Socket_Torch" };

// manual attach: rotation from euler degrees, offset along the rotated tool axes, both into socket form
static void ManualSocket(const Tool* tool, v128f* socketPos, v128f* socketRot)
{
    *socketRot = QFromEulerVec3(F3MulF(tool->euler, MATH_DegToRad));
    *socketPos = QMulVec3V(tool->offset, *socketRot);
}

void Tools_Init(Tool tools[NumTools - 1])
{
    // where a tool sits in the hand comes from the character's Socket_<Tool> nodes (Tools_LoadSockets),
    // the offset, euler and scale below are only used for a character without them
    for (u32 i = 0; i < NumTools - 1; i++)
    {
        tools[i].socketPos = VecZero();
        tools[i].socketRot = QIdentity();
        tools[i].hasSocket = false;
        tools[i].id        = INVALID_ENTITY;
        tools[i].numEntity = 0;
    }

    Tool* axe = &tools[ToolAxe - 1];
    axe->manualScale = 0.0035f;
    axe->offset      = VecSetR(-0.05, 0.4f, -0.176f, 0.0f);
    axe->euler       = (float3){-142.0f , 91.0f , 140.0f };
    axe->tip         = (float3){ 0.0f, 207.0f, -95.0f }; // blade edge
    axe->tipRadius   = 0.15f;
    axe->hitDelay    = 0.30f;

    Tool* pickAxe = &tools[ToolPickaxe - 1];
    pickAxe->manualScale = 0.6f;
    pickAxe->offset      = VecSetR(-0.15f, 0.4f, 0.05f, 0.0f);
    pickAxe->euler       = (float3){ 0.0f, 0.0f, -90.0f };
    pickAxe->tip         = (float3){ -0.82f, 0.73f, 0.0f }; // one point of the head
    pickAxe->tipRadius   = 0.15f;
    pickAxe->hitDelay    = 0.30f;

    Tool* shovel = &tools[ToolShovel - 1];
    shovel->manualScale = 1.5f;
    shovel->offset      = VecSetR(0.1f, -1.0f, -0.1f, 0.0f);
    shovel->euler       = (float3){ 10.0f, -0.0f, 90.0f };
    shovel->tip         = (float3){ 0.0f, -0.55f, 0.05f }; // blade
    shovel->tipRadius   = 0.2f;
    shovel->hitDelay    = 0.30f;

    // held like the shovel: the mesh runs along y with the flame end on -y
    Tool* torch = &tools[ToolTorch - 1];
    torch->manualScale = TORCH_SCALE;
    torch->offset      = VecSetR(0.1f, -0.4f, 0.1f, 0.0f);
    torch->euler       = (float3){ 10.0f, 0.0f, 90.0f };
    torch->tip         = (float3){ 0.0f, -TORCH_FLAME_Y, 0.0f }; // the burning end
    torch->tipRadius   = 0.08f;
    torch->hitDelay    = 0.30f;

    for (u32 i = 0; i < NumTools - 1; i++)
        tools[i].scale = tools[i].manualScale;
}

void Tools_LoadSockets(Tool tools[NumTools - 1], const SceneBundle* character, f32 characterScale)
{
    f32 importScale = character->scale > 0.0f ? character->scale : 1.0f;
    // the hand joint matrix carries the character's spawn scale, the socket has to grow with it
    f32 socketScale = characterScale > 0.0f ? characterScale : 1.0f;
    for (u32 t = ToolAxe; t < NumTools; t++)
    {
        Tool* tool = tools + t - 1;
        s32 nodeIdx = FindANodeFromName(character, socketNames[t]);
        tool->hasSocket = nodeIdx >= 0;
        if (!tool->hasSocket)
        {
            AX_LOG("character has no %s node, using the manual tool offset", socketNames[t]);
            tool->scale = tool->manualScale;
            continue;
        }
        const ANode* node = &character->nodes[nodeIdx];
        tool->socketPos = VecMulf(VecSetR(node->translation[0], node->translation[1], node->translation[2], 0.0f), socketScale);
        tool->socketRot = QNorm(VecLoad(node->rotation));
        tool->scale     = node->scale[0] / importScale * socketScale;
    }
}

u16 Tools_GetAnim(ToolID tool, const cAnim* anim)
{
    switch (tool)
    {
        case ToolAxe:     return anim->cut;
        case ToolPickaxe: return anim->carve;
        case ToolShovel:  return anim->dig;
        default: return anim->fall;
    }
}

bool Tools_Hold(const Tool* tool, RenderSet* surfaceSet, mat4x4 hand, v128f characterPos, bool touching, float3* outTip)
{
    Entity* entity = RenderSet_GetEntity(surfaceSet, tool->id);
    if (!entity) return false;

    SparseData* sparse = surfaceSet->sparseData + EntityGetSparseID(entity);
    v128f socketPos = tool->socketPos, socketRot = tool->socketRot;
    if (!tool->hasSocket) ManualSocket(tool, &socketPos, &socketRot);

    // translation along the hand joint axes, rotation applied in hand joint space
    v128f position = VecAdd(M44ExtractPositionV(hand), characterPos);
    position = VecAdd(position, VecMulf(hand.r[0], VecGetX(socketPos)));
    position = VecAdd(position, VecMulf(hand.r[1], VecGetY(socketPos)));
    position = VecAdd(position, VecMulf(hand.r[2], VecGetZ(socketPos)));
    v128f rotation = QMul(socketRot, M44ExtractRotation(hand));
    mat4x4 toolAxes = M44FromQuaternionV(rotation);

    float3 tip = F3Add(Vec3Get(position), QMulVec3(F3MulF(tool->tip, tool->scale), rotation));
    *outTip = tip;

    if (false)
    {
        GizmoSetLineWidth(0.006f);
        u32 tipColor = touching ? 0xFF00FF00u : 0xFF0000FFu; // green touching, red not
        v128f tipV = VecSetR(tip.x, tip.y, tip.z, 0.0f);
        for (u32 axis = 0; axis < 3; axis++)
            GizmoRing(tipV, toolAxes.r[axis], tool->tipRadius, tipColor);
    }

    for (u32 i = 0; i < tool->numEntity; i++)
    {
        Entity* obj = &surfaceSet->entities[sparse[i].id];
        EntitySetPositionV(obj, position);
        EntitySetRotation(obj, rotation);
        EntitySetScaleV(obj, VecSet1(tool->scale));
    }
    return true;
}

void Tools_SetHidden(const Tool* tool, RenderSet* surfaceSet, bool hidden)
{
    Entity* entity = RenderSet_GetEntity(surfaceSet, tool->id);
    if (!entity) return;

    SparseData* sparse = surfaceSet->sparseData + EntityGetSparseID(entity);
    for (u32 i = 0; i < tool->numEntity; i++)
    {
        Entity* obj = &surfaceSet->entities[sparse[i].id];
        u32 flags = EntityGetFlags(obj);
        flags = hidden ? (flags | EntityFlags_Hidden) : (flags & ~(u32)EntityFlags_Hidden);
        EntitySetFlags(obj, (EntityFlags)flags);
    }
}

void Tools_EditUI(Tool* tool)
{
    if (tool->hasSocket) // authored as Socket_<Tool> in Biker.blend, this only nudges it at runtime
        UIEditFloatN("socket pos", (f32*)&tool->socketPos, 3, -1.5f, 1.5f, 3);
    else
    {
        UIEditFloatN("tool offset", (f32*)&tool->offset, 3, -1.5f, 1.5f, 3);
        UIEditFloatN("tool euler", (f32*)&tool->euler, 3, -180.0f, 180.0f, 3);
    }
    UIEditFloat("tool scale", &tool->scale, -1.0f, 10.0f, 0.01f, 3);
    f32 tipRange = 3.0f / Maxf32(tool->scale, 0.001f); // 3 meters in mesh units
    UIEditFloatN("tool tip", (f32*)&tool->tip, 3, -tipRange, tipRange, 3);
    UIEditFloat("tip radius", &tool->tipRadius, 0.01f, 1.0f, 0.01f, 2);
    UIEditFloat("hit delay", &tool->hitDelay, 0.0f, 0.95f, 0.01f, 2);
}
