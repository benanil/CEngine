#ifndef VERTEX_LIGHTING_HLSL
#define VERTEX_LIGHTING_HLSL

// Low quality per vertex lighting for grass and particles: one filtered sun / moon shadow tap and
// the local lights nearest to the camera, no specular. Local light shadows only when the includer
// defines VERTEX_LOCAL_SHADOWS and declares the textures, samplers and matrices of LocalLights.hlsl.
//
// The including shader MUST declare these globals before including this file:
//
//   Texture2D<float>                      ShadowMap;
//   SamplerState                          ShadowSampler;
//   StructuredBuffer<ShadowCascadeBuffer> sShadowCascades;
//   StructuredBuffer<LightGPU>            sLights;
//   Texture2D<float4>                     SkyIrradiance;        (SkyIrradianceCompute.hlsl)
//   SamplerState                          SkyIrradianceSampler;

#include "SkyEnvironment.hlsl"
#ifdef VERTEX_LOCAL_SHADOWS
    #define LOCAL_SHADOW_TAPS 1 // per vertex
    #define LOCAL_LIGHTS_NO_TILE_GRID
    #include "LocalLights.hlsl"
#endif

#define VERTEX_SHADOW_BIAS 0.0001f
#define VERTEX_LIGHT_SCALE 0.25f // about the 1/PI diffuse term of the PBR surfaces

// matches VertexLighting in RenderingInternal.h
cbuffer vertex_lighting : register(b1, space1)
{
    float4 uSunDirection;    // xyz sun or moon direction
    float4 uSunColor;        // rgb direct light scale, w day / ambient scale (glow)
    float4 uSkyLight;        // x sky diffuse scale
    float4 uAmbientFill;     // rgb flat light: night fill, plus the whole ambient while sky lighting is off. w 1 = sky lighting
    uint4  uLightCount;      // x number of entries in uLightIndices
    uint4  uLightIndices[4]; // VERTEX_LIGHT_COUNT indices into sLights
};

float VertexSunShadow(float3 pos, float viewDepth)
{
    ShadowCascadeBuffer cascades = sShadowCascades[0];
    uint cascade = 0u;
    if (viewDepth > cascades.splitDistances.x) cascade = 1u;
    if (viewDepth > cascades.splitDistances.y) cascade = 2u;

    float4 shadowPos = MulShadowCascade(cascades, cascade, float4(pos, 1.0));
    float3 proj = shadowPos.xyz / shadowPos.w;
    float2 uv = proj.xy * float2(0.5, -0.5) + 0.5;
    if (any(uv < 0.0) || any(uv > 1.0) || proj.z < 0.0 || proj.z > 1.0)
        return 1.0;

#ifdef IS_MOBILE
    return float(ShadowMap.SampleLevel(ShadowSampler, uv, float(cascade)) >= proj.z - VERTEX_SHADOW_BIAS);
#else
    uint width, height;
    ShadowMap.GetDimensions(width, height);
    float size = float(max(width >> cascade, 1u));
    return ShadowCompareBilinear(ShadowMap, ShadowSampler, uv, size, float(cascade), proj.z - VERTEX_SHADOW_BIAS);
#endif
}

// diffuse ambient arriving along direction n: the flat fill, plus the sky like the forward shaders' ambient
float3 VertexAmbientLight(float3 n)
{
    float3 light = uAmbientFill.rgb;
#if SKY_IBL
    if (uAmbientFill.w > 0.5f)
        light += SampleSkyIrradiance(SkyIrradiance, SkyIrradianceSampler, SkyEnvUV(n)) * uSkyLight.x;
#endif
    return light;
}

float3 VertexLocalLights(float3 worldPos)
{
    float3 sum = float3(0.0, 0.0, 0.0);
    for (uint i = 0u; i < uLightCount.x; i++)
    {
        LightGPU light = sLights[uLightIndices[i >> 2u][i & 3u]];
        float3 toLight = light.positionRadius.xyz - worldPos;
        float distanceSq = dot(toLight, toLight);
        float radius = max(light.positionRadius.w, 0.001);
        if (distanceSq >= radius * radius)
            continue;

        float dist = sqrt(max(distanceSq, 0.00001));
        float attenuation = saturate(1.0 - dist / radius);
        attenuation *= attenuation;
        if (LightGPU_Type(light) == LIGHT_TYPE_SPOT)
        {
            float coneCos = float(LIGHT_DIRECTION_CONE(light).w);
            float spotCos = dot(normalize(-float3(LIGHT_DIRECTION_CONE(light).xyz)), toLight / dist);
            float spot = saturate((spotCos - coneCos) / max(1.0 - coneCos, 0.0001));
            attenuation *= spot * spot;
        }
#ifdef VERTEX_LOCAL_SHADOWS
        if (attenuation > 0.0)
        {
            float3 lightDir = toLight / dist;
            // no surface normal for a blade, facing the light keeps the bias small
            if (LightGPU_Type(light) == LIGHT_TYPE_POINT)
                attenuation *= LocalLights_SamplePointShadow(light, worldPos, lightDir, lightDir);
            else if (LightGPU_Type(light) == LIGHT_TYPE_SPOT)
                attenuation *= LocalLights_SampleSpotShadow(light, worldPos, lightDir, lightDir);
        }
#endif
        sum += LightGPU_Color(light) * (LightGPU_Intensity(light) * attenuation);
    }
    return sum * VERTEX_LIGHT_SCALE;
}

#endif
