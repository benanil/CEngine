// SPDX-FileCopyrightText: 2026 Erin Catto
// SPDX-License-Identifier: MIT
//
// XeGTAO main pass (box3d samples/shaders/post/gtao_main_pass.glsl): view normal from depth,
// Hilbert + R2 spatial noise (no TAA), slice trace against the prefiltered depth chain.
// Writes the noisy visibility / 1.5 and the packed edges for the denoiser.
#include "PostProcessing/GTAOCommon.hlsl"

Texture2D<float> ViewDepth : register(t0, space0); // 4 mips from GTAOPrefilterCompute
#ifdef IS_WEB
// r8unorm is not a core WebGPU storage format (needs texture-formats-tier1), the web texture is RGBA8_UNORM
[[vk::image_format("rgba8")]] RWTexture2D<float> OutNoisyAO : register(u0, space1);
[[vk::image_format("rgba8")]] RWTexture2D<float> OutEdges   : register(u1, space1);
#else
[[vk::image_format("r8")]] RWTexture2D<float> OutNoisyAO : register(u0, space1);
[[vk::image_format("r8")]] RWTexture2D<float> OutEdges   : register(u1, space1);
#endif

float LoadDepth(int2 p)
{
    return ViewDepth.Load(int3(clamp(p, int2(0, 0), int2(aoSize) - 1), 0));
}

// point sample of one mip with clamp addressing
float SampleDepth(float2 uv, uint mip)
{
    int2 mipSize = int2(max(aoSize >> mip, 1u));
    int2 p = clamp(int2(floor(uv * float2(mipSize))), int2(0, 0), mipSize - 1);
    return ViewDepth.Load(int3(p, mip));
}

