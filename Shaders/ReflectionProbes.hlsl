// Box reflection probes for the forward shaders (ReflectionProbes.c captures them). Inside a probe's
// box the ambient comes from its capture instead of the sky: the box projected (parallax corrected)
// reflection for the specular, its irradiance for the diffuse. Boxes fade into each other and into
// the sky over their blend distance. The including shader declares, before including this file:
//   cbuffer with  float4 uProbeCount: x probes, y first one of the terrain grid, z and w the horizontal camera distance
//                 where the grid starts to fade into the sky and is gone. it ends before the edge of the grid, where
//                 probes come and go as the camera moves
//                 float4 uProbeFade[MAX_REFLECTION_PROBES / 4]: weight of each probe over time, 0 without a capture
//                 ReflectionProbeGPU uProbes[MAX_REFLECTION_PROBES]
//   Texture2DArray<float4> ProbeEnvironment, ProbeIrradiance; SamplerState SkyEnvSampler
#ifndef REFLECTION_PROBES_HLSL
#define REFLECTION_PROBES_HLSL

#include "SkyEnvironment.hlsl"

// 1 inside the box shrunk by the blend distance, 0 at and outside the box
float ProbeWeight(ReflectionProbeGPU probe, float3 p)
{
    float3 d = abs(p - probe.positionBlend.xyz) - probe.halfExtentsIntensity.xyz;
    float outside = max(d.x, max(d.y, d.z)); // < 0 inside
    return saturate(-outside / max(probe.positionBlend.w, 0.001f));
}

// where the ray leaves the box, as a direction from the capture point (box center)
float3 ProbeBoxProject(ReflectionProbeGPU probe, float3 p, float3 dir)
{
    float3 boxMin = probe.positionBlend.xyz - probe.halfExtentsIntensity.xyz;
    float3 boxMax = probe.positionBlend.xyz + probe.halfExtentsIntensity.xyz;
    float3 safeDir = dir + (float3)(dir == 0.0f) * 0.00001f;
    float3 tFar = max((boxMax - p) / safeDir, (boxMin - p) / safeDir);
    float t = min(tFar.x, min(tFar.y, tFar.z));
    return p + dir * max(t, 0.0f) - probe.positionBlend.xyz;
}

// replaces the sky values with the probes' where they cover p. specular and irradiance come in with
// the sky's (SampleSkySpecular, SampleSkyIrradiance) and leave blended
void ApplyReflectionProbes(float3 p, float cameraDistance, SkyLookup sky, inout float3 specular, inout float3 irradiance)
{
    uint count = min((uint)uProbeCount.x, MAX_REFLECTION_PROBES);
    if (count == 0u) return;

    float3 probeSpecular = float3(0.0f, 0.0f, 0.0f);
    float3 probeIrradiance = float3(0.0f, 0.0f, 0.0f);
    float weightSum = 0.0f;
    float gridFade = saturate((uProbeCount.w - cameraDistance) / max(uProbeCount.w - uProbeCount.z, 0.001f));
    [loop]
    for (uint i = 0u; i < count; i++)
    {
        float fade = uProbeFade[i >> 2u][i & 3u];
        if (i >= (uint)uProbeCount.y) fade *= gridFade;
        if (fade <= 0.0f) continue;
        ReflectionProbeGPU probe = uProbes[i];
        float w = ProbeWeight(probe, p) * fade;
        if (w <= 0.0f) continue;
        float scale = w * probe.halfExtentsIntensity.w;
        // the box projected reflection differs per probe, the irradiance uv is the shared normal one
        float3 projected = ProbeBoxProject(probe, p, sky.specularDir);
        probeSpecular += ProbeEnvironment.SampleLevel(SkyEnvSampler, float3(SkyEnvUV(normalize(projected)), float(i)), sky.lod).rgb * scale;
        probeIrradiance += ProbeIrradiance.SampleLevel(SkyEnvSampler, float3(sky.normalUV, float(i)), 0.0f).rgb * scale;
        weightSum += w;
    }
    if (weightSum <= 0.0f) return;
    // overlapping boxes average, a partial cover lets the sky through
    float norm = 1.0f / max(weightSum, 1.0f);
    float cover = min(weightSum, 1.0f);
    specular   = probeSpecular * norm + specular * (1.0f - cover);
    irradiance = probeIrradiance * norm + irradiance * (1.0f - cover);
}

#endif
