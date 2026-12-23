// Billboard grass that stands upright and leans to the camera seen from above, ported from the project's Unity URP grass shader.
// Drawn as one indirect multidraw with a command per visible terrain chunk. The grass
// instance stream (fp16 chunk-relative position + chunk slot index) is an instance-rate
// vertex attribute; the quad corner comes from SV_VertexID; the chunk world origin is
// fetched from a storage buffer indexed by the packed chunk slot. Alpha cutout, so it
// renders as opaque geometry into the HDR forward target.

#include "Common.hlsl"
#include "Bitpack.hlsl"
#include "NoiseHash.hlsl"
#include "CommonStructs.hlsl"
#include "Shadow/Shadow.hlsl"
#include "SubsurfaceScattering.hlsl"
#include "MeshPush.hlsl"

#define GRASS_SHADOW_LIFT  0.3f    // meters above the root, keeps the base out of the terrain depth
#define GRASS_MAX_PUSHERS  8            // TERRAIN_GRASS_MAX_PUSHERS
#define GRASS_LEAN_START   0.5          // view steepness (sin of the angle) where blades start to lean
#define GRASS_LEAN_END     0.95         // from here up they lean the most
#define GRASS_LEAN_MAX     0.5          // share of screen up at most, fully facing the camera lies flat and sinks into the ground
#define GRASS_FLATTEN_MAX  0.6          // share of the blade height a pusher may take, the tip stays above ground
#define WIND_STRENGTH      0.15         // tip sway in meters

static const float3 kTint        = float3(0.286, 0.341, 0.153); // #495727
static const float3 kTintVariant = float3(0.386, 0.460, 0.206);
static const float3 kTintDryYellow = float3(0.560, 0.455, 0.155); // mountain blades
static const float3 kTintDryBrown  = float3(0.360, 0.235, 0.105);

cbuffer vs_params : register(b0, space1)
{
    float4x4 uView;
    float4x4 uProj;
    float4   uCameraTime;  // xyz: camera world pos, w: time seconds (wind phase)
    float4   uGrassParams; // x: view distance, y/z: scale min/max, w: pusher count
    float4   uPushers[GRASS_MAX_PUSHERS]; // xyz world position, w radius
};

// vertex stage: sampled textures come first, storage buffers after them
Texture2D<float>  ShadowMap            : register(t0);
Texture2D<float4> SkyIrradiance        : register(t1); // SkyIrradianceCompute.hlsl
SamplerState      ShadowSampler        : register(s0);
SamplerState      SkyIrradianceSampler : register(s1);
#ifdef IS_MOBILE
StructuredBuffer<TerrainGrassChunkInfo> Chunks : register(t2);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t3);
StructuredBuffer<LightGPU> sLights : register(t4);
#else
// local light shadows, so lamps behind walls don't light the blades
#define VERTEX_LOCAL_SHADOWS
Texture2DArray<float> PointShadowTexture : register(t2);
Texture2DArray<float> SpotShadowTexture  : register(t3);
SamplerState          PointShadowSampler : register(s2);
SamplerState          SpotShadowSampler  : register(s3);
StructuredBuffer<TerrainGrassChunkInfo> Chunks : register(t4);
StructuredBuffer<ShadowCascadeBuffer> sShadowCascades : register(t5);
StructuredBuffer<LightGPU> sLights : register(t6);
StructuredBuffer<PointShadowMatrix> PointShadowMatrices : register(t7);
StructuredBuffer<PointShadowMatrix> SpotShadowMatrices  : register(t8);
#endif

#include "VertexLighting.hlsl"

Texture2DArray<float4> GrassTex     : register(t0, space2);
SamplerState           GrassSampler : register(s0, space2);

struct VSInput
{
    uint2 packed   : TEXCOORD0; // .x = fp16 x | fp16 y, .y = fp16 z | (chunkIndex << 16) | (dry << 31)
    uint  vertexID : SV_VertexID;
};

struct VSOutput
{
    float4 position  : SV_Position;
    float2 uv        : TEXCOORD0;
    float  occlusion : TEXCOORD1;
    float3 light     : TEXCOORD2;
    float3 tint      : TEXCOORD3;
    nointerpolation uint layer : TEXCOORD4;
};

float EaseOutCubic(float x) { float f = 1.0 - x; return 1.0 - f * f * f; }

// the four quad corners as a triangle strip (each instance restarts the strip), local x in [-0.5,0.5], y in [0,1].
// 4 vertex invocations per blade instead of 6, the whole per vertex lighting runs in each
static const float2 kCorners[4] = {
    float2(-0.5, 0.0), float2(0.5, 0.0), float2(-0.5, 1.0), float2(0.5, 1.0)
};

// tip offset from nearby characters and objects
float3 GrassPush(float3 root)
{
    float3 bend = float3(0.0, 0.0, 0.0);
    uint count = uint(uGrassParams.w);
    for (uint i = 0u; i < count; i++)
        bend += ApplyMeshPush(root, uPushers[i]);
    return bend;
}