float2 SpatialNoise(uint2 pixCoord)
{
    uint index = HilbertIndex(pixCoord.x & (XE_HILBERT_WIDTH - 1u), pixCoord.y & (XE_HILBERT_WIDTH - 1u));
    // R2 sequence, Roberts 2018
    return frac(0.5f + float(index) * float2(0.75487766624669276f, 0.56984029099805327f));
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    if (any(tid.xy >= aoSize)) return;

    int2 pixCoord = int2(tid.xy);
    float2 pixelSize = 1.0f / float2(aoSize);
    float2 screenPos = (float2(pixCoord) + 0.5f) * pixelSize;

    float centerZ = LoadDepth(pixCoord);
    float leftZ   = LoadDepth(pixCoord + int2(-1, 0));
    float rightZ  = LoadDepth(pixCoord + int2( 1, 0));
    float topZ    = LoadDepth(pixCoord + int2(0, -1));
    float bottomZ = LoadDepth(pixCoord + int2(0,  1));

    float4 edges = XeGTAO_CalculateEdges(centerZ, leftZ, rightZ, topZ, bottomZ);
    OutEdges[tid.xy] = XeGTAO_PackEdges(edges);

    if (centerZ >= XE_GTAO_SKY_DEPTH * 0.5f)
    {
        OutNoisyAO[tid.xy] = 1.0f / XE_GTAO_OCCLUSION_TERM_SCALE;
        return;
    }

    float3 normal = XeGTAO_CalculateNormal(edges,
        XeGTAO_ComputeViewspacePosition(screenPos, centerZ),
        XeGTAO_ComputeViewspacePosition(screenPos + float2(-1.0f, 0.0f) * pixelSize, leftZ),
        XeGTAO_ComputeViewspacePosition(screenPos + float2( 1.0f, 0.0f) * pixelSize, rightZ),
        XeGTAO_ComputeViewspacePosition(screenPos + float2(0.0f, -1.0f) * pixelSize, topZ),
        XeGTAO_ComputeViewspacePosition(screenPos + float2(0.0f,  1.0f) * pixelSize, bottomZ));

    // push the center slightly towards the camera against self occlusion
    float viewspaceZ = centerZ * 0.99999f;
    float3 centerPos = XeGTAO_ComputeViewspacePosition(screenPos, viewspaceZ);
    float3 viewVec = normalize(-centerPos);
    float2 noise = SpatialNoise(tid.xy);

    const float radius = effectRadius * XE_GTAO_RADIUS_MULTIPLIER;
    const float falloffRange = effectFalloffRange * radius;
    const float falloffFrom = radius * (1.0f - effectFalloffRange);
    const float falloffMul = -1.0f / falloffRange;
    const float falloffAdd = falloffFrom / falloffRange + 1.0f;
    const float pixelTooCloseThreshold = 1.3f;

    // approximate view space size of one pixel at this depth
    float pixelViewSize = viewspaceZ * ndcToViewMul.x * pixelSize.x;
    float screenspaceRadius = radius / pixelViewSize;

    // fade out for small screen radii
    float visibility = saturate((10.0f - screenspaceRadius) / 100.0f) * 0.5f;
    float minS = pixelTooCloseThreshold / screenspaceRadius;

    [loop]
    for (float slice = 0.0f; slice < sliceCount; slice += 1.0f)
    {
        float phi = (slice + noise.x) / sliceCount * XE_GTAO_PI;
        float cosPhi = cos(phi);
        float sinPhi = sin(phi);
        float2 omega = float2(cosPhi, -sinPhi) * screenspaceRadius;

        float3 directionVec = float3(cosPhi, sinPhi, 0.0f);
        float3 orthoDirectionVec = directionVec - dot(directionVec, viewVec) * viewVec;
        float3 axisVec = normalize(cross(orthoDirectionVec, viewVec));
        float3 projectedNormalVec = normal - axisVec * dot(normal, axisVec);

        float signNorm = sign(dot(orthoDirectionVec, projectedNormalVec));
        float projectedNormalVecLength = length(projectedNormalVec);
        float cosNorm = saturate(dot(projectedNormalVec, viewVec) / projectedNormalVecLength);
        float n = signNorm * XeGTAO_FastACos(cosNorm);

        const float lowHorizonCos0 = cos(n + XE_GTAO_PI_HALF);
        const float lowHorizonCos1 = cos(n - XE_GTAO_PI_HALF);
        float horizonCos0 = lowHorizonCos0;
        float horizonCos1 = lowHorizonCos1;

        [loop]
        for (float step_ = 0.0f; step_ < stepsPerSlice; step_ += 1.0f)
        {
            // R1 sequence
            float stepBaseNoise = (slice + step_ * stepsPerSlice) * 0.6180339887498948f;
            float stepNoise = frac(noise.y + stepBaseNoise);

            float s = max(0.0f, (step_ + stepNoise) / stepsPerSlice);
            s = pow(s, XE_GTAO_SAMPLE_DISTRIBUTION_POWER) + minS;

            float2 sampleOffset = s * omega;
            float mipLevel = clamp(log2(length(sampleOffset)) - XE_GTAO_DEPTH_MIP_SAMPLING_OFFSET,
                                   0.0f, float(XE_GTAO_DEPTH_MIP_LEVELS - 1u));
            uint mip = uint(mipLevel + 0.5f);
            // snap to pixel centers
            sampleOffset = round(sampleOffset) * pixelSize;

            float2 samplePos2D0 = screenPos + sampleOffset;
            float2 samplePos2D1 = screenPos - sampleOffset;
            float3 delta0 = XeGTAO_ComputeViewspacePosition(samplePos2D0, SampleDepth(samplePos2D0, mip)) - centerPos;
            float3 delta1 = XeGTAO_ComputeViewspacePosition(samplePos2D1, SampleDepth(samplePos2D1, mip)) - centerPos;

            float3 horizonVec0 = delta0 / length(delta0);
            float3 horizonVec1 = delta1 / length(delta1);

            float falloffBase0 = length(float3(delta0.xy, delta0.z * (1.0f + XE_GTAO_THIN_OCCLUDER_COMPENSATION)));
            float falloffBase1 = length(float3(delta1.xy, delta1.z * (1.0f + XE_GTAO_THIN_OCCLUDER_COMPENSATION)));
            float weight0 = saturate(falloffBase0 * falloffMul + falloffAdd);
            float weight1 = saturate(falloffBase1 * falloffMul + falloffAdd);

            float shc0 = lerp(lowHorizonCos0, dot(horizonVec0, viewVec), weight0);
            float shc1 = lerp(lowHorizonCos1, dot(horizonVec1, viewVec), weight1);
            horizonCos0 = max(horizonCos0, shc0);
            horizonCos1 = max(horizonCos1, shc1);
        }

        // slight over darkening fudge from XeGTAO
        projectedNormalVecLength = lerp(projectedNormalVecLength, 1.0f, 0.05f);

        float h0 = -XeGTAO_FastACos(horizonCos1);
        float h1 =  XeGTAO_FastACos(horizonCos0);
        float iarc0 = (cosNorm + 2.0f * h0 * sin(n) - cos(2.0f * h0 - n)) * 0.25f;
        float iarc1 = (cosNorm + 2.0f * h1 * sin(n) - cos(2.0f * h1 - n)) * 0.25f;
        visibility += projectedNormalVecLength * (iarc0 + iarc1);
    }

    visibility /= sliceCount;
    visibility = pow(max(0.0f, visibility), finalValuePower);
    visibility = max(0.03f, visibility); // disallow total occlusion

    OutNoisyAO[tid.xy] = saturate(visibility / XE_GTAO_OCCLUSION_TERM_SCALE);
}
