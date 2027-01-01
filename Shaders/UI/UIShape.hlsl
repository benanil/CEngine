#include "../Bitpack.hlsl"
#include "../../Include/GPUStructs.h"
struct VSOutput
{
    float4 position : SV_Position;
    float2 local    : TEXCOORD0;
    nointerpolation float2 halfSize  : TEXCOORD1;
    nointerpolation float4 params    : TEXCOORD2;
    nointerpolation uint color       : COLOR0;
    nointerpolation uint borderColor : COLOR1;
    nointerpolation uint shape       : TEXCOORD3;
    nointerpolation float4 clip      : TEXCOORD4;
    nointerpolation uint color2      : COLOR2;
};

cbuffer ui_params : register(b0, space1)
{
    float4 ui_screen_scale;
};

StructuredBuffer<UIShape> ShapeBuffer : register(t0);

// Unified, branchless SDF for Box, Rounded Box, and Circle
float EvaluateSdf(float2 p, float2 halfSize, float radius)
{
    // Clamp radius to ensure it never exceeds the half-dimensions
    radius = min(radius, min(halfSize.x, halfSize.y));
    float2 d = abs(p) - (halfSize - radius);
    float outsideDist = length(max(d, 0.0f));
    float insideDist = min(max(d.x, d.y), 0.0f);
    return outsideDist + insideDist - radius;
}

// smooth value noise, in ui units relative to the shape so it does not swim when a panel moves
float Hash21(float2 p)
{
    uint2 q = uint2(int2(p) + 32768);
    uint n = q.x * 1597334673u ^ q.y * 3812015801u;
    n = n * (n ^ (n >> 15));
    return float(n >> 8) * (1.0f / 16777215.0f);
}

float ValueNoise(float2 p)
{
    float2 cell = floor(p);
    float2 f = p - cell;
    f = f * f * (3.0f - 2.0f * f);
    return lerp(lerp(Hash21(cell), Hash21(cell + float2(1.0f, 0.0f)), f.x),
                lerp(Hash21(cell + float2(0.0f, 1.0f)), Hash21(cell + 1.0f), f.x), f.y);
}

// effect bits are UIEffectBits of Include/UIRenderer.h
float4 ApplyEffect(uint effect, float4 fill, float4 bottom, float2 local, float2 halfSize, float sd)
{
    float fromTop = local.y + halfSize.y;
    float fromBottom = halfSize.y - local.y;
    if (effect & 1u) fill = lerp(fill, bottom, saturate(fromTop / max(halfSize.y * 2.0f, 1.0f)));
    if (effect & 128u) // fade to the right, most of it gone early. the noise hides the steps of 8 bit alpha
    {
        float t = saturate((local.x + halfSize.x) / max(halfSize.x * 2.0f, 1.0f));
        fill = lerp(fill, bottom, t * (2.0f - t));
        fill.a = saturate(fill.a + (Hash21(local * 7.0f) - 0.5f) * (1.5f / 255.0f));
    }
    if (effect & 4u) // wood grain
    {
        float warp = ValueNoise(local * float2(0.012f, 0.06f));
        float grain = sin(local.y * 0.42f + warp * 11.0f);
#ifdef IS_MOBILE
        fill.rgb *= 1.0f + grain * 0.055f; // no fiber noise, panels cover most of a phone screen
#else
        float fiber = ValueNoise(local * float2(0.06f, 0.7f));
        fill.rgb *= 1.0f + grain * 0.055f + (fiber - 0.5f) * 0.13f;
#endif
    }
    if (effect & 8u) // paper
    {
        float blotch = (ValueNoise(local * 0.035f) - 0.5f) * 0.11f;
#ifndef IS_MOBILE
        blotch += (ValueNoise(local * 0.45f) - 0.5f) * 0.08f; // fine speckle
#endif
        fill.rgb *= 1.0f + blotch;
    }
    if (effect & 32u) // gloss
        fill.rgb += 0.13f * saturate(-local.y / max(halfSize.y, 1.0f) * 3.0f);
    if (effect & 2u) // bevel
    {
        fill.rgb += 0.16f * saturate(1.0f - fromTop / 6.0f);
        fill.rgb *= 1.0f - 0.35f * saturate(1.0f - fromBottom / 7.0f);
    }
    if (effect & 16u) // inset
        fill.rgb *= (1.0f - 0.38f * saturate(1.0f - fromTop / 11.0f)) * (1.0f - 0.22f * saturate(1.0f + sd / 7.0f));
    return float4(saturate(fill.rgb), fill.a);
}

