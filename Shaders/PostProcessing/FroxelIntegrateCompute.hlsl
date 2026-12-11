// Froxel volumetric fog, pass 2: front to back integration along every froxel column.
// Output texel z holds (in-scattered light, transmittance) from the camera to the far edge of slice z.
#include "../../Include/RenderLimits.h"

cbuffer FroxelIntegrateParams : register(b0, space2)
{
    float4x4 invViewProj;
    float4 cameraPosition;
    float4 cameraForward;
};

Texture3D<float4> ScatterTexture : register(t0, space0);
SamplerState      ScatterSampler : register(s0, space0);
[[vk::image_format("rgba16f")]] RWTexture3D<float4> OutputIntegrated : register(u0, space1);

#include "FroxelCommon.hlsl"

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= FROXEL_X || tid.y >= FROXEL_Y) return;

    float2 uv = (float2(tid.xy) + 0.5f) / float2(FROXEL_X, FROXEL_Y);
    float3 rayDir = FroxelViewRay(invViewProj, cameraPosition.xyz, uv);
    float lengthScale = 1.0f / max(dot(rayDir, cameraForward.xyz), 1e-3f); // view depth to distance along the ray

    float3 scattered = float3(0.0f, 0.0f, 0.0f);
    float transmittance = 1.0f;
    float sliceNear = 0.0f; // the first slice starts at the camera
    for (uint z = 0u; z < FROXEL_Z; z++)
    {
        float sliceFar = FroxelSliceFarDepth(z);
        float stepLength = (sliceFar - sliceNear) * lengthScale;
        float4 froxel = ScatterTexture.Load(int4(tid.xy, z, 0));
        float extinction = max(froxel.a, 1e-6f);
        float sliceTransmittance = exp(-extinction * stepLength);
        // energy conserving integration over the slice (Hillaire 2015), froxel.rgb is scattering * light
        scattered += transmittance * (froxel.rgb - froxel.rgb * sliceTransmittance) / extinction;
        transmittance *= sliceTransmittance;
        OutputIntegrated[uint3(tid.xy, z)] = float4(scattered, transmittance);
        sliceNear = sliceFar;
    }
}
