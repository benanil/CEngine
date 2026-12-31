#include "../../Include/RenderLimits.h"
#include "Common.hlsl"

#define TILE_HEAT_DEBUG 0
#define TONEMAP_USE_ACES 1 // 0: AgX, 1: fitted ACES

cbuffer TonemapParams : register(b0, space2)
{
    uint2 outputSize;
    float exposure;
    float gamma;
    float time;              // seconds, only varies the dither pattern per frame
    float bloomIntensity;
    uint tilesX;
    uint enableFlags;         // TONEMAP_FLAG_* bits, see RenderLimits.h
    float4x4 invViewProj;
    float4 cameraPosition;
    float4 sunDirection;
    float4 fogColorDensity;   // rgb = fog color, w = overall density scale
    float4 fogParams;         // x = base height, y = height falloff, z = sun scatter amt, w = enable (0/1)
    float4 weather;           // x = cloud coverage, y = fogginess
    float4 dofParams;         // x = max CoC radius (half res pixels), y = chromatic aberration shift (pixels at the screen corner)
    float4 cameraForward;
};

Texture2D<float4> SourceTexture : register(t0, space0);
Texture2D<float> DepthTexture   : register(t1, space0);
Texture2D<float4> BloomTexture : register(t2, space0);
Texture2D<float> GodRayTexture : register(t3, space0);
Texture2D<float4> DofFarTexture  : register(t4, space0);
Texture2D<float4> DofNearTexture : register(t5, space0);
Texture3D<float4> FroxelTexture  : register(t6, space0); // FroxelIntegrateCompute: rgb in-scatter, a transmittance
Texture2D<float> ParticleCover    : register(t7, space0); // Particles_RenderCover: flames, they have no depth of their own
StructuredBuffer<uint2> sLightGrid : register(t8, space0);
StructuredBuffer<float> sAutoExposure : register(t9, space0); // [0] exposure, [2..3] dof coc scale/bias, see DOFCommon.hlsl
SamplerState SourceSampler      : register(s0, space0);
SamplerState DepthSampler       : register(s1, space0);
SamplerState BloomSampler       : register(s2, space0);
SamplerState GodRaySampler      : register(s3, space0);
SamplerState DofFarSampler      : register(s4, space0);
SamplerState DofNearSampler     : register(s5, space0);
SamplerState FroxelSampler      : register(s6, space0);
SamplerState CoverSampler       : register(s7, space0);
[[vk::image_format("rgba8")]] RWTexture2D<float4> OutputTexture : register(u0, space1);

#include "FogCommon.hlsl" // FogSunTint
#include "DOFCommon.hlsl"
#include "FroxelCommon.hlsl"

float3 MulMat3(float3 row0, float3 row1, float3 row2, float3 v)
{
    return float3(dot(row0, v), dot(row1, v), dot(row2, v));
}

#if TONEMAP_USE_ACES
// 16 bit: the curve is white long before the clamped input, and its squares stay far inside the range
f16_3 TonemapACES(f16_3 color)
{
    f16_3 v = f16_3(
        dot(f16_3(0.59719, 0.35458, 0.04823), color),
        dot(f16_3(0.07600, 0.90834, 0.01566), color),
        dot(f16_3(0.02840, 0.13383, 0.83777), color));

    f16_3 a = v * (v + f16(0.0245786)) - f16(0.000090537);
    f16_3 b = v * (f16(0.983729) * v + f16(0.4329510)) + f16(0.238081);
    v = a / b;

    return saturate(f16_3(
        dot(f16_3( 1.60475, -0.53108, -0.07367), v),
        dot(f16_3(-0.10208,  1.10813, -0.00605), v),
        dot(f16_3(-0.00327, -0.07276,  1.07602), v)));
}

#else

float3 AgXDefaultContrastApprox(float3 x)
{
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    return 15.5f * x4 * x2
         - 40.14f * x4 * x
         + 31.96f * x4
         - 6.868f * x2 * x
         + 0.4298f * x2
         + 0.1191f * x
         - 0.00232f;
}

