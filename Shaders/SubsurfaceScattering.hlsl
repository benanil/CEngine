// Fake subsurface scattering of leaves and grass: glow when looking at the sun or moon through them.
#ifndef SUBSURFACE_SCATTERING_HLSL
#define SUBSURFACE_SCATTERING_HLSL

#define SSS_COLOR     float3(0.9, 1.0, 0.285) // yellow green
#define SSS_STRENGTH  4.0
#define SSS_POWER     4.0 // higher is a tighter glow around the sun
#define SSS_MOON_GLOW 0.5 // relative to the sun

// ambientScale is uSunColor.w, 0.08 at night. uSunColor.rgb is already the moon color then
float SunMoonGlow(float ambientScale)
{
    return lerp(SSS_MOON_GLOW, 1.0, saturate((ambientScale - 0.08) * (1.0 / 0.92)));
}

// viewDir: surface to camera, L: normalized direction to the sun, bend: surface normal scaled by how much it bends the glow
float SubsurfaceScatter(float3 viewDir, float3 L, float3 bend)
{
    float toSun = saturate(dot(normalize(viewDir), -normalize(L + bend)));
    return pow(toSun, SSS_POWER) * SSS_STRENGTH;
}

#endif
