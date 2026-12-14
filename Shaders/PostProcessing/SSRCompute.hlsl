// Half res screen space reflections for the forward pass. Marches the mirror ray of the
// depth reconstructed normal (tex_hbao_normal) through this frame's prepass depth and
// fetches the hit from last frame's HDR scene (tex_scene, sky included), reprojected with
// last frame's viewProj. Output rgb = reflected radiance, a = confidence. The forward shaders
// weight it with their own fresnel and roughness, this pass knows nothing about materials.
// The same dispatch box filters the result into SSR_MIP_COUNT mips (16x16 groups, groupshared
// reduction) so the forward shaders can pick a blurrier level for rougher surfaces.
#include "../../Include/RenderLimits.h"
#ifdef IS_MOBILE
    #define SSR_STEPS 16
#else
    #define SSR_STEPS 32
#endif
#define SSR_REFINE_STEPS 4
#define SSR_MAX_RADIANCE 32.0f   // clamps fireflies from the sun disc and bright specks
#define SSR_SKY_DEPTH    0.0001f // reversed-Z: empty pixels are cleared to 0
#define SSR_NORMAL_OFFSET 0.002f // ray origin pushed off the surface by this fraction of its view depth
#if SSR_MIP_COUNT != 5
    #error "SSRCompute.hlsl writes exactly 5 mips (OutputMip0..4, WriteMip), update both with SSR_MIP_COUNT"
#endif

cbuffer SSRParams : register(b0, space2)
{
    float4x4 viewProj;
    float4x4 invViewProj;
    float4x4 prevViewProj;   // the matrix SceneHistory was rendered with
    float4   cameraPosition;
    float4   cameraForward;
    uint2    fullSize;
    uint2    halfSize;
    float2   linearize;      // view depth = x / (ndc depth + y)
    float    maxDistance;    // world meters a ray travels
    float    thickness;      // how far behind a surface a hit may land, as a fraction of its view depth
    float    edgeFade;       // uv distance to the screen border that fades out
    uint     padding;
    uint     frameIndex;
    float    intensity;
};

