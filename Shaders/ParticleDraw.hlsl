// camera facing billboards of the compute particle pool, one indirect draw of 6 vertices
// per live particle. the quad samples a mask from the shared r8 atlas, premultiplied alpha
// blend, the ADDITIVE flag zeroes the alpha instead. color, size and mask math is fp16,
// positions stay fp32
#include "../Include/RenderLimits.h"
#include "Common.hlsl"
#include "CommonStructs.hlsl"
#include "Shadow/Shadow.hlsl"
#include "Particles/ParticleCommon.hlsl"

#ifdef IS_MOBILE
    #define SOFT_PARTICLE 0 // no depth read per particle pixel
#else
    #define SOFT_PARTICLE 1
#endif

cbuffer vs_params : register(b0, space1)
{
    float4x4 uView;
    float4x4 uProj;
};

cbuffer ps_params : register(b0, space3)
{
    float4x4 uInvProj;
    float4   uSoft; // x: fade distance scale, 0 turns soft particles off. y: screen pixels per pixel of the cover pass
};

// vertex stage: sampled textures come first, storage buffers after them
Texture2D<float>           ShadowMap     : register(t0);
SamplerState               ShadowSampler : register(s0);
Texture2D<float4>          SkyIrradiance        : register(t1); // SkyIrradianceCompute.hlsl
SamplerState               SkyIrradianceSampler : register(s1);
StructuredBuffer<uint4>    particles : register(t2); // 3 uint4 per particle
StructuredBuffer<uint>     aliveList : register(t3);
StructuredBuffer<uint2>    atlasRects : register(t4); // u16x4 pixel rect per texture: x | y << 16, w | h << 16
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t5);
StructuredBuffer<LightGPU> sLights : register(t6);

#include "VertexLighting.hlsl"

Texture2D<float> AtlasTexture : register(t0, space2);
SamplerState     AtlasSampler : register(s0, space2);
Texture2D<float> DepthTexture : register(t1, space2); // prepass depth, reversed-Z
SamplerState     DepthSampler : register(s1, space2);

struct VSOutput
{
    float4   position : SV_Position;
    float2   uv       : TEXCOORD0;
    f16_4_io color    : TEXCOORD1;
    nointerpolation f16_io additive : TEXCOORD2;
    #if SOFT_PARTICLE == 1
    float    soft     : TEXCOORD3; // world size over which the particle fades into geometry
    #endif
};

static const f16_2 kCorners[6] = {
    f16_2(-1.0, -1.0), f16_2( 1.0, -1.0), f16_2(-1.0,  1.0),
    f16_2( 1.0, -1.0), f16_2( 1.0,  1.0), f16_2(-1.0,  1.0)
};

