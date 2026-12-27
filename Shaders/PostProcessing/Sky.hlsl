#include "../NoiseHash.hlsl"
#include "SkyCommon.hlsl" // Sqr, SkyRayDirection, SunDisk, SkyBodies

float EaseOut(float x)
{
    float r = 1.0f - x;
    return 1.0f - r * r;
}

// value noise with one tap, the smoothed fraction drives the hardware bilinear filter (repeat sampler)
// cloud quality, IS_MOBILE comes from CompileShaders.py --mobile
#ifdef IS_MOBILE
    #define CLOUD_DETAIL_OCTAVES 4
    #define CLOUD_SHAPE_OCTAVES  2
#else
    #define CLOUD_DETAIL_OCTAVES 7
    #define CLOUD_SHAPE_OCTAVES  4
    #define CLOUD_WARP
    #define CLOUD_CIRRUS
#endif

float NoiseTexture2D(float2 uv)
{
    float2 i = floor(uv);
    float2 f = frac(uv);
    f = f * f * (3.0f - 2.0f * f);
    return Noise3DTexture.SampleLevel(NoiseSampler, float3((i + f + 0.5f) / 64.0f, 0.0f), 0.0f);
}

float SampleNoiseVolume(float3 uv)
{
    uv = frac(uv);
    float z = uv.z * 64.0f;
    float z0 = floor(z);
    float z1 = z0 + 1.0f;
    float f = frac(z);
    float a = Noise3DTexture.SampleLevel(NoiseSampler, float3(uv.xy, z0), 0.0f);
    float b = Noise3DTexture.SampleLevel(NoiseSampler, float3(uv.xy, z1 >= 64.0f ? 0.0f : z1), 0.0f);
    return lerp(a, b, f);
}

float FBM(float2 uv)
{
    float value = 0.0f;
    float amplitude = 0.5f;
    [unroll]
    for (int i = 0; i < 5; i++)
    {
        value += Noise(uv) * amplitude;
        amplitude *= 0.5f;
        uv *= 2.0f;
    }
    return value;
}

float VolumeFBM(float3 uv)
{
    float value = 0.0f;
    float amplitude = 0.5f;
    [unroll]
    for (int i = 0; i < 5; i++)
    {
        value += SampleNoiseVolume(uv) * amplitude;
        amplitude *= 0.5f;
        uv *= 2.0f;
    }
    return value;
}

float CloudFBM(float2 uv, int octaves)
{
    float value = 0.0f;
    float amplitude = 0.5f;
    [unroll(7)]
    for (int i = 0; i < octaves; i++)
    {
        value += NoiseTexture2D(uv) * amplitude;
        amplitude *= 0.5f;
        uv = uv * 2.0f + float2(17.3f, 9.1f);
    }
    return value;
}

float GetStars(float3 rd)
{
    float theta = atan2(rd.x, rd.z) * (0.5f / 3.14159265f);
    float phi = acos(clamp(rd.y, -1.0f, 1.0f)) * (1.0f / 3.14159265f);
    return pow(Noise(float2(theta, phi) * 1000.0f), 240.0f) * 3.0f;
}

float3 NightSky(float3 rd)
{
    // sunDirection.w is the hour angle when the time of day is driven, the galaxy turns with it. time only adds a slow drift
    float sc = sunDirection.w + time * 0.0005f;
    float3 galaxyNormal = float3(sin(sc), cos(sc), 0.0f);
    float3 galaxyCenterDir = normalize(float3(-0.607f, 0.0f, 0.607f));

    float galaxyPlane = 16.0f * dot(galaxyNormal, rd);
    galaxyPlane = 1.0f / (galaxyPlane * galaxyPlane + 1.0f);
    float galaxyCenter = dot(galaxyCenterDir, rd) * 0.5f + 0.5f;
    galaxyCenter *= galaxyCenter;

    float dustNoise = SampleNoiseVolume(rd * 0.5f + 0.5f + float3(0.0f, time * 0.002f, 0.0f));
    float dust = 1.0f - (dustNoise * 0.6f + 1.2f) * galaxyPlane * galaxyCenter;
    float3 dustColor = float3(0.7f, 0.5f, 0.6f);
    float3 galaxyColor = float3(0.5f, 0.4f, 0.2f);
    float3 galaxy = 0.6f * galaxyPlane * galaxyCenter * galaxyColor;

    return galaxy * (dustColor + dust) + GetStars(rd);
}

float GetCloudIntensity(float x)
{
    return lerp(Hash21(float2(floor(x), 0.0f)), Hash21(float2(floor(x) + 1.0f, 0.0f)), frac(x));
}

struct CloudSample
{
    float alpha;  // coverage of the pixel
    float light;  // 0 shaded side, 1 facing the sun or moon
    float thick;  // 0 thin edge, 1 dense core
};

