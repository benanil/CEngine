#ifdef IS_MOBILE
    #define GODRAY_MAX_SAMPLES 24
#else
    #define GODRAY_MAX_SAMPLES 128
#endif

float ComputeGodRays(float2 uv)
{
    const float rayExposure = 0.2f;
    const float density = 0.926f;
    const float weight = 0.587f;

    int numSamples = clamp((int)godRaySamples, 0, GODRAY_MAX_SAMPLES);
    if (numSamples <= 0 || godRayIntensity <= 0.0f) return 0.0f;
    if (any(sunPos < -0.5f) || any(sunPos > 1.5f)) return 0.0f;
#ifdef IS_MOBILE
    float decay = pow(0.96815f, 64.0f / float(numSamples)); // same falloff along the ray with the longer steps
#else
    const float decay = 0.96815f;
#endif

    float2 deltaTexCoord = (uv - sunPos) * (density / float(numSamples));
    float illuminationDecay = 1.0f;
    float result = 0.0f;
    // per pixel jitter of the start point turns the discrete step rings into fine noise the
    // bilinear upsample hides
    float jitter = frac(52.9829189f * frac(dot(uv * float2(outputSize), float2(0.06711056f, 0.00583715f))));
    float2 sampleUV = uv - deltaTexCoord * jitter;

    [loop]
    for (int i = 0; i < numSamples; i++)
    {
        sampleUV -= deltaTexCoord;
        if (any(sampleUV < 0.0f) || any(sampleUV > 1.0f))
        {
            illuminationDecay *= decay;
            continue;
        }

        float2 diff = sampleUV - sunPos;
        diff.x *= float(outputSize.x) / max(float(outputSize.y), 1.0f);
        float hasSun = exp(-dot(diff, diff) / 0.0012f); // smooth falloff, a hard disc test produces visible rings
        float hasSky = DepthTexture.SampleLevel(DepthSampler, sampleUV, 0.0f) <= 0.0001f ? 1.0f : 0.0f; // reversed-Z: sky at far = 0
        float raySample = (0.35f * hasSun * hasSky + 0.012f * hasSky) * illuminationDecay * weight;
        result += raySample;
        illuminationDecay *= decay;
    }

    result *= 64.0f / float(numSamples); // keep the brightness of the reference 64 sample look
    return clamp(result * rayExposure * godRayIntensity * EaseOut(uv.y), 0.0f, 1.0f);
}