// minimal AgX (Benjamin Wrensch's fit of Troy Sobotka's AgX), default look
float3 TonemapAgX(float3 color)
{
    const float minEv = -12.47393f;
    const float maxEv = 4.026069f;

    float3 v = MulMat3(
        float3(0.842479f, 0.078434f, 0.079224f),
        float3(0.042328f, 0.878469f, 0.079166f),
        float3(0.042376f, 0.078434f, 0.879143f),
        max(color, 0.0f));

    v = clamp(log2(max(v, 1e-10f)), minEv, maxEv);
    v = AgXDefaultContrastApprox((v - minEv) / (maxEv - minEv));

    v = MulMat3(
        float3( 1.196879f, -0.098021f, -0.099030f),
        float3(-0.052897f,  1.151903f, -0.098961f),
        float3(-0.052972f, -0.098043f,  1.151074f),
        v);

    // the AgX curve output is display encoded, go back to linear for the shared gamma step
    return pow(saturate(v), 2.2f);
}

#endif

#define TONEMAP_MAX_INPUT 100.0f // exposed radiance past this is white either way

f16_3 Tonemap(float3 color)
{
#if TONEMAP_USE_ACES
    return TonemapACES(f16_3(min(color, TONEMAP_MAX_INPUT)));
#else
    return f16_3(TonemapAgX(color));
#endif
}

// LinearToSRGBFastF32 in 16 bit, within half an 8 bit step of it
f16_3 LinearToSRGBFast(f16_3 linearRGB)
{
    f16_3 S1 = sqrt(linearRGB);
    f16_3 S2 = sqrt(S1);
    f16_3 S3 = sqrt(S2);
    return f16(0.662002687) * S1 + f16(0.684122060) * S2 - f16(0.323583601) * S3 - f16(0.0225411470) * linearRGB;
}

float3 ReconstructWorldPosition(float2 uv, float depth)
{
    float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f);
    float4 world = mul(invViewProj, clip);
    return world.xyz / max(abs(world.w), 0.00001f);
}

// analytic exponential height fog integrated along the view ray, starting at height originY
float3 ApplyHeightFog(float3 color, float originY, float3 rayDir, float rayLen)
{
    // slider density (0..1) is a coarse knob; the geometry extinction coefficient
    // it maps to must be tiny because the integral divides by falloff and accumulates
    // over hundreds of meters. 0.01 keeps even high slider values gentle.
    float density = fogColorDensity.w * 0.01f;
    float baseH   = fogParams.x;
    float falloff = max(fogParams.y, 1e-4f);
    float camRel  = originY - baseH;
    float fogInt;
    if (abs(rayDir.y) < 1e-4f)
    {
        // near-horizontal ray: constant density slab
        fogInt = density * rayLen * exp(-falloff * camRel);
    }
    else
    {
        fogInt = density * exp(-falloff * camRel)
               * (1.0f - exp(-rayLen * rayDir.y * falloff)) / (rayDir.y * falloff);
    }
    // weather adds a light distance fog on top of the height layer
    float fogAmt = 1.0f - exp(-(max(fogInt, 0.0f) + rayLen * weather.y * 0.004f));
    float3 fogCol = FogSunTint(fogColorDensity.rgb, rayDir);
    return lerp(color, fogCol, fogAmt);
}

