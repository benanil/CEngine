#ifndef ENTITY_HLSL
#define ENTITY_HLSL
#include "Bitpack.hlsl"
#include "../Include/GPUStructs.h"

enum EntityFlags_
{
    EntityFlags_None            = 0,
    EntityFlags_ColliderEnabled = 1 << 0,
    EntityFlags_Transparent     = 1 << 1,
    EntityFlags_NoMesh          = 1 << 2,
    EntityFlags_Hidden          = 1 << 3
};
typedef u32 EntityFlags;

#define ENTITY_MAX_SCALE 10.0f
#define ENTITY_FADE_SHIFT 5u
// surface passes carry material index (bits 0-25), dissolve level (26-28) and lod (30-31) in one uint
#define MATERIAL_FADE_SHIFT 26u

// near camera screen door dissolve, comment a toggle out to turn it off for that mesh type
// #define CAMERA_DITHER_SURFACE // static meshes and foliage
#define CAMERA_DITHER_SKINNED // animated characters
// closer than this to the camera a surface is fully dissolved, solid again from CAMERA_DITHER_END
#define CAMERA_DITHER_START 0.2f
#define CAMERA_DITHER_END   0.4f

typedef u32 EntityID;

u32 EntityGetSparseID(in Entity e) {
    return asuint(e.position.w) & 0x00FFFFFFu;
}

u32 EntityGetFade(in Entity e) {
    return asuint(e.position.w) >> (24u + ENTITY_FADE_SHIFT);
}

u32 UnpackMaterialFade(u32 materialFadeLod) {
    return (materialFadeLod >> MATERIAL_FADE_SHIFT) & 7u;
}

float DitherNoise(float2 pixel) {
    return frac(52.9829189f * frac(dot(floor(pixel), float2(0.06711056f, 0.00583715f))));
}

// screen door dissolve, every surface pass must use this so depth and color holes match
bool EntityDitherDiscarded(u32 fade, float2 pixel) {
    return DitherNoise(pixel) < float(fade) * (1.0f / 8.0f);
}

// 0 far from the camera, 1 inside CAMERA_DITHER_START
float CameraDitherAmount(float3 toCamera) {
    return saturate((CAMERA_DITHER_END - length(toCamera)) * (1.0f / (CAMERA_DITHER_END - CAMERA_DITHER_START)));
}

// entity dissolve plus a fade for surfaces near the camera, so the camera sees through walls and props it touches.
// depth prepass and forward pass must feed the same distance or depth holes and color holes drift apart
bool SurfaceDitherDiscarded(u32 fade, float3 toCamera, float2 pixel) {
    return DitherNoise(pixel) < max(float(fade) * (1.0f / 8.0f), CameraDitherAmount(toCamera));
}

bool CameraDitherDiscarded(float3 toCamera, float2 pixel) {
    return DitherNoise(pixel) < CameraDitherAmount(toCamera);
}

u32 EntityGetPrimitiveID(in Entity e) {
    return e.scale.y >> 16;
}

u32 EntityGetFlags(in Entity e) {
    return asuint(e.position.w) >> 24;
}

void EntitySetSparseID(inout Entity e, u32 id) {

    u32 genFlag = asuint(e.position.w);
    e.position.w = asfloat(id | (genFlag & ~0xFFFFFFu));
}

void EntitySetPrimitiveID(inout Entity e, u32 id) {
    e.scale.y = (e.scale.y & 0xFFFFu) | (id << 16u);
}

void EntitySetFlags(inout Entity e, EntityFlags flags) {
    u32 w = asuint(e.position.w);
    w = (w & 0x00FFFFFFu) | (((u32)flags & 0xFFu) << 24u);
    e.position.w = asfloat(w);
}

void EntityAddFlags(inout Entity e, EntityFlags flags) {
    u32 w = asuint(e.position.w);
    w |= ((u32)flags & 0xFFu) << 24u;
    e.position.w = asfloat(w);
}

uint2 EntityPackWorldScale(v128f scale) {
    return Pack16x4Fixed(scale, ENTITY_MAX_SCALE) & uint2(0xFFFFFFFFu, 0x0000FFFFu);
}

uint2 EntityPackUniformWorldScale(f32 scale) {
    return PackUnorm16x4(VecSet1(Saturatef32(scale * 0.1f))) & uint2(0xFFFFFFFFu, 0x0000FFFFu);
}

f16_4 EntityGetRotation(in Entity entity) {
    return UnpackRGBA16Snorm(entity.rotation.x, entity.rotation.y);
}

float4 EntityGetRotationf32(in Entity entity) {
    return UnpackRGBA16Snormf32(entity.rotation.x, entity.rotation.y);
}

void EntitySetRotation(inout Entity e, float4 rotation) {
    e.rotation = PackSnorm16x4(rotation);
}

v128f EntityGetScaleV(in Entity e) {
    return Unpack16x4Fixed(e.scale, ENTITY_MAX_SCALE);
}

f16_3 EntityGetScale(in Entity e) {
    return f16_3(Unpack16x4Fixed(e.scale, ENTITY_MAX_SCALE).xyz);
}

float3 EntityGetScalef32(in Entity e) {
    return Unpack16x4Fixed(e.scale, ENTITY_MAX_SCALE).xyz;
}

void EntitySetScale(inout Entity e, float3 scale) {
    uint2 sc = EntityPackWorldScale(scale.xyzz);
    e.scale.y &= 0xFFFFu << 16u;
    e.scale.y |= sc.y & 0xFFFFu;
    e.scale.x = sc.x;
}

v128f EntityGetPosV(in Entity e) {
    return e.position;
}

float3 EntityGetPos(in Entity e) {
    return e.position.xyz;
}

void EntitySetPositionV(inout Entity e, v128f v) {
    e.position.xyz = v.xyz;
}

void EntitySetPosition(inout Entity e, float3 pos) {
    e.position.xyz = pos;
}

#endif // ENTITY_HLSL