VSOutput vert(VSInput input)
{
    VSOutput o = (VSOutput)0;

    float2 xy = float2(UnpackHalf2(input.packed.x));
    float  z  = float(UnpackHalf(input.packed.y));
    uint chunkIndex = (input.packed.y >> 16) & 0x7FFFu;
    bool dry = (input.packed.y >> 31) != 0u; // T_GRASS_DRY_BIT
    float3 worldPos = Chunks[chunkIndex].origin.xyz + float3(xy.x, xy.y, z);

    float2 corner = kCorners[input.vertexID];
    // corner.y is 0 at the root, 1 at the tip. flip V for sampling so the blade art (tip
    // at the top of the image, v=0) draws upright, and keep geometry on corner.y.
    float2 uv = float2(corner.x + 0.5, 1.0 - corner.y);
    float time = uCameraTime.w;
    float rnd = Hash11(worldPos.x + worldPos.z * 1.37);

    // local billboard geometry, adapted from the unity BillboardVertex
    float2 local = corner;
    local.y += step(0.55, corner.y) * Hash11(worldPos.x) * 0.23;   // tip jitter
    float scaleMul = lerp(uGrassParams.y, uGrassParams.z, EaseOutCubic(rnd));
    local *= scaleMul;
    local.x += corner.y * sin(time + worldPos.x + worldPos.z * 0.6) * WIND_STRENGTH; // wind sway, tip bends most

    float4 camPos = mul(uView, float4(worldPos, 1.0));
    // blades stand along world up. seen from above that is edge on, so the up axis leans
    // toward the screen up as the view gets steeper
    float dist = distance(worldPos, uCameraTime.xyz);
    float steepness = (uCameraTime.y - worldPos.y) / max(dist, 0.001);
    float3 worldUp = mul(uView, float4(0.0, 1.0, 0.0, 0.0)).xyz;
    float3 up = normalize(lerp(worldUp, float3(0.0, 1.0, 0.0), GRASS_LEAN_MAX * smoothstep(GRASS_LEAN_START, GRASS_LEAN_END, steepness)));
    float3 push = GrassPush(worldPos);
    push.y = max(push.y, -GRASS_FLATTEN_MAX * scaleMul * dot(up, worldUp));
    float3 bent = worldPos + push * corner.y; // only the tip moves
    float3 offset = float3(local.x, 0.0, 0.0) + up * local.y;
    o.position    = mul(uProj, mul(uView, float4(bent, 1.0)) + float4(offset, 0.0));
    o.uv          = uv;
    o.occlusion   = corner.y; // 0 root -> darker, 1 tip -> lit
    float texNoise = (perlin2D(worldPos.xz * 0.05, 2314u) + 1.0f) * 0.5f;
    o.layer       = texNoise > 0.6 ? 1u : 0u;
    o.tint        = lerp(kTint, kTintVariant, smoothstep(0.6, 0.7, texNoise));
    if (dry) // patches of yellow and brown, each blade a little different
        o.tint = lerp(kTintDryYellow, kTintDryBrown, smoothstep(0.35, 0.65, Noise(worldPos.xz * 0.12))) * lerp(0.85, 1.15, rnd);
    // lit per vertex at an upright position instead of the billboard corner so the light does not swim with the camera
    float3 lightSample = worldPos + float3(0.0, max(local.y, GRASS_SHADOW_LIFT), 0.0);
    float shadow  = VertexSunShadow(lightSample, -camPos.z);
    float NdotL   = clamp(uSunDirection.y, 0.2, 1.0);
    // ambient dims a little too, otherwise shadowed grass glows next to the shadowed terrain
    float3 ambient = VertexAmbientLight(float3(0.0, 1.0, 0.0)) * lerp(0.6, 1.0, shadow); // blades face every way, the sky above dominates
    float3 diffuse = float3(1.0, 0.98, 0.90) * NdotL * uSunColor.rgb * shadow;
    // blades have no normal to bend the glow with, and it grows toward the tip
    float glow = SubsurfaceScatter(uCameraTime.xyz - lightSample, normalize(uSunDirection.xyz), float3(0.0, 0.0, 0.0));
    float3 scatter = SSS_COLOR * uSunColor.rgb * (glow * corner.y * shadow * SunMoonGlow(uSunColor.w));
    if (dry) scatter *= float3(1.3, 0.8, 0.6); // dry blades don't glow green
    o.light       = ambient + diffuse + scatter + VertexLocalLights(lightSample);
    return o;
}

float4 frag(VSOutput i) : SV_Target0
{
    float2 tex = GrassTex.Sample(GrassSampler, float3(i.uv, float(i.layer))).rg; // r: gray, g: alpha
    clip(tex.g - 0.5); // discard the transparent background pixels
    float3 color = tex.r * i.tint;

    float3 lit = color * i.light;
    lit *= max(EaseOutCubic(i.occlusion), 0.35); // gently darken toward the root

    return float4(lit, 1.0);
}

// depth only redraw after the forward pass: fog, sky composite and dof read this color target, not the depth buffer
float depthFrag(VSOutput i) : SV_Target0
{
    clip(GrassTex.Sample(GrassSampler, float3(i.uv, float(i.layer))).g - 0.5);
    return i.position.z;
}