VSOutput vert(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
    uint index = aliveList[instanceID];
    uint base = index * 3u;
    Particle p = ParticleFromRaw(particles[base], particles[base + 1u], particles[base + 2u]);

    f16_4 velocityAge = UnpackHalf4(p.velocityAge);
    f16_4 lifeParams  = UnpackHalf4(p.lifeParams);
    f16_4 spinSize    = UnpackHalf4(uint2(p.spinSize.x, p.spinSize.y & 0xFFFFu)); // the high half of .y is the flipbook
    uint spinSize_y_raw = p.spinSize.y;

    f16 t = saturate(velocityAge.w / lifeParams.x);
    f16 size = lerp(spinSize.y, spinSize.z, t);
    f16_4 color = lerp(UnpackRGBA8(p.colorStart), UnpackRGBA8(p.colorEnd), t);

    f16_2 corner = kCorners[vertexID];
    f16_2 offset; // quad corner in view space, before the size scale
    float softSize = float(size);
    if ((p.flags & PARTICLE_FLAG_STRETCH) != 0u)
    {
        // mask x axis along the screen space velocity, longer the faster the particle moves
        float2 screenVel = mul((float3x3)uView, float3(velocityAge.xyz)).xy; // fp16 velocity into the fp32 view matrix
        float screenSpeed = length(screenVel);
        f16_2 axis = screenSpeed > 0.0001 ? f16_2(screenVel / screenSpeed) : f16_2(1.0, 0.0);
        f16 stretchLength = size + length(velocityAge.xyz) * spinSize.x;
        offset = axis * (corner.x * stretchLength) + f16_2(-axis.y, axis.x) * (corner.y * size);
        size = f16(1.0);
    }
    else
    {
        f16 angle = f16(index & 255u) * f16(0.0245437) + spinSize.x * velocityAge.w;
        f16 s, c;
        sincos(angle, s, c);
        offset = f16_2(c * corner.x - s * corner.y, s * corner.x + c * corner.y);
    }

    float4 viewPos = mul(uView, float4(p.position, 1.0));

    // additive and strongly emissive particles glow on their own, the rest (smoke, dust, debris) is lit at its center
    float3 lighting = float3(1.0, 1.0, 1.0);
    if ((p.flags & PARTICLE_FLAG_ADDITIVE) == 0u && lifeParams.w < f16(1.5))
    {
        float shadow = VertexSunShadow(p.position, -viewPos.z);
        // a puff is lit from all around: mostly the sky above, some light bounced off the ground below
        lighting = VertexAmbientLight(float3(0.0, 1.0, 0.0)) * 0.75 + VertexAmbientLight(float3(0.0, -1.0, 0.0)) * 0.25
                 + float3(0.65, 0.62, 0.55) * uSunColor.rgb * shadow
                 + VertexLocalLights(p.position);
    }
    viewPos.xy += float2(offset * size * f16(0.5)); // the fp16 offset joins the fp32 view position

    // flipbook: frame from the particle age, ids of the frames are consecutive
    uint flip = spinSize_y_raw >> 16;
    uint frames = flip & 255u;
    uint frame = 0u;
    if (frames > 1u)
    {
        f16 cycles = f16(flip >> 8) * f16(0.125);
        frame = uint(t * cycles * f16(frames));
        frame = cycles > f16(1.001) ? frame % frames : min(frame, frames - 1u);
    }

    // the quad maps onto the texture rect, image row 0 is the top of the sprite
    uint2 packedRect = atlasRects[((p.flags >> 16) & 255u) + frame];
    float2 rectPos  = float2(packedRect.x & 0xFFFFu, packedRect.x >> 16);
    float2 rectSize = float2(packedRect.y & 0xFFFFu, packedRect.y >> 16);
    float2 quad = float2(corner.x * f16(0.5) + f16(0.5), f16(0.5) - corner.y * f16(0.5));

    VSOutput o;
    o.position = mul(uProj, viewPos);
    o.uv       = (rectPos + quad * rectSize) * (1.0 / PARTICLE_ATLAS_SIZE);
    o.color    = f16_4(color.rgb * lifeParams.w * f16_3(lighting), color.a);
    o.additive = (p.flags & PARTICLE_FLAG_ADDITIVE) != 0u ? f16(1.0) : f16(0.0);
    #if SOFT_PARTICLE == 1
    o.soft     = max(softSize * 0.5, 0.05);
    #endif
    return o;
}

// view space distance of a reversed-Z depth sample at an ndc position
#if SOFT_PARTICLE == 1
float ViewDistance(float2 ndc, float depth)
{
    float4 v = mul(uInvProj, float4(ndc, depth, 1.0));
    return abs(v.z / v.w);
}
#endif

float4 frag(VSOutput i) : SV_Target0
{
    f16 mask = f16(AtlasTexture.Sample(AtlasSampler, i.uv));
    // soft particle: fade out as the quad approaches the opaque surface behind it
    #if SOFT_PARTICLE == 1
    float2 dims;
    DepthTexture.GetDimensions(dims.x, dims.y);
    float2 screenUv = i.position.xy / dims;
    float sceneDepth = DepthTexture.SampleLevel(DepthSampler, screenUv, 0.0);
    float2 ndc = float2(screenUv.x * 2.0 - 1.0, 1.0 - screenUv.y * 2.0);
    float gap = sceneDepth > 0.0 ? ViewDistance(ndc, sceneDepth) - ViewDistance(ndc, i.position.z) : 1e6;
    f16 fade = uSoft.x > 0.0 ? f16(saturate(gap / (i.soft * uSoft.x))) : f16(1.0);
    mask *= fade;
    #endif
    f16 a = f16(i.color.a) * mask;
    f16_3 rgb = f16_3(i.color.rgb) * a;
    return float4(float3(rgb), float(a * (f16(1.0) - f16(i.additive))));
}

// how much of a pixel glowing particles (flames, embers, sparks) cover, into a half size target: they write no depth,
// so the tonemap keeps the blur and the fog of what is behind off them with this
float4 coverFrag(VSOutput i) : SV_Target0
{
    if (i.additive < f16(0.5)) discard;
    float2 dims;
    DepthTexture.GetDimensions(dims.x, dims.y);
    float2 screenUv = i.position.xy * uSoft.y / dims;
    if (DepthTexture.SampleLevel(DepthSampler, screenUv, 0.0) > i.position.z) discard; // reversed-Z: behind the scene
    float mask = AtlasTexture.Sample(AtlasSampler, i.uv);
    return saturate(mask * float(i.color.a) * 2.0).xxxx;
}
