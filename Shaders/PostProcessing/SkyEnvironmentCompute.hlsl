// Sky environment for image based lighting: shades the sky and clouds (no sun or moon disc, the
// direct light already has them) per direction into a small plain equirect (SkyEnvironment.hlsl),
// the lower hemisphere becomes a dim ground lit by the horizon sky. The same dispatch box filters it
// into SKY_ENV_MIP_COUNT mips, one 16x16 group per tile: the source EnvironmentPrefilterCompute.hlsl
// samples to build the GGX roughness mips the shaders read.
// same cbuffer as SkyCompositeCompute.hlsl, outputSize is SKY_ENV_WIDTH x SKY_ENV_HEIGHT
#include "../../Include/RenderLimits.h"
#include "../SkyEnvironment.hlsl"

#if SKY_ENV_MIP_COUNT != 5
    #error "SkyEnvironmentCompute.hlsl writes exactly 5 mips (OutputMip0..4), update it with SKY_ENV_MIP_COUNT"
#endif
#define SKY_GROUND_ALBEDO  0.25f  // average ground reflectance below the horizon
#define SKY_GROUND_BLEND   0.08f  // sin(elevation) over which the horizon fades into the ground

cbuffer SkyParams : register(b0, space2)
{
    uint2 outputSize;
    float time;
    float cloudTime;
    float4x4 invViewProj;
    float4 cameraPosition;
    float4 sunDirection;
    float4 fogColorDensity;
    float4 fogParams;
    float4 weather;           // x = cloud coverage, y = fogginess
};

Texture2DArray<float> Noise3DTexture : register(t0, space0);
SamplerState NoiseSampler : register(s0, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip0 : register(u0, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip1 : register(u1, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip2 : register(u2, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip3 : register(u3, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip4 : register(u4, space1);

#include "Sky.hlsl" // ComputeSkyNoBodies

#define SKY_ENV_GROUP_SIZE (1u << (SKY_ENV_MIP_COUNT - 1u))
groupshared float3 sSky[SKY_ENV_GROUP_SIZE * SKY_ENV_GROUP_SIZE];

float3 ShadeEnvironment(float3 dir)
{
    if (dir.y >= 0.0f) return ComputeSkyNoBodies(dir).rgb;
    // below the horizon: the ground reflects the sky right above the horizon in the same azimuth
    float3 horizonDir = normalize(float3(dir.x, 0.0f, dir.z) + float3(0.0f, 0.001f, 0.0f));
    float3 horizon = ComputeSkyNoBodies(horizonDir).rgb;
    return lerp(horizon, horizon * SKY_GROUND_ALBEDO, saturate(-dir.y / SKY_GROUND_BLEND));
}

void WriteMip(uint level, uint2 p, float3 value)
{
    if (level == 1u) OutputMip1[p] = float4(value, 1.0f);
    if (level == 2u) OutputMip2[p] = float4(value, 1.0f);
    if (level == 3u) OutputMip3[p] = float4(value, 1.0f);
    if (level == 4u) OutputMip4[p] = float4(value, 1.0f);
}

[numthreads(SKY_ENV_GROUP_SIZE, SKY_ENV_GROUP_SIZE, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    // SKY_ENV_WIDTH and SKY_ENV_HEIGHT are multiples of the group size, every thread has a texel
    float2 uv = (float2(tid.xy) + 0.5f) / float2(outputSize);
    float3 sky = ShadeEnvironment(SkyEnvDirection(uv));
    OutputMip0[tid.xy] = float4(sky, 1.0f);
    sSky[gtid.y * SKY_ENV_GROUP_SIZE + gtid.x] = sky;
    GroupMemoryBarrierWithGroupSync();

    // 2x2 box per level, compact at the top left of the tile (same scheme as SSRCompute.hlsl)
    [unroll]
    for (uint level = 1u; level < SKY_ENV_MIP_COUNT; level++)
    {
        uint size = SKY_ENV_GROUP_SIZE >> level;
        bool active = gtid.x < size && gtid.y < size;
        float3 value = float3(0.0f, 0.0f, 0.0f);
        if (active)
        {
            uint i = gtid.y * 2u * SKY_ENV_GROUP_SIZE + gtid.x * 2u;
            value = (sSky[i] + sSky[i + 1u] + sSky[i + SKY_ENV_GROUP_SIZE] + sSky[i + SKY_ENV_GROUP_SIZE + 1u]) * 0.25f;
        }
        GroupMemoryBarrierWithGroupSync();
        if (active)
        {
            sSky[gtid.y * SKY_ENV_GROUP_SIZE + gtid.x] = value;
            WriteMip(level, gid.xy * size + gtid.xy, value);
        }
        GroupMemoryBarrierWithGroupSync();
    }
}
