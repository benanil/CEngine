// sky helpers without noise taps, shared by Sky.hlsl, the sky composite and the mobile sky panorama.
// needs invViewProj (camera relative, no view translation), sunDirection and weather of the sky cbuffer in scope

#ifndef SKY_COMMON_HLSL
#define SKY_COMMON_HLSL

#define SKY_PI 3.14159265f

float Sqr(float x) { return x * x; }

float3 SkyRayDirection(float2 uv)
{
    float4 clip = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 1.0f, 1.0f);
    float4 world = mul(invViewProj, clip);
    world.xyz /= max(abs(world.w), 0.00001f);
    return normalize(world.xyz);
}

// Sun / moon: sharp soft-edged disc plus smooth halos. All terms are smooth in the angle so the
// bloom and god ray passes get no hard edges to ring on.
float3 SunDisk(float3 rd, float3 dir, float3 col, float radius, float discIntensity, float haloIntensity)
{
    float cosAngle = saturate(dot(rd, dir));
    float ang = sqrt(max(2.0f * (1.0f - cosAngle), 0.0f)); // small angle approximation, only the disc needs accuracy
    float limb = lerp(0.7f, 1.0f, sqrt(saturate(1.0f - Sqr(ang / radius)))); // limb darkening
    float disc = (1.0f - smoothstep(radius * 0.75f, radius, ang)) * limb;
    float halo = pow(cosAngle, 600.0f) * 1.2f + pow(cosAngle, 50.0f) * 0.2f + pow(cosAngle, 6.0f) * 0.04f;
    return col * (disc * discIntensity + halo * haloIntensity);
}

// sun and moon, they sit behind the clouds (cloudAlpha)
float3 SkyBodies(float3 rd, float cloudAlpha)
{
    float3 sunDir = normalize(sunDirection.xyz);
    float sunElev = sunDir.y;
    float overcast    = smoothstep(0.5f, 1.0f, weather.x);
    float horizonFade = smoothstep(-0.03f, 0.02f, rd.y);
    float sunVisible  = smoothstep(-0.12f, 0.0f, sunElev);
    float moonVisible = 1.0f - smoothstep(-0.05f, 0.12f, sunElev);
    float3 sunColor  = float3(1.0f, 0.92f, 0.75f);
    float3 moonColor = float3(0.75f, 0.85f, 1.0f);
    float3 bodies = SunDisk(rd, sunDir, sunColor, 0.028f, 30.0f, 1.0f) * sunVisible
                  + SunDisk(rd, -sunDir, moonColor, 0.023f, 3.0f, 0.3f) * moonVisible;
    return bodies * horizonFade * (1.0f - cloudAlpha * 0.9f) * (1.0f - overcast * 0.9f);
}

// mobile sky panorama: equirect, azimuth on x, elevation on y with a quadratic warp that puts most rows
// near the horizon, where the gradient and the far clouds change fastest
float2 SkyPanoramaUV(float3 rd)
{
    float u = atan2(rd.x, rd.z) * (0.5f / SKY_PI) + 0.5f;
    float el = asin(clamp(rd.y, -1.0f, 1.0f));
    float t = sign(el) * sqrt(abs(el) * (2.0f / SKY_PI));
    return float2(u, 0.5f - 0.5f * t);
}

float3 SkyPanoramaDirection(float2 uv)
{
    float az = (uv.x - 0.5f) * (2.0f * SKY_PI);
    float t = 1.0f - 2.0f * uv.y;
    float el = t * abs(t) * (0.5f * SKY_PI);
    float c = cos(el);
    return float3(c * sin(az), sin(el), c * cos(az));
}

#endif
