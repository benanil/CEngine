// Grass made of real blades: 3 triangles each (root pair, bend pair, tip), 1 far away and on phones (root pair, tip).
// No texture and no alpha test.
// One instance is a tuft of GRASS_BLADES_* blades, the index buffer in TerrainGrass.c picks how many of them a chunk
// draws. Drawn as one indexed indirect multidraw with a command per visible terrain chunk. Everything a blade needs
// beyond the tuft position and ground slope is hashed from the position, so both passes and rebuilds agree.
// GRASS_DEPTH_ONLY builds the vertex shader of the depth pass: same positions, none of the lighting.

#include "Common.hlsl"
#include "NoiseHash.hlsl"
#include "CommonStructs.hlsl"
#include "Shadow/Shadow.hlsl"
#include "SubsurfaceScattering.hlsl"
#include "MeshPush.hlsl"

#define GRASS_SHADOW_LIFT   0.3f  // meters above the root, keeps the base out of the terrain depth
#define GRASS_MAX_PUSHERS   8     // TERRAIN_GRASS_MAX_PUSHERS
#define GRASS_FLATTEN_MAX   0.6   // share of the blade height a pusher may take, the tip stays above ground
#define GRASS_HALF_WIDTH    0.024 // meters at the root of a full size blade
#define GRASS_BEND_T        0.55  // where along the blade the bend pair sits
#define GRASS_BEND_WIDTH    0.8   // width there relative to the root
#define GRASS_FACE_START    8.0   // meters, from here blades turn their flat side to the camera, edge on ones would flicker
#define GRASS_FACE_END      25.0
#define GRASS_FADE_START    0.75  // blades a lod drops shrink over the last quarter before its distance, so nothing pops
#define GRASS_LOD_WIDEN     0.5   // the blades that stay get wider by this share at every lod
#define WIND_STRENGTH       0.15  // tip sway in meters
#define FLUTTER_STRENGTH    0.03

static const float3 kTint        = float3(0.286, 0.341, 0.153); // #495727
static const float3 kTintVariant = float3(0.386, 0.460, 0.206);
static const float3 kTintDryYellow = float3(0.560, 0.455, 0.155); // mountain blades
static const float3 kTintDryBrown  = float3(0.360, 0.235, 0.105);

// matches GrassVSParams in TerrainGrass.c
cbuffer vs_params : register(b0, space1)
{
    float4x4 uView;
    float4x4 uProj;
    float4   uCameraTime;  // xyz: camera world pos, w: time seconds (wind phase)
    float4   uGrassParams; // x: least blade width per meter of distance, y/z: scale min/max, w: pusher count
    float4   uLodParams;   // x/y: near and mid lod distance, z: view distance, w: density 0..1
    float4   uWindDir;     // xy: direction on the ground plane
    float4   uPushers[GRASS_MAX_PUSHERS]; // xyz world position, w radius
};

#ifdef GRASS_DEPTH_ONLY
StructuredBuffer<TerrainGrassChunkInfo> Chunks : register(t0);
#else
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
#endif

struct VSInput
{
    uint2 packed   : TEXCOORD0; // GrassInstance in TerrainInternal.h
    uint  vertexID : SV_VertexID; // blade * GRASS_BLADE_VERTS + corner
};

struct VSOutput
{
    float4 position : SV_Position;
#ifndef GRASS_DEPTH_ONLY
    float3 color    : TEXCOORD0; // lit
    float  height   : TEXCOORD1; // 0 root, 1 tip
#endif
};

struct GrassVertex
{
    float3 position;
    float3 tuftPos;
    float3 root;
    float3 normal; // the blade's own, before it turns to the camera
    float  t;      // 0 root, 1 tip
    float  side;   // -1 and 1 at the edges, 0 at the tip
    float  tuftRnd;
    float  bladeRnd;
    float  variant; // 1 in the lighter patches: shorter, wider, more spread
    bool   dry;
};

static const float kBladeT[GRASS_BLADE_VERTS]     = { 0.0, 0.0, GRASS_BEND_T, GRASS_BEND_T, 1.0 };
static const float kBladeSide[GRASS_BLADE_VERTS]  = { -1.0, 1.0, -1.0, 1.0, 0.0 };
static const float kBladeWidth[GRASS_BLADE_VERTS] = { 1.0, 1.0, GRASS_BEND_WIDTH, GRASS_BEND_WIDTH, 0.0 };

float EaseOutCubic(float x) { float f = 1.0 - x; return 1.0 - f * f * f; }

