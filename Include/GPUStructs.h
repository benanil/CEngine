#ifndef GPU_STRUCTS_H
#define GPU_STRUCTS_H

// Structs C uploads into StructuredBuffers and the shaders read. C and HLSL both include this file,
// so each struct is written once. u32, f32, v128f and float2 exist on both sides; the macros below
// cover the few fields C keeps in another form (arrays, u64, smaller packed fields).
// CompileShaders.py rebuilds every shader that includes this file when it changes

#ifdef __HLSL_VERSION
    #include "../Shaders/Common.hlsl"

    #define GPU_F32X4(name) float4 name
    #define GPU_U32X2(name) uint2  name
    #define GPU_U32X4(name) uint4  name
    // C names the smaller fields that share one 32 bit word, HLSL reads the whole word
    #define GPU_PACKED(cFields, hlslField) hlslField
    #define GPU_STRIDE(type, bytes)
#else
    #include "../Math/Vector.h"

    #define GPU_F32X4(name) f32 name[4]
    #define GPU_U32X2(name) u64 name
    #define GPU_U32X4(name) u32 name[4]
    #define GPU_PACKED(cFields, hlslField) cFields
    #define GPU_STRIDE(type, bytes) STATIC_ASSERT(sizeof(type) == (bytes), #type " must be " #bytes " bytes on CPU and GPU");
#endif

typedef struct IndexedDrawCommand_
{
    u32 numIndices;
    u32 numInstances;
    u32 firstIndex;
    int vertexOffset;
    u32 firstInstance;
} IndexedDrawCommand;
GPU_STRIDE(IndexedDrawCommand, 20) // SDL_GPUIndexedIndirectDrawCommand

typedef struct IndirectDrawCommand_
{
    u32 numVertices;
    u32 numInstances;
    u32 firstVertex;
    u32 firstInstance;
} IndirectDrawCommand;
GPU_STRIDE(IndirectDrawCommand, 16) // SDL_GPUIndirectDrawCommand

typedef struct IndirectDispatchCommand_
{
    u32 groupCountX;
    u32 groupCountY;
    u32 groupCountZ;
} IndirectDispatchCommand;
GPU_STRIDE(IndirectDispatchCommand, 12) // SDL_GPUIndirectDispatchCommand

typedef struct LineVertex_
{
    f32 x, y, z;
    u32 color;
} LineVertex;
GPU_STRIDE(LineVertex, 16)

typedef struct Entity_
{
    v128f position;           // w 24bit sparse, 8bit flags
    GPU_U32X2(rotation);
    GPU_U32X2(scale);         // xyz16 last 16 primitive idx
} Entity;
GPU_STRIDE(Entity, 32)

typedef struct PrimitiveGroupGPU_
{
    GPU_U32X4(aabbMinEntity);   // xyz float bits, w entityOffset
    GPU_U32X4(aabbMaxMaterial); // xyz float bits, w materialIndex | (numEntities << 16)
} PrimitiveGroupGPU;
GPU_STRIDE(PrimitiveGroupGPU, 32)

typedef struct PrimitiveGroupLOD_
{
    GPU_U32X4(lodIndexOffset);
    GPU_U32X4(lodNumIndices);
    GPU_U32X4(lodVertexOffset);
    GPU_U32X4(lodNumVertices);
} PrimitiveGroupLOD;
GPU_STRIDE(PrimitiveGroupLOD, 64)

typedef struct TextureDescriptor_
{
    float2 uvScale;
    float2 uvBias;
    u32 pageIndex;
    u32 flags;
    u32 padding[2];
} TextureDescriptor;
GPU_STRIDE(TextureDescriptor, 32)

typedef struct MaterialGPU_
{
    GPU_PACKED(u16 albedoDescriptor; u16 normalDescriptor, u32 AlbedoNormalDescriptor);
    GPU_PACKED(u16 metallicRoughnessDescriptor; u16 flags, u32 metallicRoughnessDescriptorAndFlags);
    u32 baseColorFactor;
    u32 metallicRoughnessFactor;
} MaterialGPU;
GPU_STRIDE(MaterialGPU, 16)

typedef struct LightGPU_
{
    GPU_F32X4(positionRadius);
#ifndef __HLSL_VERSION
    f16 directionCone[4];
#elif defined(IS_WEB)
    uint2 directionConePacked; // f16_4 is a 16 byte float4 on web, read it with LIGHT_DIRECTION_CONE
#else
    f16_4 directionCone;
#endif
    GPU_PACKED(u8 colorR; u8 colorG; u8 colorB; u8 shadowIndex, u32 colorShadow); // r8 | g8 << 8 | b8 << 16 | shadowIndex << 24
    GPU_PACKED(f16 intensity; u8 type; u8 flags, u32 intensityTypeFlags);         // intensity f16 | type << 16 | flags << 24
} LightGPU;
GPU_STRIDE(LightGPU, 32)

