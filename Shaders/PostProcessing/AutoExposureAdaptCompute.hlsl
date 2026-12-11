// Runs once per frame before PostSPDCompute and owns the persistent ExposureBuffer state:
//   auto exposure  sums the per workgroup log2 luminance PostSPDCompute wrote last frame and moves the
//                  stored exposure toward the target in log space (one frame of latency, adapts over seconds)
//   depth of field picks the focus distance (manual, or the nearest of 5 taps around the screen center,
//                  smoothed) and writes the CoC scale/bias that PostSPD and the tonemap share, see DOFCommon.hlsl
// ExposureBuffer: [0] exposure, [1] focus distance, [2] coc scale, [3] coc bias
cbuffer AutoExposureParams : register(b0, space2)
{
    uint  numGroups;            // LumPartial entries (PostSPD workgroups)
    float invPixelCount;        // 1 / source texels PostSPD summed
    float deltaTime;
    float targetKey;            // scene average luminance that maps to exposure 1 (0.18 = middle gray)
    float adaptSpeed;           // 1/seconds
    float minExposure;
    float maxExposure;
    uint  autoExposureEnabled;
    uint  dofEnabled;
    uint  dofAutoFocus;
    float dofManualFocus;       // meters
    float dofFocusSpeed;        // 1/seconds
    float dofCocNumerator;      // focalMm^2 / fStop * half res pixels per sensor mm
    float dofFocalMm;
    float depthA;               // reversed-Z linear depth: z = depthB / (depth + depthA)
    float depthB;
};

Texture2D<float> DepthTexture : register(t0, space0);
SamplerState DepthSampler : register(s0, space0);
StructuredBuffer<float> LumPartial : register(t1, space0);
RWStructuredBuffer<float> ExposureBuffer : register(u0, space1);

groupshared float gsLumWave[64]; // one slot per wave

float LinearDepth(float depth)
{
    return depthB / max(depth + depthA, 1e-7f);
}

[numthreads(64, 1, 1)]
void main(uint tid : SV_GroupIndex)
{
    float sum = 0.0f;
    for (uint i = tid; i < numGroups; i += 64u)
        sum += LumPartial[i];
#ifdef IS_WEB
    // no subgroups on WebGPU core: groupshared tree reduction over the 64 threads
    gsLumWave[tid] = sum;
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 32u; stride > 0u; stride >>= 1u)
    {
        if (tid < stride)
            gsLumWave[tid] += gsLumWave[tid + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid != 0u) return;
    float lumSum = gsLumWave[0];
#else
    uint laneCount = WaveGetLaneCount();
    float waveSum = WaveActiveSum(sum);
    if (WaveIsFirstLane())
        gsLumWave[tid / laneCount] = waveSum;
    GroupMemoryBarrierWithGroupSync();
    if (tid != 0u) return;
    float lumSum = 0.0f;
    for (uint w = 0u; w < 64u / laneCount; w++)
        lumSum += gsLumWave[w];
#endif

    float dt = max(deltaTime, 0.0f);
    if (autoExposureEnabled != 0u)
    {
        float current = ExposureBuffer[0];
        float avgLum  = exp2(lumSum * invPixelCount);
        float target  = clamp(targetKey / avgLum, minExposure, maxExposure);
        float blend   = 1.0f - exp(-dt * adaptSpeed);
        float newExp  = exp2(lerp(log2(max(current, 1e-4f)), log2(target), blend));
        ExposureBuffer[0] = clamp(newExp, minExposure, maxExposure);
    }

    if (dofEnabled != 0u)
    {
        float focus = dofManualFocus;
        if (dofAutoFocus != 0u)
        {
            // reversed-Z: the nearest surface has the largest depth, a thin subject in the middle wins over the background
            float d = DepthTexture.SampleLevel(DepthSampler, float2(0.5f, 0.5f), 0.0f);
            d = max(d, DepthTexture.SampleLevel(DepthSampler, float2(0.48f, 0.5f), 0.0f));
            d = max(d, DepthTexture.SampleLevel(DepthSampler, float2(0.52f, 0.5f), 0.0f));
            d = max(d, DepthTexture.SampleLevel(DepthSampler, float2(0.5f, 0.47f), 0.0f));
            d = max(d, DepthTexture.SampleLevel(DepthSampler, float2(0.5f, 0.53f), 0.0f));
            float target = clamp(LinearDepth(d), 0.1f, 2000.0f);
            float prev = ExposureBuffer[1];
            prev = (prev > 0.0f && prev < 1e6f) ? prev : target; // first frame or garbage, snap
            // log space so pulling from 2m to 200m takes as long as 200m back to 2m
            focus = exp2(lerp(log2(prev), log2(target), 1.0f - exp(-dt * dofFocusSpeed)));
        }
        focus = max(focus, dofFocalMm * 0.002f); // the lens can't focus closer than twice its focal length
        float k = dofCocNumerator / max(focus * 1000.0f - dofFocalMm, 1.0f);
        ExposureBuffer[1] = focus;
        ExposureBuffer[2] = k * focus / depthB;
        ExposureBuffer[3] = k * (focus * depthA / depthB - 1.0f);
    }
}
