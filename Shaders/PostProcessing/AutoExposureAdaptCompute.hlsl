// Auto exposure, step 2: average the last (tiny) level of the log luminance pyramid and move the
// stored exposure toward the target in log space. ExposureBuffer[0] is the persistent state, the
// tonemap pass reads it.
cbuffer AutoExposureParams : register(b0, space2)
{
    uint2 lastSize;      // dimensions of the last pyramid level
    uint  lastMip;
    float deltaTime;
    float targetKey;     // scene average luminance that maps to exposure 1 (0.18 = middle gray)
    float adaptSpeed;    // 1/seconds
    float minExposure;
    float maxExposure;
};

Texture2D<float2> LumaPyramid : register(t0, space0);
RWStructuredBuffer<float> ExposureBuffer : register(u0, space1);

[numthreads(1, 1, 1)]
void main()
{
    float2 sum = 0.0f;
    for (uint y = 0u; y < lastSize.y; y++)
        for (uint x = 0u; x < lastSize.x; x++)
            sum += LumaPyramid.Load(int3(x, y, lastMip));

    float current = ExposureBuffer[0];
    if (sum.y < 1e-4f) return; // whole view is sky, nothing to meter, hold the current exposure

    float avgLum  = exp2(sum.x / sum.y);
    float target  = clamp(targetKey / avgLum, minExposure, maxExposure);
    float blend   = 1.0f - exp(-max(deltaTime, 0.0f) * adaptSpeed);
    float newExp  = exp2(lerp(log2(max(current, 1e-4f)), log2(target), blend));
    ExposureBuffer[0] = clamp(newExp, minExposure, maxExposure);
}
