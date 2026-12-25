#ifndef TEXTURE_SAMPLING_H
#define TEXTURE_SAMPLING_H

#include "CommonStructs.hlsl"

#ifndef TEXTURE_PAGE_SIZE_F
    #define TEXTURE_PAGE_SIZE_F (4096.0f / (float)(1 << SCENE_TEXTURE_MIP_SKIP)) // Graphics.h TEXTURE_PAGE_SIZE
#endif

#define TEXTURE_MIN_TILE_TEXELS 32.0f
#define TEXTURE_GRAD_SCALE 0.5f

struct TexturePageCoords
{
    float2 uv;
    float2 gradX;
    float2 gradY;
};

// Real atlas descriptors are written with flags == 0 (AddDescriptor); the built-in
// fallback descriptors (no texture bound on the material) carry a non-zero class flag.
// Callers use this to substitute a neutral value instead of sampling the empty page.
bool DescriptorBound(TextureDescriptor desc)
{
    return desc.flags == 0u;
}

float2 ClampGradientLength(float2 g, float maxLength)
{
    return g * min(1.0f, maxLength * rsqrt(max(dot(g, g), 1e-12f)));
}

TexturePageCoords ResolveTexturePageCoords(TextureDescriptor desc, float2 uv)
{
    float2 tileTexels = desc.uvScale * TEXTURE_PAGE_SIZE_F;
    float maxFootprint = max(min(tileTexels.x, tileTexels.y) / TEXTURE_MIN_TILE_TEXELS, 1.0f);

    float2 gradScale = tileTexels * TEXTURE_GRAD_SCALE;
    float2 dx = ClampGradientLength(ddx(uv) * gradScale, maxFootprint);
    float2 dy = ClampGradientLength(ddy(uv) * gradScale, maxFootprint);

    float footprint = sqrt(max(dot(dx, dx), dot(dy, dy)));
    float2 inset = min(max(footprint, 0.5f), tileTexels * 0.5f);
    float2 tilePos = clamp(frac(uv) * tileTexels, inset, tileTexels - inset);

    TexturePageCoords coords;
    coords.uv = desc.uvBias + tilePos / TEXTURE_PAGE_SIZE_F;
    coords.gradX = dx / TEXTURE_PAGE_SIZE_F;
    coords.gradY = dy / TEXTURE_PAGE_SIZE_F;
    return coords;
}

f16_4 SampleTexturePageRGBA(Texture2DArray<float4> pages, SamplerState samplerState, TextureDescriptor desc, float2 uv, f16_4 fallback)
{
    if (!DescriptorBound(desc)) return fallback;
    TexturePageCoords c = ResolveTexturePageCoords(desc, uv);
    return f16_4(pages.SampleGrad(samplerState, float3(c.uv, desc.pageIndex), c.gradX, c.gradY));
}

f16_2 SampleTexturePageRG(Texture2DArray<float2> pages, SamplerState samplerState, TextureDescriptor desc, float2 uv, f16_2 fallback)
{
    if (!DescriptorBound(desc)) return fallback;
    TexturePageCoords c = ResolveTexturePageCoords(desc, uv);
    return f16_2(pages.SampleGrad(samplerState, float3(c.uv, desc.pageIndex), c.gradX, c.gradY));
}
#endif