VSOutput vert(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
    UIShape shape = ShapeBuffer[instanceID];
    float2 uv = float2((vertexID == 2u || vertexID == 3u || vertexID == 5u), 
                       (vertexID == 1u || vertexID == 4u || vertexID == 5u));

    float2 halfSize = shape.rect.zw * 0.5f;
    // Padding calculation for AA/Softness expansion
    float pad = max(shape.params.y + shape.params.z, 1.0f);
    float2 expandedMin = shape.rect.xy - pad;
    float2 expandedSize = shape.rect.zw + pad * 2.0f;
    float2 pixel = expandedMin + expandedSize * uv;
    float2 center = shape.rect.xy + halfSize;
    // Compute NDC positions
    float2 clip = float2(pixel.x / ui_screen_scale.x * 2.0f - 1.0f, 1.0f - pixel.y / ui_screen_scale.y * 2.0f);

    VSOutput o;
    o.position = float4(clip, 0.0f, 1.0f);
    o.local = pixel - center;
    o.halfSize = halfSize;
    o.params = shape.params;
    o.color = shape.color;
    o.borderColor = shape.borderColor;
    o.color2 = shape.color2;
    o.shape = shape.shape;
    // clip rects are in ui units, SV_Position is in swapchain pixels, ui_screen_scale.z is the dpi scale.
    // scaled here: the web build binds the cbuffer to the vertex stage only
    o.clip = shape.clip * ui_screen_scale.z;
    return o;
}

float4 frag(VSOutput input) : SV_Target0
{
    float4 clipPixels = input.clip; // already in swapchain pixels
    if (input.position.x < clipPixels.x || input.position.y < clipPixels.y || input.position.x > clipPixels.z || input.position.y > clipPixels.w) discard;

    float radius = input.params.x;
    float border = input.params.y;
    float softness = max(input.params.z, 0.0f);
    // Unify shape type overrides branchlessly into a target radius calculation
    // shape 0 = Rect (r=0), shape 1 = Rounded Rect (r=radius), shape 2 & 3 = Circle/Max Rounded Rect
    float maxRadius = min(input.halfSize.x, input.halfSize.y);
    float targetRadius = (input.shape == 0u) ? 0.0f : ((input.shape >= 2u) ? maxRadius : radius);

    // Compute Outer Edge SDF
    float sd = EvaluateSdf(input.local, input.halfSize, targetRadius);
    // Determine screen-space antialiasing width
    float aa = max(fwidth(sd), softness);
    float fillCoverage = saturate(0.5f - sd / aa);

    // Compute Inner Edge SDF (For Border Rendering)
    // If border is 0, innerHalf matches halfSize, innerSd matches sd, and innerCoverage will be 1.0
    float2 innerHalf = max(input.halfSize - border, 0.0f);
    float innerRadius = max(targetRadius - border, 0.0f);
    float innerSd = EvaluateSdf(input.local, innerHalf, innerRadius);
    float innerCoverage = saturate(0.5f - innerSd / aa);

    // Unpack colors
    float4 fill   = UnpackColor4Uint(input.color);
    float4 stroke = UnpackColor4Uint(input.borderColor);
    uint effect = uint(input.params.w);
    if (effect != 0u) fill = ApplyEffect(effect, fill, UnpackColor4Uint(input.color2), input.local, input.halfSize, sd);
    // Mix border and background branchlessly
    // If border == 0, innerCoverage is forced to 1.0, yielding pure 'fill'
    float4 color = lerp(stroke, fill, innerCoverage);
    // Apply composite coverage and execute premultiplied alpha
    color.a *= fillCoverage;
    color.rgb *= color.a;
    return color;
}
