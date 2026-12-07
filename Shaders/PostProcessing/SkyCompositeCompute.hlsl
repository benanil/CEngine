// Shades the sky into the HDR scene before bloom and auto exposure run, so both see it.
// Sky pixels (reversed-Z depth ~0) become sky * (1 - particle coverage) + particle color,
// every other pixel is copied through. Height fog on geometry stays in the tonemap pass.
cbuffer SkyParams : register(b0, space2)
{
    uint2 outputSize;
    float time;
    float cloudTime;
    float4x4 invViewProj;
    float4 cameraPosition;
    float4 sunDirection;
    float4 fogColorDensity;   // rgb = fog color, w = overall density scale
    float4 fogParams;         // x = base height, y = height falloff, z = sun scatter amt, w = enable (0/1)
    float4 weather;           // x = cloud coverage, y = fogginess
};

Texture2D<float4> SourceTexture : register(t0, space0);
Texture2D<float> DepthTexture   : register(t1, space0);
Texture2DArray<float> Noise3DTexture : register(t2, space0);
SamplerState SourceSampler : register(s0, space0);
SamplerState DepthSampler  : register(s1, space0);
SamplerState NoiseSampler  : register(s2, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputTexture : register(u0, space1);

#include "Sky.hlsl"       // ComputeSky(float3 rd), SkyRayDirection(float2 uv)
#include "FogCommon.hlsl" // FogSunTint

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outputSize.x || tid.y >= outputSize.y) return;

    float2 uv = (float2(tid.xy) + 0.5f) / float2(outputSize);
    float4 source = SourceTexture.SampleLevel(SourceSampler, uv, 0.0f);
    float depth = DepthTexture.SampleLevel(DepthSampler, uv, 0.0f);
    float3 color = source.rgb;
    if (depth <= 0.0001f)
    {
        float3 skyDir = SkyRayDirection(uv);
        float3 sky = ComputeSky(skyDir);
        if (fogParams.w > 0.5f)
        {
            // fade the sky toward fog color near the horizon
            float horizon = saturate(1.0f - skyDir.y); // 1 at/below horizon, 0 at zenith
            horizon *= horizon;                        // concentrate the haze near the horizon
            float3 fogCol = FogSunTint(fogColorDensity.rgb, skyDir);
            sky = lerp(sky, fogCol, saturate(horizon * fogColorDensity.w));
            // thick fog swallows the sky, a bit less toward the zenith
            sky = lerp(sky, fogCol, weather.y * lerp(0.97f, 0.6f, saturate(skyDir.y * 2.0f)));
        }
        color = sky * (1.0f - saturate(source.a)) + source.rgb; // premultiplied particle rgb over the sky
    }
    OutputTexture[tid.xy] = float4(color, 1.0f);
}
