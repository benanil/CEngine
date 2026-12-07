// Billboard grass that stands upright and leans to the camera seen from above, ported from the project's Unity URP grass shader.
// Drawn as one indirect multidraw with a command per visible terrain chunk. The grass
// instance stream (fp16 chunk-relative position + chunk slot index) is an instance-rate
// vertex attribute; the quad corner comes from SV_VertexID; the chunk world origin is
// fetched from a storage buffer indexed by the packed chunk slot. Alpha cutout, so it
// renders as opaque geometry into the HDR forward target.

#include "Common.hlsl"
#include "Bitpack.hlsl"
#include "Shadow/Shadow.hlsl"

#define GRASS_SHADOW_LIFT  0.3f    // meters above the root, keeps the base out of the terrain depth
#define GRASS_SHADOW_BIAS  0.0001f
#define GRASS_MAX_PUSHERS  8            // TERRAIN_GRASS_MAX_PUSHERS
#define GRASS_LEAN_START   0.5          // view steepness (sin of the angle) where blades start to lean
#define GRASS_LEAN_END     0.95         // from here up they fully face the camera
#define WIND_STRENGTH      0.15         // tip sway in meters
#define PUSH_STRENGTH      0.45
#define PUSH_FLATTEN       0.55

static const float3 kTint        = float3(0.286, 0.341, 0.153); // #495727
static const float3 kTintVariant = float3(0.386, 0.460, 0.206);

cbuffer vs_params : register(b0, space1)
{
    float4x4 uView;
    float4x4 uProj;
    float4   uCameraTime;  // xyz: camera world pos, w: time seconds (wind phase)
    float4   uGrassParams; // x: view distance, y/z: scale min/max, w: pusher count
    float4   uPushers[GRASS_MAX_PUSHERS]; // xyz world position, w radius
};

cbuffer ps_params : register(b0, space3)
{
    float4 uSunDirection; // xyz sun direction
};

// one float4 per terrain chunk slot: world origin of the chunk in meters (w unused)
struct GrassChunkInfo { float4 origin; };
// vertex stage: sampled textures come first, storage buffers after them
Texture2D<float> ShadowMap     : register(t0);
SamplerState     ShadowSampler : register(s0);
StructuredBuffer<GrassChunkInfo> Chunks : register(t1);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t2);

Texture2DArray<float4> GrassTex     : register(t0, space2);
SamplerState           GrassSampler : register(s0, space2);

struct VSInput
{
    uint2 packed   : TEXCOORD0; // .x = fp16 x | fp16 y, .y = fp16 z | (chunkIndex << 16)
    uint  vertexID : SV_VertexID;
};

struct VSOutput
{
    float4 position  : SV_Position;
    float2 uv        : TEXCOORD0;
    float  occlusion : TEXCOORD1;
    float  shadow    : TEXCOORD2;
    float3 tint      : TEXCOORD3;
    nointerpolation uint layer : TEXCOORD4;
};

float Rand1(float p)  { return frac(sin(p * 12.9898) * 43758.5453); }
float Rand2(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233))) * 43758.5453); }
float EaseOutCubic(float x) { float f = 1.0 - x; return 1.0 - f * f * f; }

