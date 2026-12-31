#ifndef PBR_HLSL
#define PBR_HLSL

#include "Math.hlsl"
#include "../Include/RenderLimits.h"
#include "SkyEnvironment.hlsl"

#ifndef PBR_DEBUG_OUTPUT
    #define PBR_DEBUG_OUTPUT 0
#endif

// highest reflectance at grazing angles, a shader lowers it before including this to tame its glare
#ifndef PBR_GRAZING_F90
    #define PBR_GRAZING_F90 1.0f
#endif

// the lighting runs in 16 bits (16 bit math on desktop and android, 32 on web, see f16 in Common.hlsl), after
// Filament's mediump paths (shaders/src/surface_brdf.fs). positions, lengths, derivatives and the last multiply with
// the light's radiance stay 32 bit: a sharp highlight times the sun is over the 16 bit range.
// unit vectors in: a long 16 bit vector overflows its own dot product

// Filament MIN_PERCEPTUAL_ROUGHNESS, a mobile gpu may flush the 16 bit denormals a smoother surface needs
#ifdef IS_MOBILE
    #define PBR_MIN_ROUGHNESS f16(0.089)
#else
    #define PBR_MIN_ROUGHNESS f16(0.045)
#endif

f16 Pow5(f16 x)
{
    f16 x2 = x * x;
    return x2 * x2 * x;
}

float PerceptualRoughnessToRoughness(float perceptualRoughness)
{
    return perceptualRoughness * perceptualRoughness;
}

float RoughnessToPerceptualRoughness(float roughness)
{
    return sqrt(roughness);
}

#define SPECULAR_AA_VARIANCE  0.15f
#define SPECULAR_AA_THRESHOLD 0.25f

// 32 bit: the squared derivatives of a flat surface are far under the 16 bit range
float SpecularAntiAliasing(float perceptualRoughness, float3 normalDx, float3 normalDy)
{
    float variance = SPECULAR_AA_VARIANCE * (dot(normalDx, normalDx) + dot(normalDy, normalDy));
    float roughness = PerceptualRoughnessToRoughness(perceptualRoughness);
    float kernelRoughness = min(2.0f * variance, SPECULAR_AA_THRESHOLD);
    float squareRoughness = saturate(roughness * roughness + kernelRoughness);
    return RoughnessToPerceptualRoughness(sqrt(squareRoughness));
}

// 1 - NoH^2 as |n x h|^2, which keeps its precision in the highlight. 453.5 and the order of the last multiply keep
// k^2 / pi inside 16 bits
f16 D_GGX(f16 roughness, f16 NoH, f16_3 n, f16_3 h)
{
    f16_3 NxH = cross(n, h);
    f16 oneMinusNoHSquared = dot(NxH, NxH);
    f16 a = NoH * roughness;
    f16 k = min(roughness / max(oneMinusNoHSquared + a * a, f16(0.0000077)), f16(453.5));
    return k * (k * f16(MATH_OneDivPI));
}

f16 V_SmithGGXCorrelatedFast(f16 roughness, f16 NoV, f16 NoL)
{
    return f16(0.5) / max(lerp(f16(2.0) * NoL * NoV, NoL + NoV, roughness), f16(0.0000077));
}

f16_3 F_Schlick(f16_3 f0, f16 f90, f16 VoH)
{
    return f0 + (f90 - f0) * Pow5(f16(1.0) - VoH);
}

f16_3 Fresnel(f16_3 f0, f16 LoH)
{
    f16 f90 = min(saturate(dot(f0, f16_3(16.5, 16.5, 16.5))), f16(PBR_GRAZING_F90));
    return F_Schlick(f0, f90, LoH);
}

float3 DecodeNormalRG(float2 normalRG)
{
    float2 xy = normalRG * 2.0f - 1.0f;
    float z = sqrt(saturate(1.0f - dot(xy, xy)));
    return normalize(float3(xy, z));
}

f16_3 DecodeNormalRG16(f16_2 normalRG)
{
    f16_2 xy = normalRG * f16(2.0) - f16(1.0);
    f16 z = sqrt(saturate(f16(1.0) - dot(xy, xy)));
    return normalize(f16_3(xy, z));
}

// one direct light, normal viewDir and lightDir are unit length
float3 ApplyPBRLight(f16_3 albedo, f16_3 normal, f16_3 viewDir, f16 metallic, f16 perceptualRoughness, float3 radiance, f16_3 lightDir)
{
    // Double-sided foliage can render its back face with the original sun-facing normal.
    // Orient both sides toward the viewer so backfaces do not receive lighting from behind.
    if (dot(normal, viewDir) < f16(0.0))
        normal = -normal;
    perceptualRoughness = clamp(perceptualRoughness, PBR_MIN_ROUGHNESS, f16(1.0));
    f16 roughness = perceptualRoughness * perceptualRoughness;
    metallic = saturate(metallic);

    f16_3 halfVec = normalize(viewDir + lightDir);

    f16 NdotL = saturate(dot(normal, lightDir));
    f16 NdotV = saturate(dot(normal, viewDir));
    f16 NdotH = saturate(dot(normal, halfVec));
    f16 HdotV = saturate(dot(halfVec, viewDir));

    f16_3 f0 = lerp(f16_3(0.04, 0.04, 0.04), albedo, metallic);
    f16_3 F = Fresnel(f0, HdotV);
    f16 D = D_GGX(roughness, NdotH, normal, halfVec);
    f16 V = V_SmithGGXCorrelatedFast(roughness, NdotV, NdotL);

    f16_3 specular = min(D * V, f16(65000.0)) * F; // min: the product can reach infinity, and 0 * infinity is nan
    f16_3 diffuseColor = (f16(1.0) - F) * (f16(1.0) - metallic) * albedo * f16(MATH_OneDivPI);
    return float3(diffuseColor + specular) * (radiance * float(NdotL));
}

