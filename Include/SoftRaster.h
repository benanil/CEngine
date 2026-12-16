#ifndef SOFT_RASTER_H
#define SOFT_RASTER_H

#include "Common.h"
#include "Math/Vector.h"

// the cpu triangle rasterizer of the engine: tree impostors (TreeImpostor.c) and ui icons (IconRaster.c).
// draws supersampled into a color and depth buffer, Raster_Resolve filters that down with the coverage as alpha.
// no gpu and no allocations, any thread may use it, and triangles of different row ranges do not touch each other

typedef struct RasterTarget_
{
    u32* color;         // rgba8, 0: nothing drawn
    f32* depth;         // bigger is closer
    u32  width, height; // width is a multiple of 4
} RasterTarget;

typedef struct RasterTexture_
{
    const u8* texels;   // rgba8, sampled nearest and repeating
    s32 width, height;
} RasterTexture;

// ambient plus two directional lights in view space, normals facing away are turned toward the viewer
typedef struct RasterLight_
{
    float3 keyDirection, fillDirection;
    f32 ambient, key, fill;
} RasterLight;

typedef struct RasterMaterial_
{
    v128f tint;                   // rgb, multiplies the texel
    const RasterTexture* texture; // NULL: tint only
    const RasterLight* light;     // NULL: unlit
    u32  alphaCut;                // texels with a lower alpha are holes
    bool linear;                  // texels are squared before the tint and the result rooted back (gamma 2)
    f32  edge;                    // barycentric tolerance, above 0 closes hairline gaps between triangles
} RasterMaterial;

typedef struct RasterVertex_
{
    float3 position; // x, y in pixels with y down, z: depth
    float3 normal;   // view space, only read with a light
    float2 uv;
} RasterVertex;

void Raster_Clear(const RasterTarget* target, u32 rowBegin, u32 rowEnd);
// either winding, only rows [rowBegin, rowEnd) are written
void Raster_Triangle(const RasterTarget* target, s32 rowBegin, s32 rowEnd, const RasterVertex vertices[3],
                     const RasterMaterial* material);
// box filters super x super samples into one pixel of rows [rowBegin, rowEnd) of the output: rgb is the average
// of the covered samples, alpha the share of them. a pixel with none becomes empty
void Raster_Resolve(const u32* color, u32 colorStride, u32 super, u32 width, u32 rowBegin, u32 rowEnd, u32 empty,
                    u32* out, u32 outStride);

#endif // SOFT_RASTER_H