// box reflection probe: captured at the box center, the box also parallax corrects the reflection
// (box projection) and its border blends into the neighbors and the sky over blend meters.
// C edits position and halfExtents through the editor gizmo, the layout is the uniform the shaders read
typedef struct ReflectionProbeGPU_
{
    GPU_F32X4(positionBlend);        // xyz box center and capture point, w blend distance (meters)
    GPU_F32X4(halfExtentsIntensity); // xyz box half size, w radiance scale
} ReflectionProbeGPU;
GPU_STRIDE(ReflectionProbeGPU, 32)

// stores 4x animation information and blending data of them
typedef struct GPUAnimationInstance_
{
    // first animation's all bones are considered active
    // active bit means that bone will influance animation
    u32 activeBoneBitset[9]; // bitset 96 joint * 3x animation
    u32 ratioUnorm16x4[2];   // unorm16x4
    u32 weightsUnorm8x4;     // unorm8x4
    u32 Idx8x4;              // u8x4
    // snorm8x4: neck pitch, neck yaw, spine pitch, spine yaw. +-1 maps to +-BONE_ANGLE_MAX_DEG
    u32 neckSpineSnorm8x4;
    // snorm8x2: shoulder pitch, shoulder yaw, then the tint's r and g. rotates both shoulders in their
    // shared parent (Spine2) space, so arms move while neck and head stay put
    u32 armSnorm8x4;
    // snorm8x2: left foot, right foot ground height, then the tint's b and a. +-1 maps to +-FOOT_IK_MAX_OFFSET, 0: no leg IK
    // tint: srgb, multiplies the base color of the instance, all four 0: no tint. see AnimationInstance_SetTint
    u32 footIkSnorm8x4;
    // fingers that take the first key of gripClip over all layers, so a held tool stays in the fist. all 0: none
    u32 gripJoints[3];
    u32 gripClip;
} GPUAnimationInstance;
GPU_STRIDE(GPUAnimationInstance, 80)

typedef struct GPUAnimationData_
{
    u32 frameOffset;
    u32 numFrames;
    u32 rootNode;  // useless, 0 is root node
    u32 numJoints; // u8
    u32 numNodes;
    f32 duration;
    u32 jointOffset;
    u32 invBindOffset;
    u32 hierarchyOffset;
    GPU_PACKED(u16 neckNode; u16 spineNode, u32 neckSpineNodes);
    GPU_PACKED(u16 leftShoulderNode; u16 rightShoulderNode, u32 shoulderNodes);
    GPU_PACKED(u16 leftFootNode; u16 rightFootNode, u32 footNodes);
} GPUAnimClip;
GPU_STRIDE(GPUAnimClip, 48)

// node indices of GPUAnimClip, two share one word on HLSL
#ifdef __HLSL_VERSION
    #define CLIP_NECK_NODE(c)      ((c).neckSpineNodes & 0xFFFFu)
    #define CLIP_SPINE_NODE(c)     ((c).neckSpineNodes >> 16u)
    #define CLIP_LEFT_SHOULDER(c)  ((c).shoulderNodes & 0xFFFFu)
    #define CLIP_RIGHT_SHOULDER(c) ((c).shoulderNodes >> 16u)
    #define CLIP_LEFT_FOOT(c)      ((c).footNodes & 0xFFFFu)
    #define CLIP_RIGHT_FOOT(c)     ((c).footNodes >> 16u)
#else
    #define CLIP_NECK_NODE(c)      ((u32)(c).neckNode)
    #define CLIP_SPINE_NODE(c)     ((u32)(c).spineNode)
    #define CLIP_LEFT_SHOULDER(c)  ((u32)(c).leftShoulderNode)
    #define CLIP_RIGHT_SHOULDER(c) ((u32)(c).rightShoulderNode)
    #define CLIP_LEFT_FOOT(c)      ((u32)(c).leftFootNode)
    #define CLIP_RIGHT_FOOT(c)     ((u32)(c).rightFootNode)
#endif

// one per terrain chunk slot: world origin of the chunk in meters (w unused)
typedef struct TerrainGrassChunkInfo_
{
    GPU_F32X4(origin);
} TerrainGrassChunkInfo;
GPU_STRIDE(TerrainGrassChunkInfo, 16)

typedef struct UIShape_
{
    GPU_F32X4(rect);   // x, y, width, height in framebuffer pixels.
    GPU_F32X4(params); // radius, border width, softness, effect (UIEffect_ bits).
    u32 color;
    u32 borderColor;
    u32 shape;
    u32 color2;        // bottom color of UIEffect_Gradient
    GPU_F32X4(clip);   // x0, y0, x1, y1 in framebuffer pixels.
} UIShape;
GPU_STRIDE(UIShape, 64)

#endif
