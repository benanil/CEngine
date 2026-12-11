// Depth of field, step 1: one 8x8 workgroup per tile of the half res CoC (DofHalf.a, written by
// PostSPDCompute). x = largest near field CoC, y = largest |CoC|. DOFGatherCompute dilates these
// over 5x5 tiles to pick a workgroup uniform kernel radius and skip in focus tiles entirely.
#include "DOFCommon.hlsl"

cbuffer DofTileParams : register(b0, space2)
{
    uint2 halfSize;
    uint2 padding0;
};

Texture2D<float4> DofHalf : register(t0, space0);
SamplerState PointSampler : register(s0, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> DofTile : register(u0, space1);

// CoC magnitudes are >= 0, so their float bits order the same as uints
groupshared uint gsNearMax;
groupshared uint gsAbsMax;

[numthreads(DOF_TILE_SIZE, DOF_TILE_SIZE, 1)]
void main(uint3 groupId : SV_GroupID, uint3 tid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
    if (groupIndex == 0u)
    {
        gsNearMax = 0u;
        gsAbsMax  = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    if (all(tid.xy < halfSize))
    {
        float2 uv = (float2(tid.xy) + 0.5f) / float2(halfSize);
        float coc = DofHalf.SampleLevel(PointSampler, uv, 0.0f).a;
        InterlockedMax(gsNearMax, asuint(max(coc, 0.0f)));
        InterlockedMax(gsAbsMax, asuint(abs(coc)));
    }
    GroupMemoryBarrierWithGroupSync();

    if (groupIndex == 0u)
        DofTile[groupId.xy] = float4(asfloat(gsNearMax), asfloat(gsAbsMax), 0.0f, 0.0f);
}
