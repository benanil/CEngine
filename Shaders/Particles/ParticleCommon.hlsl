// shared layout of the gpu particle pool and the cpu emit requests, keep in sync with Source/Rendering/Particles.c
// values that are only ever used as fp16 are stored as packed halves (uint2 per half4), the world position
// is fp32. the cpu converts to half before upload so emit never converts
#ifndef PARTICLE_COMMON_HLSL
#define PARTICLE_COMMON_HLSL

#include "Bitpack.hlsl" // also Common.hlsl, UnpackHalf2 / PackHalf2

#define PARTICLE_FLAG_ADDITIVE 1u
#define PARTICLE_FLAG_COLLIDE  2u  // bounces off the depth buffer, restitution in bits 8..15 of flags
#define PARTICLE_FLAG_STRETCH  4u  // billboard stretches along the velocity, spinSize.x is the stretch per m/s
// flags bits 16..23 are the atlas texture id (first flipbook frame), bits 24..31 the contact friction

// the gpu buffers are plain uint4 arrays: a particle is 3 uint4 (48 bytes), an emit request 5 uint4 (80 bytes).
// the structs below only live in registers, the raw layout is spelled out in the Load / Store helpers so it
// cannot depend on how the compiler lays out a struct in a buffer. fp16 values are packed as halves in uints
// (two per uint, x | y << 16). a particle is dead when the life half is 0, a zeroed pool is an empty pool
struct Particle
{
    float3 position;
    uint   flags;
    uint2  velocityAge; // half4: xyz velocity, w age
    uint2  lifeParams;  // half4: x life, y gravity (x 9.81 m/s^2 along -Y), z drag (1/s), w emissive (rgb multiplier)
    uint2  spinSize;    // x: half spin rad/s | half size start << 16, y: half size end | flipbook << 16 (frames | cycles * 8 << 8)
    uint   colorStart;  // rgba8
    uint   colorEnd;    // rgba8
};

struct EmitRequest
{
    float3 position;
    uint   count;
    uint2  dirCone;     // half4: xyz cone axis, w half angle in radians (PI = every direction)
    uint2  speedLife;   // half4: speed min, max, life min, max
    uint2  sizeParams;  // half4: size start, end, jitter, spawn sphere radius
    uint2  motion;      // half4: gravity, drag, emissive, spin
    uint   colorStart;
    uint   colorEnd;
    uint   flags;
    uint   baseIndex;   // first pool slot, wraps at the pool size
    uint   seed;
    uint   flipbook;    // frames | (cycles * 8) << 8
};

// pool layout per particle: [0] position.xyz bits, flags | [1] velocityAge, lifeParams | [2] spinSize, colorStart, colorEnd
Particle ParticleFromRaw(uint4 a, uint4 b, uint4 c)
{
    Particle p;
    p.position    = asfloat(a.xyz);
    p.flags       = a.w;
    p.velocityAge = b.xy;
    p.lifeParams  = b.zw;
    p.spinSize    = c.xy;
    p.colorStart  = c.z;
    p.colorEnd    = c.w;
    return p;
}

// request layout: [0] position.xyz bits, count | [1] dirCone, speedLife | [2] sizeParams, motion | [3] colors, flags, baseIndex | [4] seed
EmitRequest EmitRequestFromRaw(uint4 a, uint4 b, uint4 c, uint4 d, uint4 e)
{
    EmitRequest r;
    r.position   = asfloat(a.xyz);
    r.count      = a.w;
    r.dirCone    = b.xy;
    r.speedLife  = b.zw;
    r.sizeParams = c.xy;
    r.motion     = c.zw;
    r.colorStart = d.x;
    r.colorEnd   = d.y;
    r.flags      = d.z;
    r.baseIndex  = d.w;
    r.seed       = e.x;
    r.flipbook   = e.y;
    return r;
}

// the hardware conversion intrinsics, the bit reinterpret helpers of Bitpack.hlsl read wrong values here
f16_2 ParticleUnpackHalf2(uint v) { return f16_2(f16tof32(v & 0xFFFFu), f16tof32(v >> 16)); }
uint  ParticlePackHalf2(f16_2 v)  { return f32tof16(float(v.x)) | (f32tof16(float(v.y)) << 16); }
f16_4 UnpackHalf4(uint2 v) { return f16_4(ParticleUnpackHalf2(v.x), ParticleUnpackHalf2(v.y)); }
uint2 PackHalf4(f16_4 v)   { return uint2(ParticlePackHalf2(v.xy), ParticlePackHalf2(v.zw)); }

f16_4 UnpackRGBA8(uint c)
{
    return f16_4(uint4(c & 255u, (c >> 8) & 255u, (c >> 16) & 255u, c >> 24)) * f16(1.0 / 255.0);
}

#endif
