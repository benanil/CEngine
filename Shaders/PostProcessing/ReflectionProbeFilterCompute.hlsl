// Reflection probe filter: the 6 captured cube faces (ReflectionProbes.c renders them with the forward
// pipeline from the box center) become an equirect with box mips in envFilterSource, the same mapping
// as the sky environment (SkyEnvironment.hlsl). EnvironmentPrefilterCompute.hlsl then builds the GGX
// mips of the probe's layer from it, so the forward shaders sample sky and probes alike.
// texels the capture left empty (alpha 0, no geometry) take the sky environment.
// bound with the storage bindings on the probe's layer, one 16x16 group reduces a tile into 5 mips
#include "../../Include/RenderLimits.h"
#include "../SkyEnvironment.hlsl"

#if SKY_ENV_MIP_COUNT != 5
    #error "ReflectionProbeFilterCompute.hlsl writes exactly 5 mips (OutputMip0..4), update it with SKY_ENV_MIP_COUNT"
#endif

cbuffer ProbeFilterParams : register(b0, space2)
{
    float4 faceForward[6]; // xyz camera forward of each captured face
    float4 faceUp[6];      // xyz camera up, right is cross(forward, up) as in M44LookAtRH
};

Texture2DArray<float4> Faces          : register(t0, space0);
Texture2D<float4>      SkyEnvironment : register(t1, space0);
SamplerState           FaceSampler    : register(s0, space0);
SamplerState           SkySampler     : register(s1, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip0 : register(u0, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip1 : register(u1, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip2 : register(u2, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip3 : register(u3, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip4 : register(u4, space1);

#define PROBE_GROUP_SIZE (1u << (SKY_ENV_MIP_COUNT - 1u))
groupshared float3 sProbe[PROBE_GROUP_SIZE * PROBE_GROUP_SIZE];

// radiance the capture saw along dir: the face it points into most, as the 90 degree face camera projected it
float3 SampleCapture(float3 dir)
{
    uint face = 0u;
    float best = -2.0f;
    [unroll]
    for (uint i = 0u; i < 6u; i++)
    {
        float d = dot(dir, faceForward[i].xyz);
        if (d > best) { best = d; face = i; }
    }
    float3 F = faceForward[face].xyz;
    float3 U = faceUp[face].xyz;
    float3 R = cross(F, U);
    float invDepth = 1.0f / max(dot(dir, F), 0.0001f);
    float2 uv = float2(dot(dir, R) * invDepth * 0.5f + 0.5f, 0.5f - dot(dir, U) * invDepth * 0.5f);
    float4 capture = Faces.SampleLevel(FaceSampler, float3(uv, float(face)), 0.0f);
    if (capture.a > 0.5f) return capture.rgb;
    return SkyEnvironment.SampleLevel(SkySampler, SkyEnvUV(dir), 0.0f).rgb;
}

void WriteMip(uint level, uint2 p, float3 value)
{
    if (level == 1u) OutputMip1[p] = float4(value, 1.0f);
    if (level == 2u) OutputMip2[p] = float4(value, 1.0f);
    if (level == 3u) OutputMip3[p] = float4(value, 1.0f);
    if (level == 4u) OutputMip4[p] = float4(value, 1.0f);
}

[numthreads(PROBE_GROUP_SIZE, PROBE_GROUP_SIZE, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    // the probe layer is SKY_ENV_WIDTH x SKY_ENV_HEIGHT, multiples of the group size
    float2 uv = (float2(tid.xy) + 0.5f) / float2(SKY_ENV_WIDTH, SKY_ENV_HEIGHT);
    float3 radiance = SampleCapture(SkyEnvDirection(uv));
    OutputMip0[tid.xy] = float4(radiance, 1.0f);
    sProbe[gtid.y * PROBE_GROUP_SIZE + gtid.x] = radiance;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint level = 1u; level < SKY_ENV_MIP_COUNT; level++)
    {
        uint size = PROBE_GROUP_SIZE >> level;
        bool active = gtid.x < size && gtid.y < size;
        float3 value = float3(0.0f, 0.0f, 0.0f);
        if (active)
        {
            uint i = gtid.y * 2u * PROBE_GROUP_SIZE + gtid.x * 2u;
            value = (sProbe[i] + sProbe[i + 1u] + sProbe[i + PROBE_GROUP_SIZE] + sProbe[i + PROBE_GROUP_SIZE + 1u]) * 0.25f;
        }
        GroupMemoryBarrierWithGroupSync();
        if (active)
        {
            sProbe[gtid.y * PROBE_GROUP_SIZE + gtid.x] = value;
            WriteMip(level, gid.xy * size + gtid.xy, value);
        }
        GroupMemoryBarrierWithGroupSync();
    }
}