// froxel fog up to FROXEL_FAR, the analytic height fog covers the rest of the ray
float3 ApplyVolumetricFog(float3 color, float2 uv, float depth)
{
    float3 rayDir = FroxelViewRay(invViewProj, cameraPosition.xyz, uv);
    float cosForward = max(dot(rayDir, cameraForward.xyz), 1e-3f);
    if (depth <= 0.0f) // sky
    {
        // the sky composite already fogged the sky along the whole ray. the ambient part of the volume is
        // exactly fogColor * (1 - transmittance) (constant along the ray), only the light shafts on top of it are added
        float4 skyFog = FroxelTexture.SampleLevel(FroxelSampler, float3(uv, 1.0f), 0.0f);
        float3 ambient = FogSunTint(fogColorDensity.rgb, rayDir) * (1.0f - skyFog.a);
        return color + max(skyFog.rgb - ambient, 0.0f);
    }
    float3 worldPos = ReconstructWorldPosition(uv, depth);
    float rayLen = length(worldPos - cameraPosition.xyz);
    float froxelLen = FROXEL_FAR / cosForward;
    if (rayLen > froxelLen)
    {
        float originY = cameraPosition.y + rayDir.y * froxelLen;
        color = ApplyHeightFog(color, originY, rayDir, rayLen - froxelLen);
    }
    float4 fog = FroxelTexture.SampleLevel(FroxelSampler, float3(uv, FroxelIntegratedCoord(rayLen * cosForward)), 0.0f);
    return color * fog.a + fog.rgb;
}

// lateral chromatic aberration: red lands outward, blue inward, green stays put
float3 SampleChromatic(Texture2D<float4> tex, SamplerState smp, float2 uv, float2 shiftUV)
{
    float3 a = tex.SampleLevel(smp, uv + shiftUV, 0.0f).rgb;
    float3 b = tex.SampleLevel(smp, uv - shiftUV, 0.0f).rgb;
    return float3(a.r, (a.g + b.g) * 0.5f, b.b);
}

// radial shift, grows with the squared distance from the center, dofParams.y pixels at the corners
float2 ChromaticShiftUV(float2 uv)
{
    float2 d = uv - 0.5f;
    // |d| = 0.7071 at a corner: d * dot(d, d) * 2.8284 has length 1 there
    return d * (dot(d, d) * 2.8284271f * dofParams.y) / float2(outputSize);
}

float Vignette(float2 uv)
{
    uv *=  1.0 - uv.yx;   //vec2(1.0)- uv.yx; -> 1.-u.yx; Thanks FabriceNeyret !
    float vig = uv.x * uv.y * 15.0; // multiply with sth for intensity
    return pow(vig, 0.2); // change pow for modifying the extend of the  vignette
}

// http://alex.vlachos.com/graphics/Alex_Vlachos_Advanced_VR_Rendering_GDC2015.pdf
float3 DitherTriangular( float2 pixel )
{
    // Iestyn's RGB dither (7 asm instructions) from Portal 2 X360, slightly modified for VR
    float3 vDither = dot( float2( 171.0, 231.0 ), pixel + time ).xxx;
    vDither.rgb = frac( vDither.rgb / float3( 103.0, 71.0, 97.0 ) ) - float3( 0.5, 0.5, 0.5 );
    return (vDither.rgb / 127.0); // * 0.375;
}