// two layers: puffy cumulus with fake self shadowing, and thin stretched cirrus above it.
// mobile drops the warp, the cirrus and the finest octaves
CloudSample Cloud(float3 ro, float3 rd, float3 lightDir, float coverage)
{
    CloudSample result = (CloudSample)0;
    if (rd.y <= 0.0f) return result;

    const float skyPlaneScale = 100000.0f;
    float dist = (skyPlaneScale - ro.y) / max(rd.y, 0.001f);
    float2 p = (ro + dist * rd).xz;
    p *= 1.2f / skyPlaneScale;

    float t = cloudTime * 0.02f;
    float2 uv = p - t;
#ifdef CLOUD_WARP
    // warp so the shapes billow instead of looking like plain value noise
    uv += (float2(NoiseTexture2D(uv * 1.7f + t * 0.5f), NoiseTexture2D(uv * 1.7f + 31.7f)) - 0.5f) * 0.5f;
#endif

    float density = CloudFBM(uv, CLOUD_DETAIL_OCTAVES);
    float low = lerp(0.72f, 0.18f, coverage);
    float cumulus = smoothstep(low, low + 0.22f, density);
    result.alpha = cumulus;

    // clear pixels skip the lighting taps
    if (cumulus > 0.0f)
    {
        // less density toward the light means this side of the cloud is lit
        float2 toLight = lightDir.xz / max(length(lightDir.xz), 0.001f);
        float here = CloudFBM(uv, CLOUD_SHAPE_OCTAVES);
        float towardLight = CloudFBM(uv + toLight * 0.18f, CLOUD_SHAPE_OCTAVES);
        result.light = saturate((here - towardLight) * 3.5f + 0.5f);
        result.thick = smoothstep(low + 0.05f, low + 0.4f, density);
    }

#ifdef CLOUD_CIRRUS
    {
        float2 wispUV = float2(p.x * 0.7f + p.y * 0.7f, (p.y - p.x) * 3.5f) - float2(t * 1.8f, 0.0f);
        float cirrus = smoothstep(0.5f, 0.85f, CloudFBM(wispUV, 4)) * lerp(0.15f, 0.45f, coverage);
        result.alpha = cumulus + cirrus * (1.0f - cumulus);
        float cirrusShare = saturate(1.0f - cumulus / max(result.alpha, 0.001f));
        result.light = lerp(result.light, 0.85f, cirrusShare);
        result.thick *= 1.0f - cirrusShare;
    }
#endif

    result.alpha *= saturate(rd.y * 6.0f);
    return result;
}

float3 DaySky(float3 rd, float effective)
{
    float3 skyCol = float3(0.23f, 0.4f, 0.75f);
    float3 horizonColor = lerp(float3(0.9f, 0.885f, 0.92f), 0.98f * float3(0.9418f, 0.9418f, 0.9418f), effective * 2.1f);
    return lerp(skyCol, horizonColor, pow(1.0f - max(rd.y, 0.0f), 28.0f));
}

// sunDirection.xyz is the true sun direction (up is +y). Everything below follows its elevation,
// the day / night / twilight blend is continuous in the elevation, no separate clock.
// rgb: sky and clouds without the sun and moon discs, a: cloud coverage (SkyBodies hides the discs behind it)
float4 ComputeSkyNoBodies(float3 rd)
{
    float3 sunDir = normalize(sunDirection.xyz);
    float sunElev = sunDir.y;
    float dayFactor   = smoothstep(-0.10f, 0.25f, sunElev);
    float nightFactor = 1.0f - smoothstep(-0.25f, 0.05f, sunElev);
    float twilight    = exp(-Sqr(sunElev / 0.14f));
    float effective   = 0.4f * (1.0f - saturate(sunElev));

    float coverage    = weather.x;
    float overcast    = smoothstep(0.5f, 1.0f, coverage);
    float3 day   = DaySky(rd, effective) * lerp(0.004f, 1.0f, dayFactor);
    float3 night = 0.0f;
    if (nightFactor > 0.001f) night = NightSky(rd) * nightFactor; // stars and galaxy cost 4 fetches, nothing to see by day

    // warm band along the horizon, strongest toward the sun's azimuth
    float2 sunAz = normalize(sunDir.xz + 1e-5f);
    float2 rdAz  = normalize(rd.xz + 1e-5f);
    float azimuth = 0.3f + 0.7f * Sqr(saturate(dot(sunAz, rdAz)));
    float3 glow = float3(1.0f, 0.45f, 0.15f) * 1.2f * twilight * azimuth * pow(1.0f - max(rd.y, 0.0f), 6.0f);

    float3 skyCol = day + night * (1.0f - overcast) + glow * (1.0f - overcast * 0.8f);
    // overcast turns the blue between the clouds gray
    float skyLum = dot(skyCol, float3(0.2126f, 0.7152f, 0.0722f));
    skyCol = lerp(skyCol, skyLum.xxx * 0.9f, overcast * 0.75f);

    float3 lightDir = sunElev < 0.0f ? -sunDir : sunDir;
    CloudSample cloud = Cloud(cameraPosition.xyz, rd, lightDir, coverage);

    float cloudDay = lerp(0.012f, 1.0f, dayFactor);
    float3 litColor    = lerp(float3(1.15f, 1.12f, 1.08f), float3(1.3f, 0.65f, 0.38f), twilight * 0.8f);
    float3 shadedColor = lerp(float3(0.48f, 0.56f, 0.70f), float3(0.38f, 0.26f, 0.36f), twilight * 0.8f);
    float3 cloudColor = lerp(shadedColor, litColor, cloud.light);
    cloudColor *= lerp(1.0f, lerp(0.82f, 0.5f, overcast), cloud.thick);
    cloudColor = lerp(cloudColor, float3(0.55f, 0.58f, 0.63f) * lerp(1.1f, 0.6f, cloud.thick), overcast * 0.7f);
    // silver lining, thin edges glow around the sun or moon
    float towardBody = pow(saturate(dot(rd, lightDir)), 12.0f);
    float3 rimColor = sunElev < 0.0f ? float3(0.08f, 0.11f, 0.18f) : float3(1.0f, 0.8f, 0.55f) * cloudDay;
    cloudColor = cloudColor * cloudDay + rimColor * towardBody * (1.0f - cloud.thick) * (1.0f - overcast);
    skyCol = lerp(skyCol, cloudColor, cloud.alpha);
    skyCol *= 1.0f - 0.45f * weather.z; // rain: a dark overcast
    return float4(max(skyCol, 0.0f), cloud.alpha);
}

float3 ComputeSky(float3 rd)
{
    float4 sky = ComputeSkyNoBodies(rd);
    return sky.rgb + SkyBodies(rd, sky.a);
}