// value noise, replaces the unity gnoise for the two-texture blend variation
float GNoise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = Rand2(i + float2(0.0, 0.0));
    float b = Rand2(i + float2(1.0, 0.0));
    float c = Rand2(i + float2(0.0, 1.0));
    float d = Rand2(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// the six quad corners (two triangles), local x in [-0.5,0.5], y in [0,1]
static const float2 kCorners[6] = {
    float2(-0.5, 0.0), float2(0.5, 0.0), float2(-0.5, 1.0),
    float2( 0.5, 0.0), float2(0.5, 1.0), float2(-0.5, 1.0)
};

// one filtered sun shadow lookup per vertex, interpolated over the blade. it uses an upright
// position instead of the billboard corner so the shadow does not swim with the camera
float GrassSunShadow(float3 pos, float viewDepth)
{
    ShadowCascadeBuffer cascades = sShadowCascades[0];
    uint cascade = 0u;
    if (viewDepth > cascades.splitDistances.x) cascade = 1u;
    if (viewDepth > cascades.splitDistances.y) cascade = 2u;

    float4 shadowPos = MulShadowCascade(cascades, cascade, float4(pos, 1.0));
    float3 proj = shadowPos.xyz / shadowPos.w;
    float2 uv = proj.xy * float2(0.5, -0.5) + 0.5;
    if (any(uv < 0.0) || any(uv > 1.0) || proj.z < 0.0 || proj.z > 1.0)
        return 1.0;

    uint width, height;
    ShadowMap.GetDimensions(width, height);
    float size = float(max(width >> cascade, 1u));
    return ShadowCompareBilinear(ShadowMap, ShadowSampler, uv, size, float(cascade), proj.z - GRASS_SHADOW_BIAS);
}

// tip offset from nearby characters and objects
float3 GrassPush(float3 root)
{
    float3 bend = float3(0.0, 0.0, 0.0);
    uint count = uint(uGrassParams.w);
    for (uint i = 0u; i < count; i++)
    {
        float3 away = root - uPushers[i].xyz;
        float radius = max(uPushers[i].w, 0.01);
        float len = length(away.xz);
        float force = saturate(1.0 - len / radius) * saturate(1.0 - abs(away.y) / (radius * 2.0));
        bend.xz += away.xz / max(len, 0.001) * (force * PUSH_STRENGTH);
        bend.y -= force * PUSH_FLATTEN;
    }
    return bend;
}

VSOutput vert(VSInput input)
{
    VSOutput o = (VSOutput)0;

    float2 xy = float2(UnpackHalf2(input.packed.x));
    float  z  = float(UnpackHalf(input.packed.y));
    uint chunkIndex = input.packed.y >> 16;
    float3 worldPos = Chunks[chunkIndex].origin.xyz + float3(xy.x, xy.y, z);

    // cull distant grass: collapse the whole billboard off-screen
    float dist = distance(worldPos, uCameraTime.xyz);
    if (dist > uGrassParams.x)
    {
        o.position = float4(2.0, 2.0, 2.0, 1.0);
        return o;
    }

    float2 corner = kCorners[input.vertexID];
    // corner.y is 0 at the root, 1 at the tip. flip V for sampling so the blade art (tip
    // at the top of the image, v=0) draws upright, and keep geometry on corner.y.
    float2 uv = float2(corner.x + 0.5, 1.0 - corner.y);
    float time = uCameraTime.w;
    float rnd = Rand1(worldPos.x + worldPos.z * 1.37);

    // local billboard geometry, adapted from the unity BillboardVertex
    float2 local = corner;
    local.y += step(0.55, corner.y) * Rand1(worldPos.x) * 0.23;   // tip jitter
    float scaleMul = lerp(uGrassParams.y, uGrassParams.z, EaseOutCubic(rnd));
    local *= scaleMul;
    local.x += corner.y * sin(time + worldPos.x + worldPos.z * 0.6) * WIND_STRENGTH; // wind sway, tip bends most

    float4 camPos = mul(uView, float4(worldPos, 1.0));
    float3 bent = worldPos + GrassPush(worldPos) * corner.y; // only the tip moves
    // blades stand along world up. seen from above that is edge on, so the up axis leans
    // toward the screen up as the view gets steeper
    float steepness = (uCameraTime.y - worldPos.y) / max(dist, 0.001);
    float3 worldUp = mul(uView, float4(0.0, 1.0, 0.0, 0.0)).xyz;
    float3 up = normalize(lerp(worldUp, float3(0.0, 1.0, 0.0), smoothstep(GRASS_LEAN_START, GRASS_LEAN_END, steepness)));
    float3 offset = float3(local.x, 0.0, 0.0) + up * local.y;
    o.position    = mul(uProj, mul(uView, float4(bent, 1.0)) + float4(offset, 0.0));
    o.uv          = uv;
    o.occlusion   = corner.y; // 0 root -> darker, 1 tip -> lit
    float texNoise = GNoise(worldPos.xz * 0.05);
    o.layer       = texNoise > 0.6 ? 1u : 0u;
    o.tint        = lerp(kTint, kTintVariant, smoothstep(0.6, 0.7, texNoise));
    float3 shadowSample = worldPos + float3(0.0, max(local.y, GRASS_SHADOW_LIFT), 0.0);
    o.shadow      = GrassSunShadow(shadowSample, -camPos.z);
    return o;
}

float4 frag(VSOutput i) : SV_Target0
{
    float4 tex = GrassTex.Sample(GrassSampler, float3(i.uv, float(i.layer)));
    clip(tex.a - 0.5); // discard the transparent background pixels
    float3 color = tex.rgb * i.tint;

    float NdotL = clamp(uSunDirection.y, 0.2, 1.0);
    float3 ambient = float3(0.35, 0.42, 0.50);
    float3 diffuse = float3(1.0, 0.98, 0.90) * NdotL;
    // ambient dims a little too, otherwise shadowed grass glows next to the shadowed terrain
    float3 lit = color * (ambient * lerp(0.6, 1.0, i.shadow) + diffuse * i.shadow);
    lit *= max(EaseOutCubic(i.occlusion), 0.35); // gently darken toward the root

    return float4(lit, 1.0);
}