float3 ApplyTileHeatDebug(float3 color, uint2 pixel)
{
#if TILE_HEAT_DEBUG
    if ((enableFlags & TONEMAP_FLAG_TILE_HEAT) == 0u || tilesX == 0u)
        return color;

    // busiest cluster of this pixel's column (BuildLightGridCompute)
    float2 uv = (float2(pixel) + 0.5f) / float2(outputSize);
    uint2 column = min(uint2(uv * float2(FROXEL_X, FROXEL_Y)) / FROXEL_GROUP_SIZE, uint2(LIGHT_CLUSTER_X - 1u, LIGHT_CLUSTER_Y - 1u));
    uint lightCount = 0u;
    for (uint z = 0u; z < LIGHT_CLUSTER_Z; z++)
        lightCount = max(lightCount, sLightGrid[(z * LIGHT_CLUSTER_Y + column.y) * LIGHT_CLUSTER_X + column.x].y);
    if (lightCount == 0u)
        return color;

    float heat = sqrt(saturate(float(lightCount) / float(MAX_LIGHTS_PER_CLUSTER)));
    color = lerp(color, float3(1.0f, 0.0f, 0.0f), heat);
#endif
    return color;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= outputSize.x || tid.y >= outputSize.y) return;

    float2 uv = (float2(tid.xy) + 0.5f) / float2(outputSize);
    bool chromatic = (enableFlags & TONEMAP_FLAG_CHROMATIC) != 0u;
    float2 shiftUV = chromatic ? ChromaticShiftUV(uv) : float2(0.0f, 0.0f);
    float3 color;
    if (chromatic)
        color = SampleChromatic(SourceTexture, SourceSampler, uv, shiftUV);
    else
        color = SourceTexture.SampleLevel(SourceSampler, uv, 0.0f).rgb;
    float depth = DepthTexture.SampleLevel(DepthSampler, uv, 0.0f);
    // without the pass the slot holds the scene, not a mask
    float cover = (enableFlags & TONEMAP_FLAG_FLAME_COVER) != 0u ? ParticleCover.SampleLevel(CoverSampler, uv, 0.0f) : 0.0f;
    float3 sharp = color;
    if ((enableFlags & TONEMAP_FLAG_DOF) != 0u)
    {
        // half res far/near layers from DOFGatherCompute, blended by this pixel's own full res CoC
        float coc = DofCoC(depth, sAutoExposure[2], sAutoExposure[3], dofParams.x);
        float3 farColor = DofFarTexture.SampleLevel(DofFarSampler, uv, 0.0f).rgb;
        color = lerp(color, farColor, smoothstep(0.5f, 1.5f, -coc));
        float4 nearLayer = DofNearTexture.SampleLevel(DofNearSampler, uv, 0.0f);
        color = lerp(color, nearLayer.rgb, max(nearLayer.a, smoothstep(0.5f, 1.5f, coc)));
        color = lerp(color, sharp, cover); // the blur belongs to what is behind the flame
    }
    if ((enableFlags & TONEMAP_FLAG_BLOOM) != 0u)
    {
        float3 bloom;
        if (chromatic)
            bloom = SampleChromatic(BloomTexture, BloomSampler, uv, shiftUV);
        else
            bloom = BloomTexture.SampleLevel(BloomSampler, uv, 0.0f).rgb;
        color += bloom * bloomIntensity;
    }

    // the sky (and its horizon fog) is already part of SourceTexture, see SkyCompositeCompute.hlsl
    float3 unfogged = color;
    if ((enableFlags & TONEMAP_FLAG_VOLUMETRIC) != 0u)
    {
        color = ApplyVolumetricFog(color, uv, depth);
    }
    else if (depth > 0.0f && fogParams.w > 0.5f)
    {
        float3 worldPos = ReconstructWorldPosition(uv, depth);
        float3 rayDir = worldPos - cameraPosition.xyz;
        float rayLen = length(rayDir);
        rayDir /= max(rayLen, 1e-5f);
        color = ApplyHeightFog(color, cameraPosition.y, rayDir, rayLen);
    }
    color = lerp(color, unfogged, cover); // as does the fog
    if ((enableFlags & TONEMAP_FLAG_GOD_RAYS) != 0u)
    {
        // the shafts come from the moon while the sun is below the horizon
        float3 rayTint = sunDirection.y < 0.0f ? float3(0.05f, 0.08f, 0.14f) : float3(1.35f, 1.08f, 0.72f);
        color += GodRayTexture.SampleLevel(GodRaySampler, uv, 0.0f) * rayTint;
    }
    float finalExposure = exposure;
    if ((enableFlags & TONEMAP_FLAG_AUTO_EXPOSURE) != 0u)
        finalExposure *= sAutoExposure[0]; // manual exposure acts as compensation
    // display range from here, 16 bit
    f16_3 display = LinearToSRGBFast(Tonemap(color * finalExposure));
    display *= max(f16(Vignette(uv)), f16(0.05));
#if TILE_HEAT_DEBUG
    display = f16_3(ApplyTileHeatDebug(float3(display), tid.xy));
#endif
    display += f16_3(DitherTriangular(float2(tid.xy))); // breaks up 8-bit banding in smooth gradients. 32 bit: pixel + time
    OutputTexture[tid.xy] = float4(display, 1.0f);
}
