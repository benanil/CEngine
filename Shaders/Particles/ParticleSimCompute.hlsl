// integrates every live particle and appends the survivors to the draw list
// velocity, age and every per particle term are fp16 in the pool and stay fp16. only the world position,
// the camera matrices and the depth projection are fp32
#include "Common.hlsl"
#include "ParticleCommon.hlsl"

Texture2D<float>  DepthTexture  : register(t0, space0); // prepass depth, reversed-Z
Texture2D<float4> NormalTexture : register(t1, space0); // world normals * 0.5 + 0.5, half resolution
SamplerState      DepthSampler  : register(s0, space0);
SamplerState      NormalSampler : register(s1, space0);

RWStructuredBuffer<uint4>    particles : register(u0, space1);
RWStructuredBuffer<uint>     aliveList : register(u1, space1);
RWStructuredBuffer<uint>     aliveCount : register(u2, space1);

cbuffer params : register(b0, space2)
{
    float4x4 uViewProj;
    float4x4 uInvViewProj;
    float    uDeltaTime;
    uint     uPoolSize;
    uint     uUseDepth;
    float    uThickness; // how far behind a surface still counts as a hit, meters
};

// bounces the particle off the depth buffer surface it is about to enter. only what is on screen
// can collide, a particle outside the view or hidden deeper than uThickness behind a surface passes through
void CollideDepth(inout float3 position, float3 previous, inout f16_3 velocity, uint flags)
{
    float4 clip = mul(uViewProj, float4(position, 1.0));
    if (clip.w <= 0.01) return;
    float3 ndc = clip.xyz / clip.w;
    if (abs(ndc.x) >= 1.0 || abs(ndc.y) >= 1.0) return;

    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float sceneDepth = DepthTexture.SampleLevel(DepthSampler, uv, 0.0);
    if (sceneDepth <= 0.0) return; // sky

    // viewZ of the surface: unprojecting a ndc point gives w = 1 / viewZ
    float4 surface = mul(uInvViewProj, float4(ndc.xy, sceneDepth, 1.0));
    float behind = clip.w - 1.0 / surface.w;
    float reach = max(uThickness, length(position - previous) * 2.0);
    if (behind <= 0.0 || behind > reach) return;

    f16_3 n = normalize(f16_3(NormalTexture.SampleLevel(NormalSampler, uv, 0.0).xyz) * f16(2.0) - f16(1.0));
    f16 vn = dot(velocity, n);
    if (vn >= f16(0.0)) return;

    f16 bounce = f16((flags >> 8) & 255u) * f16(1.0 / 255.0);
    if (-vn < f16(0.6)) bounce = f16(0.0); // settle instead of jittering
    f16_3 tangent = velocity - vn * n;
    f16 friction = f16((flags >> 24) & 255u) * f16(1.0 / 255.0);
    velocity = tangent * friction - vn * n * bounce;
    position = previous;
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint i = id.x;
    if (i >= uPoolSize) return;

    uint base = i * 3u;
    uint4 rawA = particles[base];
    uint4 rawB = particles[base + 1u];
    Particle p = ParticleFromRaw(rawA, rawB, uint4(0, 0, 0, 0)); // spin, size and colors are not needed here
    if ((p.lifeParams.x & 0xFFFFu) == 0u) return; // life half is 0, dead

    f16_4 velocityAge = UnpackHalf4(p.velocityAge);
    f16_4 lifeParams  = UnpackHalf4(p.lifeParams);
    f16 dt  = f16(uDeltaTime); // the one fp32 input, the cpu step is a frame time
    f16 age = velocityAge.w + dt;
    if (age >= lifeParams.x)
    {
        rawB.z &= 0xFFFF0000u; // clear the life half
        particles[base + 1u] = rawB;
        return;
    }

    f16_3 velocity = velocityAge.xyz;
    velocity.y -= f16(9.81) * lifeParams.y * dt;
    velocity *= exp(-lifeParams.z * dt);

    float3 previous = p.position;
    p.position += float3(velocity * dt);
    if (uUseDepth != 0u && (p.flags & PARTICLE_FLAG_COLLIDE) != 0u)
        CollideDepth(p.position, previous, velocity, p.flags);
    particles[base]      = uint4(asuint(p.position), p.flags);
    particles[base + 1u] = uint4(PackHalf4(f16_4(velocity, age)), rawB.zw);

    uint slot;
    InterlockedAdd(aliveCount[0], 1u, slot);
    aliveList[slot] = i;
}