// direct sun / moon light only, the ambient comes from ApplyAmbientLighting. sunLight.w is unused here
float3 ApplyPBR(f16_3 albedo, f16_3 normal, float3 viewDir, f16 metallic, f16 perceptualRoughness, float shadow, float3 lightDir, float4 sunLight)
{
    normal = normalize(normal);

    #if PBR_DEBUG_OUTPUT == 1
        return float3(normal);
    #elif PBR_DEBUG_OUTPUT == 2
        return float3(albedo);
    #elif PBR_DEBUG_OUTPUT == 3
        return float3(metallic, perceptualRoughness, 0.0f);
    #endif

    float3 radiance = float3(3.0f, 2.9f, 2.7f) * 4.0f * sunLight.rgb;

    // Shadow sampling keeps a 0.2 floor for non-direct ambient light. Remove that floor
    // before applying visibility to direct BRDF terms, otherwise blocked specular leaks.
    float directShadow = saturate((shadow - 0.2f) * 1.25f);
    return ApplyPBRLight(albedo, normal, f16_3(normalize(viewDir)), metallic, perceptualRoughness, radiance,
                         f16_3(normalize(lightDir))) * directShadow;
}

// Karis' analytic fit of the split sum environment BRDF
f16_3 EnvBRDFApprox(f16_3 f0, f16 perceptualRoughness, f16 NoV)
{
    const f16_4 c0 = f16_4(-1.0, -0.0275, -0.572, 0.022);
    const f16_4 c1 = f16_4( 1.0,  0.0425,  1.04, -0.04);
    f16_4 r = perceptualRoughness * c0 + c1;
    f16 a004 = min(r.x * r.x, exp2(f16(-9.28) * NoV)) * r.x + r.y;
    f16_2 ab = f16_2(-1.04, 1.04) * a004 + r.zw;
    return f0 * ab.x + ab.y;
}

#define SSR_ROUGHNESS_SHARP      0.05f // at or below: the sharp mip 0
#define SSR_ROUGHNESS_BLURRIEST  0.7f  // at or above: the last, blurriest mip
#define SSR_ROUGHNESS_FADE_START 0.6f
#define SSR_ROUGHNESS_FADE_END   0.85f

// mip of the SSR chain for a surface: blur grows with roughness. a screen space blur, so it does
// not widen with the hit distance (no contact hardening)
float ScreenSpaceReflectionLod(float perceptualRoughness)
{
    float t = saturate((perceptualRoughness - SSR_ROUGHNESS_SHARP) / (SSR_ROUGHNESS_BLURRIEST - SSR_ROUGHNESS_SHARP));
    return sqrt(t) * float(SSR_MIP_COUNT - 1u); // the blur reads wider than the lobe early, sqrt spends more mips there
}

// Lagarde's specular occlusion from ambient occlusion: grazing and rough lobes see more of the open sky
f16 SpecularOcclusion(f16 NoV, f16 ao, f16 perceptualRoughness)
{
    f16 roughness = perceptualRoughness * perceptualRoughness;
    return saturate(pow(NoV + ao, exp2(f16(-16.0) * roughness - f16(1.0))) - f16(1.0) + ao);
}

// ambient light: diffuse plus specular. the specular takes the screen space reflection where it found
// a hit and specularLight elsewhere.
// diffuseLight: the sky (or probe) irradiance times its scale plus the flat fill (night, sky lighting off).
// specularLight: the sky (or probe) environment times its scale, zero without sky lighting.
// reflection: SSRCompute.hlsl sampled at ScreenSpaceReflectionLod (rgb premultiplied by confidence a),
// zero where the shader has none. past SSR_ROUGHNESS_FADE_START the reflection hands over to specularLight
float3 ApplyAmbientLighting(f16_3 albedo, f16_3 normal, float3 viewDir, f16 metallic, f16 perceptualRoughness, f16 ao,
                            f16_3 diffuseLight, f16_3 specularLight, f16_4 reflection)
{
    f16_3 N = normalize(normal);
    f16_3 V = f16_3(normalize(viewDir));
    f16 NoV = saturate(abs(dot(N, V)));
    metallic = saturate(metallic);
    ao = saturate(ao);
    f16_3 diffuse = albedo * (f16(1.0) - metallic) * diffuseLight * ao;

    f16 ssrFade = f16(1.0) - smoothstep(f16(SSR_ROUGHNESS_FADE_START), f16(SSR_ROUGHNESS_FADE_END), perceptualRoughness);
    f16 ssrWeight = saturate(reflection.a * ssrFade);
    f16_3 specularRadiance = reflection.rgb * ssrFade + specularLight * (f16(1.0) - ssrWeight);
    f16_3 f0 = lerp(f16_3(0.04, 0.04, 0.04), albedo, metallic);
    f16_3 specular = specularRadiance * EnvBRDFApprox(f0, perceptualRoughness, NoV) * SpecularOcclusion(NoV, ao, perceptualRoughness);
    return float3(diffuse + specular);
}

#endif
