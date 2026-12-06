// warm tint applied to fog when looking toward the sun. needs sunDirection and fogParams in scope.
float3 FogSunTint(float3 fogCol, float3 rayDir)
{
    // sunDirection points toward the sun (same convention as SunDisk in Sky.hlsl)
    float sun = saturate(dot(rayDir, normalize(sunDirection.xyz)));
    return lerp(fogCol, fogCol * float3(1.35f, 1.08f, 0.72f), pow(sun, 3.0f) * fogParams.z);
}