Texture2D<float>  DepthTexture  : register(t0, space0);
Texture2D<float4> NormalTexture : register(t1, space0);
Texture2D<float4> SceneHistory  : register(t2, space0);
SamplerState      DepthSampler     : register(s0, space0);
SamplerState      NormalSampler    : register(s1, space0);
SamplerState      HistorySampler   : register(s2, space0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip0 : register(u0, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip1 : register(u1, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip2 : register(u2, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip3 : register(u3, space1);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> OutputMip4 : register(u4, space1);

#define SSR_GROUP_SIZE (1u << (SSR_MIP_COUNT - 1u)) // one group reduces its tile down to a single last mip texel
groupshared float4 sReflection[SSR_GROUP_SIZE * SSR_GROUP_SIZE];

float LinearDepth(float ndcDepth)
{
    return linearize.x / max(ndcDepth + linearize.y, 0.000001f);
}

// xy uv, z ndc depth, w view depth. a point or direction behind the camera returns uv (-1, -1),
// which every on screen test rejects, instead of a mirrored projection
float4 ProjectToScreen(float4x4 m, float4 p)
{
    float4 clip = mul(m, p);
    if (clip.w <= 0.000001f) return float4(-1.0f, -1.0f, 0.0f, clip.w);
    float3 ndc = clip.xyz / clip.w;
    return float4(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f, ndc.z, clip.w);
}

bool OnScreen(float2 uv)
{
    return all(uv > 0.0f) && all(uv < 1.0f);
}

float3 ReconstructWorld(float2 uv, float depth)
{
    float4 w = mul(invViewProj, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
    return w.xyz / w.w;
}

float SampleDepth(float2 uv)
{
    uint2 p = min(uint2(uv * float2(fullSize)), fullSize - 1u);
    return DepthTexture.Load(int3(p, 0));
}

// one predicate for the march and the refinement: behind the surface (reversed-Z: smaller depth)
// and by less than the thickness, so the refinement converges onto a hit the march would accept
bool RayHits(float rayDepth, float sceneDepth)
{
    if (rayDepth >= sceneDepth) return false;
    float sceneLinear = LinearDepth(sceneDepth);
    return LinearDepth(rayDepth) - sceneLinear < thickness * sceneLinear;
}

float EdgeFade(float2 uv)
{
    float2 border = min(uv, 1.0f - uv);
    return saturate(min(border.x, border.y) / edgeFade);
}

// parameter along the screen segment where it leaves the 0..1 uv square
float ScreenExit(float2 start, float2 delta)
{
    float t = 1.0f;
    float2 bound = float2(delta.x > 0.0f ? 1.0f : 0.0f, delta.y > 0.0f ? 1.0f : 0.0f);
    if (abs(delta.x) > 0.000001f) t = min(t, (bound.x - start.x) / delta.x);
    if (abs(delta.y) > 0.000001f) t = min(t, (bound.y - start.y) / delta.y);
    return max(t, 0.0f);
}

// rgb radiance premultiplied by confidence, a confidence. depth: the full res depth at fp
float4 TraceReflection(uint2 pixel, uint2 fp, float depth)
{
    if (depth <= SSR_SKY_DEPTH) return float4(0.0f, 0.0f, 0.0f, 0.0f);

    float2 uv = (float2(fp) + 0.5f) / float2(fullSize);
    float3 worldPos = ReconstructWorld(uv, depth);
    float3 N = NormalTexture.Load(int3(pixel, 0)).xyz * 2.0f - 1.0f; // unit length up to rgba8 rounding
    float3 V = normalize(worldPos - cameraPosition.xyz);
    // the reconstruct faces normals toward the camera, a half res texel across an edge may not
    if (dot(N, V) >= 0.0f) return float4(0.0f, 0.0f, 0.0f, 0.0f);
    float3 R = reflect(V, N);

    // origin pushed off the surface along the normal against self intersection, scaled with distance
    float3 origin = worldPos + N * (LinearDepth(depth) * SSR_NORMAL_OFFSET);
    float4 start = ProjectToScreen(viewProj, float4(origin, 1.0f));
    if (!OnScreen(start.xy)) return float4(0.0f, 0.0f, 0.0f, 0.0f);

    // clip against the near plane: a ray coming back toward the camera stops in front of it, so the
    // end point always projects (w > 0)
    float nearDepth = LinearDepth(1.0f);
    float towardView = dot(R, cameraForward.xyz);
    float rayLength = maxDistance;
    if (towardView < 0.0f)
        rayLength = min(rayLength, (start.w - nearDepth) * 0.9f / -towardView);

    float4 end = ProjectToScreen(viewProj, float4(origin + R * rayLength, 1.0f));
    float3 delta = end.xyz - start.xyz;
    float tMax = ScreenExit(start.xy, delta.xy);
    float pixelLength = length(delta.xy * tMax * float2(fullSize));

    float3 color = float3(0.0f, 0.0f, 0.0f);
    float confidence = 0.0f;
    if (pixelLength >= 2.0f)
    {
        // interleaved gradient noise jitters the start, trading banding for noise the half res upsample softens
        float2 noisePos = float2(pixel) + float(frameIndex & 63u) * 5.588238f;
        float noise = frac(52.9829189f * frac(dot(noisePos, float2(0.06711056f, 0.00583715f))));
        float stepT = tMax / float(SSR_STEPS);
        float selfSkip = min(tMax / pixelLength, stepT); // one full res pixel, the normal offset does the rest
        float t = selfSkip + stepT * noise;
        float prevT = 0.0f;
        float hitDepth = 0.0f;
        bool hit = false;
        bool passedBehind = false; // went behind geometry thicker than the threshold: not an escape to the sky

        [loop]
        for (uint i = 0u; i < SSR_STEPS; i++)
        {
            float3 p = start.xyz + delta * t;
            hitDepth = SampleDepth(p.xy);
            if (RayHits(p.z, hitDepth))
            {
                hit = true;
                break;
            }
            passedBehind = passedBehind || p.z < hitDepth;
            prevT = t;
            t += stepT;
        }

        if (hit)
        {
            // prevT did not hit, t did: bisect with the same predicate
            float lo = prevT;
            float hi = t;
            [unroll]
            for (uint j = 0u; j < SSR_REFINE_STEPS; j++)
            {
                float mid = 0.5f * (lo + hi);
                float3 p = start.xyz + delta * mid;
                float sceneDepth = SampleDepth(p.xy);
                if (RayHits(p.z, sceneDepth))
                {
                    hi = mid;
                    hitDepth = sceneDepth;
                }
                else lo = mid;
            }
            float2 hitUV = (start.xyz + delta * hi).xy;
            float4 prev = ProjectToScreen(prevViewProj, float4(ReconstructWorld(hitUV, hitDepth), 1.0f));
            if (OnScreen(prev.xy))
            {
                color = SceneHistory.SampleLevel(HistorySampler, prev.xy, 0.0f).rgb;
                float distanceFade = 1.0f - smoothstep(0.7f, 1.0f, hi); // the far end of the ray just runs out
                confidence = EdgeFade(hitUV) * EdgeFade(prev.xy) * distanceFade;
            }
        }
        else if (!passedBehind)
        {
            // the ray escaped without going behind anything: when its direction shows sky on screen,
            // last frame has the color. directions project with w = 0, behind the camera fails OnScreen
            float4 skyNow = ProjectToScreen(viewProj, float4(R, 0.0f));
            float4 skyPrev = ProjectToScreen(prevViewProj, float4(R, 0.0f));
            if (OnScreen(skyNow.xy) && OnScreen(skyPrev.xy) && SampleDepth(skyNow.xy) <= SSR_SKY_DEPTH)
            {
                color = SceneHistory.SampleLevel(HistorySampler, skyPrev.xy, 0.0f).rgb;
                confidence = EdgeFade(skyNow.xy) * EdgeFade(skyPrev.xy);
            }
        }
    }

    color = min(color, SSR_MAX_RADIANCE);
    return float4(color * (confidence * intensity), confidence);
}

void WriteMip(uint level, uint2 p, float4 value)
{
    if (level == 1u) OutputMip1[p] = value;
    if (level == 2u) OutputMip2[p] = value;
    if (level == 3u) OutputMip3[p] = value;
    if (level == 4u) OutputMip4[p] = value;
}

[numthreads(SSR_GROUP_SIZE, SSR_GROUP_SIZE, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    // no early return: every thread takes part in the barriers below
    float4 reflection = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (tid.x < halfSize.x && tid.y < halfSize.y)
    {
        // same full res texel the normal reconstruct used for this half res pixel
        uint2 fp = min(tid.xy * 2u + 1u, fullSize - 1u);
        float depth = DepthTexture.Load(int3(fp, 0));
        reflection = TraceReflection(tid.xy, fp, depth);
        OutputMip0[tid.xy] = reflection;
    }
    sReflection[gtid.y * SSR_GROUP_SIZE + gtid.x] = reflection;
    GroupMemoryBarrierWithGroupSync();

    // 2x2 box per level, kept compact at the top left of the groupshared tile. texels past the
    // screen edge count as empty, which matches the edge fade. premultiplied, so averaging is exact
    [unroll]
    for (uint level = 1u; level < SSR_MIP_COUNT; level++)
    {
        uint size = SSR_GROUP_SIZE >> level;
        bool active = gtid.x < size && gtid.y < size;
        float4 value = float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (active)
        {
            uint i = gtid.y * 2u * SSR_GROUP_SIZE + gtid.x * 2u;
            value = (sReflection[i] + sReflection[i + 1u] +
                     sReflection[i + SSR_GROUP_SIZE] + sReflection[i + SSR_GROUP_SIZE + 1u]) * 0.25f;
        }
        GroupMemoryBarrierWithGroupSync();
        if (active)
        {
            sReflection[gtid.y * SSR_GROUP_SIZE + gtid.x] = value;
            uint2 p = gid.xy * size + gtid.xy;
            uint2 mipSize = max(halfSize >> level, uint2(1u, 1u));
            if (p.x < mipSize.x && p.y < mipSize.y) WriteMip(level, p, value);
        }
        GroupMemoryBarrierWithGroupSync();
    }
}
