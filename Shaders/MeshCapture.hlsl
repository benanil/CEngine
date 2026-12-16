// offscreen orthographic render of a mesh: ui icons and tree impostors (Source/Rendering/MeshCapture.c).
// target 0: color, alpha 1 where covered. target 1: view space normal in rg (and z in b), for normal maps.
// rendered supersampled, CaptureResolve.hlsl filters it down

// view axes in model space, w: 1 / half extent of the view along it
cbuffer vs_params : register(b0, space1)
{
    float4 uRight;
    float4 uUp;
    float4 uForward; // toward the viewer
    float4 uCenter;
};

cbuffer ps_params : register(b0, space3)
{
    float4 uTint;          // rgb
    float4 uKeyDirection;  // xyz view space, w strength
    float4 uFillDirection; // xyz view space, w strength
    float4 uMode;          // x lit, y alpha cutoff, z has a normal map, w exposure
    float4 uAmbient;       // x
};

Texture2D<float4> AlbedoMap : register(t0, space2);
Texture2D<float4> NormalMap : register(t1, space2);
SamplerState      AlbedoSampler : register(s0, space2);
SamplerState      NormalSampler : register(s1, space2);

struct VSInput
{
    float3 position : POSITION0;
    float3 normal   : NORMAL;
    float4 tangent  : TANGENT0;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
};

struct VSOutput
{
    float4 position : SV_Position;
    float3 normal   : NORMAL;
    float4 tangent  : TANGENT0;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
};

float3 ToView(float3 v)
{
    return float3(dot(v, uRight.xyz), dot(v, uUp.xyz), dot(v, uForward.xyz));
}

VSOutput vert(VSInput input)
{
    float3 view = ToView(input.position - uCenter.xyz);
    VSOutput o;
    o.position = float4(view.x * uRight.w, view.y * uUp.w, 0.5f - view.z * uForward.w * 0.5f, 1.0f);
    o.normal   = ToView(input.normal);
    o.tangent  = float4(ToView(input.tangent.xyz), input.tangent.w);
    o.uv       = input.uv;
    o.color    = input.color;
    return o;
}

struct PSOutput
{
    float4 color  : SV_Target0;
    float4 normal : SV_Target1;
};

PSOutput frag(VSOutput input)
{
    float4 texel = AlbedoMap.Sample(AlbedoSampler, input.uv);
    // coverage from the top mip: alpha tested mips lose thin leaves, supersampling gives the coverage
    float alpha = AlbedoMap.SampleLevel(AlbedoSampler, input.uv, 0.0f).a;
    float4 mapped = NormalMap.Sample(NormalSampler, input.uv);
    if (alpha < uMode.y) discard;

    float3 N = normalize(input.normal);
    if (uMode.z > 0.5f)
    {
        float2 xy = mapped.rg * 2.0f - 1.0f;
        float z = sqrt(saturate(1.0f - dot(xy, xy)));
        float3 T = normalize(input.tangent.xyz - N * dot(N, input.tangent.xyz));
        float3 B = normalize(cross(N, T)) * input.tangent.w;
        N = normalize(xy.x * T + xy.y * B + z * N);
    }

    PSOutput o;
    if (uMode.x > 0.5f) // icons: lit, in the texture's color space
    {
        float3 facing = N.z < 0.0f ? -N : N; // both sides are lit
        float key  = max(dot(facing, uKeyDirection.xyz), 0.0f);
        float fill = max(dot(facing, uFillDirection.xyz), 0.0f);
        float light = (uAmbient.x + uKeyDirection.w * key + uFillDirection.w * fill) * uMode.w;
        o.color = float4(saturate(texel.rgb * uTint.rgb * input.color.rgb * light), 1.0f);
    }
    else // impostors: albedo only, the world lights it. the vertex color is the canopy's own shade
    {
        float3 linearColor = texel.rgb * texel.rgb * uTint.rgb * input.color.r;
        o.color = float4(sqrt(saturate(linearColor)), 1.0f);
    }
    // the planes are two sided and the world shader turns normals to the viewer, so z stays positive
    o.normal = float4(N.x * 0.5f + 0.5f, N.y * 0.5f + 0.5f, abs(N.z) * 0.5f + 0.5f, 1.0f);
    return o;
}
