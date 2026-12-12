#ifndef DRAW_INSTANCE_HLSL
#define DRAW_INSTANCE_HLSL

// Which entity and mesh a vertex of the GPU driven mesh draws belongs to (CullDrawArgsCompute.hlsl writes the args).
// Every backend: firstInstance is the draw's first sparse index slot, so SV_InstanceID (Vulkan InstanceIndex, Metal
// instance_id, WGSL instance_index all include firstInstance) is the slot times the instance multiplier.
// Desktop: DrawIndex gives the primitive group and lod. It is uniform over the draw, so the group load does not wait
// on the entity load. WebGPU has no DrawIndex: the group comes from the entity, the lod from the slot.
#include "CommonStructs.hlsl"
#include "Entity.hlsl"

#ifdef IS_WEB
    #define DRAW_INDEX_PARAM
    #define DRAW_ID(webFallback) (webFallback)
#else
    // append to the vertex entry parameters right after SV_InstanceID
    #define DRAW_INDEX_PARAM , [[vk::builtin("DrawIndex")]] uint drawID : DRAWINDEX
    #define DRAW_ID(webFallback) drawID
#endif

struct DrawInstance
{
    uint           denseIdx;
    Entity         entity;
    uint           primitiveIdx;
    uint           lod;
    PrimitiveGroup group;
};

// slot = SV_InstanceID / instance multiplier (6 for point shadow faces), lodStride = the render set's max entities
// (MAX_ENTITY, MAX_ANIM_INSTANCES for skinned), drawId = DRAW_ID(0u)
DrawInstance ResolveDrawInstance(StructuredBuffer<uint> sparseIndices, StructuredBuffer<Entity> entities,
                                 StructuredBuffer<PrimitiveGroup> groups, uint slot, uint lodStride, uint drawId)
{
    DrawInstance draw;
    draw.denseIdx = sparseIndices[slot];
    draw.entity   = entities[draw.denseIdx];
#ifdef IS_WEB
    draw.primitiveIdx = EntityGetPrimitiveID(draw.entity);
    draw.lod          = slot / lodStride;
#else
    draw.primitiveIdx = drawId / MESH_LOD_COUNT;
    draw.lod          = drawId - draw.primitiveIdx * MESH_LOD_COUNT;
#endif
    draw.group = groups[draw.primitiveIdx];
    return draw;
}

#endif // DRAW_INSTANCE_HLSL