uint GrassHash(uint v) // pcg
{
    uint state = v * 747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float4 HashBytes(uint h)
{
    return float4(h & 255u, (h >> 8u) & 255u, (h >> 16u) & 255u, h >> 24u) * (1.0 / 255.0);
}

// 1 up to 3/4 of the distance, 0 at its end
float FadeBefore(float dist, float end)
{
    return 1.0 - smoothstep(end * GRASS_FADE_START, end, dist);
}

// tip offset from nearby characters and objects
float3 GrassPush(float3 root)
{
    float3 bend = float3(0.0, 0.0, 0.0);
    uint count = uint(uGrassParams.w);
    for (uint i = 0u; i < count; i++)
        bend += ApplyMeshPush(root, uPushers[i]);
    return bend;
}

GrassVertex PlaceBlade(VSInput input)
{
    GrassVertex o;
    uint a = input.packed.x, b = input.packed.y;
    uint blade  = input.vertexID / GRASS_BLADE_VERTS;
    uint corner = input.vertexID % GRASS_BLADE_VERTS;
    float t = kBladeT[corner];

    float3 local = float3(a & 0xFFFu, b & 0xFFFu, (a >> 12u) & 0xFFFu) * (GRASS_CHUNK_METERS / 4095.0);
    float2 slope = float2((a >> 24u) & 0x7Fu, (b >> 12u) & 0x7Fu) * (2.0 * GRASS_SLOPE_MAX / 126.0) - GRASS_SLOPE_MAX;
    float  rank  = float((b >> 19u) & 7u) * (1.0 / 8.0); // share of the chunk's tufts in front of this one
    float3 origin = Chunks[b >> 22u].origin.xyz;
    o.dry     = (a >> 31u) != 0u;
    o.tuftPos = origin + local;

    // the slot, rank and slope stay out of the seed: they change when a chunk is placed again
    uint tuftSeed = GrassHash((a & 0xFFFFFFu) ^ uint(int(origin.x)) * 73856093u ^ uint(int(origin.z)) * 19349663u);
    float4 rnd  = HashBytes(GrassHash(tuftSeed + blade * 2u + 1u));
    float4 rnd2 = HashBytes(GrassHash(tuftSeed + blade * 2u + 2u));
    o.tuftRnd  = HashBytes(tuftSeed).x;
    o.bladeRnd = rnd.x;
    float variant = smoothstep(0.6, 0.7, perlin2D(o.tuftPos.xz * 0.05, 2314u) * 0.5 + 0.5);
    o.variant  = variant;

    // lods: a chunk is never farther than its blades, so what it stops drawing has shrunk to nothing by then
    float dist = distance(o.tuftPos, uCameraTime.xyz);
    float nearFade = FadeBefore(dist, uLodParams.x);
    float midFade  = FadeBefore(dist, uLodParams.y);
    float density  = uLodParams.w;
    float size = saturate((uLodParams.z - dist) / (uLodParams.z * 0.1 + 0.001));
    if (rank >= density * 0.5)       size *= nearFade;
    else if (rank >= density * 0.25) size *= midFade;
    float bladeFade = 1.0;
    if (blade >= GRASS_BLADES_MID)      bladeFade = nearFade;
    else if (blade >= GRASS_BLADES_FAR) bladeFade = midFade;

    // blades fan out from the tuft center at golden angle steps, their roots stay on the slope
    float angle = o.tuftRnd * 6.2831853 + float(blade) * 2.3999632 + (rnd.y - 0.5);
    float2 dir;
    sincos(angle, dir.y, dir.x);
    float2 rootOffset = dir * (sqrt((float(blade) + 0.5) / float(GRASS_BLADES_NEAR)) * GRASS_TUFT_RADIUS);
    o.root = o.tuftPos + float3(rootOffset.x, dot(rootOffset, slope), rootOffset.y);

    float scale  = lerp(uGrassParams.y, uGrassParams.z, EaseOutCubic(o.tuftRnd)) * size;
    // meadows of long grass here and there, up to three times the usual length, shorter toward their edges
    float tall   = 1.0 + 2.0 * smoothstep(0.66, 0.86, Noise(o.tuftPos.xz * 0.045 + 37.0));
    float len    = scale * tall * lerp(0.6, 1.05, rnd.z) * lerp(1.0, 0.8, variant);
    float lean   = lerp(0.15, 0.6, rnd.w) * lerp(1.0, 1.35, variant);
    float height = len * (1.0 - 0.45 * lean * lean);
    float3 tip   = float3(dir.x * lean * len, height, dir.y * lean * len);

    // wind and pushers move the tip, the curve carries it down to the root
    float sway = sin(uCameraTime.w + o.tuftPos.x + o.tuftPos.z * 0.6) * WIND_STRENGTH;
    float flutter = sin(uCameraTime.w * 3.0 + rnd2.y * 6.2831853) * FLUTTER_STRENGTH;
    tip.xz += (uWindDir.xy * (sway + flutter) + float2(-uWindDir.y, uWindDir.x) * flutter) * scale * (0.5 + 0.5 * tall); // long ones wave further
    float3 push = GrassPush(o.root) * size;
    push.y = max(push.y, -GRASS_FLATTEN_MAX * height);
    tip += push;

    // quadratic bezier from the root over a nearly upright control point
    float3 control = float3(dir.x * lean * len * 0.15, height * 0.6, dir.y * lean * len * 0.15);
    float3 center  = o.root + control * (2.0 * t * (1.0 - t)) + tip * (t * t);
    float3 tangent = control * (1.0 - t) + (tip - control) * t;

    // flat side roughly across the lean, twisted a little. far blades turn it to the camera
    float2 sideDir;
    sincos(angle + 1.5707963 + (rnd2.x - 0.5) * 1.2, sideDir.y, sideDir.x);
    float3 side = float3(sideDir.x, 0.0, sideDir.y);
    float3 normal = cross(side, tangent);
    o.normal = normal * rsqrt(max(dot(normal, normal), 1e-8));
    float3 viewSide = cross(tangent, uCameraTime.xyz - center);
    viewSide *= rsqrt(max(dot(viewSide, viewSide), 1e-8));
    if (dot(viewSide, side) < 0.0) viewSide = -viewSide;
    side = normalize(lerp(side, viewSide, 0.95 * smoothstep(GRASS_FACE_START, GRASS_FACE_END, dist)));

    float halfWidth = GRASS_HALF_WIDTH * scale * lerp(0.75, 1.15, rnd2.z) * lerp(1.0, 1.35, variant);
    halfWidth *= 1.0 + GRASS_LOD_WIDEN * (2.0 - nearFade - midFade);
    halfWidth = max(halfWidth, 0.5 * uGrassParams.x * dist * size); // thinner than a pixel flickers
    halfWidth *= kBladeWidth[corner] * bladeFade;

    o.side     = kBladeSide[corner];
    o.t        = t;
    o.position = center + side * (halfWidth * o.side);
    return o;
}

VSOutput vert(VSInput input)
{
    VSOutput o;
    GrassVertex blade = PlaceBlade(input);
    // precise: the depth pass is another build of this code and has to land on the same depth
    precise float4 clipPos = mul(uProj, mul(uView, float4(blade.position, 1.0)));
    o.position = clipPos;

#ifndef GRASS_DEPTH_ONLY
    float t = blade.t;
    float3 tint = lerp(kTint, kTintVariant, blade.variant);
    if (blade.dry) // patches of yellow and brown, each blade a little different
        tint = lerp(kTintDryYellow, kTintDryBrown, smoothstep(0.35, 0.65, Noise(blade.tuftPos.xz * 0.12))) * lerp(0.85, 1.15, blade.tuftRnd);
    // brighter toward the tip, one half of the blade darker as if folded along the midrib
    tint *= lerp(0.65, 0.94, blade.bladeRnd) * lerp(0.78, 1.0, t) * (0.97 + 0.09 * blade.side);

    // light is sampled a little above the root at least, the base sits in the terrain's own shadow depth
    float3 lightSample = blade.position;
    lightSample.y = max(lightSample.y, blade.root.y + GRASS_SHADOW_LIFT);
    float viewDepth = -mul(uView, float4(blade.root, 1.0)).z;
    float shadow  = VertexSunShadow(lightSample, viewDepth);
    float3 sunDir = normalize(uSunDirection.xyz);
    // mostly the light of the ground below, so grass and terrain match. the blade's facing only varies it
    float NdotL   = clamp(uSunDirection.y, 0.2, 1.0) * lerp(0.8, 1.2, abs(dot(blade.normal, sunDir)));
    // ambient dims a little too, otherwise shadowed grass glows next to the shadowed terrain
    float3 ambient = VertexAmbientLight(float3(0.0, 1.0, 0.0)) * lerp(0.6, 1.0, shadow) // blades face every way, the sky above dominates
                   * FoliageAmbient(sunDir.y);
    float3 diffuse = float3(1.0, 0.98, 0.90) * NdotL * uSunColor.rgb * shadow;
    // the glow grows toward the tip
    float glow = SubsurfaceScatter(uCameraTime.xyz - lightSample, sunDir, float3(0.0, 0.0, 0.0));
    float3 scatter = SSS_COLOR * uSunColor.rgb * (glow * t * shadow * SunMoonGlow(uSunColor.w));
    if (blade.dry) scatter *= float3(1.3, 0.8, 0.6); // dry blades don't glow green
    o.color  = tint * (ambient + diffuse + scatter + VertexLocalLights(lightSample));
    o.height = t;
#endif
    return o;
}

#ifndef GRASS_DEPTH_ONLY
float4 frag(VSOutput i) : SV_Target0
{
    // darken toward the root. per pixel, so the one triangle blades of the far lod match the others
    return float4(i.color * max(EaseOutCubic(i.height), 0.35), 1.0);
}
#endif

// depth only redraw after the forward pass: fog, sky composite and dof read this color target, not the depth buffer
float depthFrag(float4 position : SV_Position) : SV_Target0
{
    return position.z;
}
