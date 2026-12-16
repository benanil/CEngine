// see Include/SoftRaster.h

#include "Include/SoftRaster.h"
#include "Include/Memory.h"
#include "Math/Color.h"

void Raster_Clear(const RasterTarget* target, u32 rowBegin, u32 rowEnd)
{
    for (u32 i = rowBegin * target->width; i < rowEnd * target->width; i++)
    {
        target->color[i] = 0u;
        target->depth[i] = -1.0e30f;
    }
}

// key light and fill of a normal that does not need to be unit length
static f32 LightAmount(const RasterLight* light, float3 normal)
{
    normal = F3NormSafe(normal);
    if (normal.z < 0.0f) normal = F3MulF(normal, -1.0f); // both sides are lit
    f32 key  = Maxf32(F3Dot(normal, light->keyDirection), 0.0f);
    f32 fill = Maxf32(F3Dot(normal, light->fillDirection), 0.0f);
    return light->ambient + light->key * key + light->fill * fill;
}

void Raster_Triangle(const RasterTarget* target, s32 rowBegin, s32 rowEnd, const RasterVertex vertices[3],
                     const RasterMaterial* material)
{
    float3 p[3] = { vertices[0].position, vertices[1].position, vertices[2].position };
    f32 area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[1].y - p[0].y) * (p[2].x - p[0].x);
    if (Absf32(area) < 1.0e-6f) return;
    f32 invArea = 1.0f / area;
    s32 width = (s32)target->width;
    s32 x0 = Clamps32((s32)Minf32(p[0].x, Minf32(p[1].x, p[2].x)), 0, width - 1);
    s32 x1 = Clamps32((s32)Maxf32(p[0].x, Maxf32(p[1].x, p[2].x)) + 1, 0, width - 1);
    s32 y0 = Clamps32((s32)Minf32(p[0].y, Minf32(p[1].y, p[2].y)), rowBegin, rowEnd - 1);
    s32 y1 = Clamps32((s32)Maxf32(p[0].y, Maxf32(p[1].y, p[2].y)) + 1, rowBegin, rowEnd - 1);
    if (Maxf32(p[0].y, Maxf32(p[1].y, p[2].y)) < (f32)rowBegin || Minf32(p[0].y, Minf32(p[1].y, p[2].y)) >= (f32)rowEnd) return;

    const RasterTexture* texture = material->texture;
    v128f inside0 = VecSet1(-material->edge);
    // the barycentrics are linear along a row: w = a * x + b. four samples are tested at a time, the rows of the
    // buffers are a multiple of four wide so the group never leaves its row
    f32 a0 = (p[1].y - p[2].y) * invArea, a1 = (p[2].y - p[0].y) * invArea;
    v128f lane = VecSetR(0.5f, 1.5f, 2.5f, 3.5f);
    s32 xStart = x0 & ~3;
    for (s32 y = y0; y <= y1; y++)
    {
        f32 py = (f32)y + 0.5f;
        f32 b0 = (p[1].x * (p[2].y - py) - (p[1].y - py) * p[2].x) * invArea;
        f32 b1 = (p[2].x * (p[0].y - py) - (p[2].y - py) * p[0].x) * invArea;
        for (s32 x = xStart; x <= x1; x += 4)
        {
            v128f px = VecAddf(lane, (f32)x);
            v128f w0 = VecFmadd(px, VecSet1(a0), VecSet1(b0));
            v128f w1 = VecFmadd(px, VecSet1(a1), VecSet1(b1));
            v128f w2 = VecSub(VecSub(VecOne(), w0), w1);
            s32 i = y * width + x;
            v128f depth = VecFmadd(w0, VecSet1(p[0].z), VecFmadd(w1, VecSet1(p[1].z), VecMul(w2, VecSet1(p[2].z))));
            v128f inside = VecAnd(VecAnd(VecCmpGe(w0, inside0), VecCmpGe(w1, inside0)), VecCmpGe(w2, inside0));
            inside = VecAnd(inside, VecAnd(VecCmpGe(px, VecSet1((f32)x0)), VecCmpLe(px, VecSet1((f32)x1 + 0.5f))));
            inside = VecAnd(inside, VecCmpGt(depth, VecLoad(target->depth + i)));
            u32 covered = (u32)VecMovemask(inside);
            if (!covered) continue;

            ALIGNSIMD f32 u[4], v[4], d[4], l0[4], l1[4];
            VecStore(u, VecFmadd(w0, VecSet1(vertices[0].uv.x), VecFmadd(w1, VecSet1(vertices[1].uv.x), VecMul(w2, VecSet1(vertices[2].uv.x)))));
            VecStore(v, VecFmadd(w0, VecSet1(vertices[0].uv.y), VecFmadd(w1, VecSet1(vertices[1].uv.y), VecMul(w2, VecSet1(vertices[2].uv.y)))));
            VecStore(d, depth);
            VecStore(l0, w0);
            VecStore(l1, w1);
            for (u32 k = 0; k < 4u; k++)
            {
                if (!(covered & (1u << k))) continue;
                v128f color = material->tint;
                if (texture)
                {
                    f32 tu = u[k] - Floorf32(u[k]), tv = v[k] - Floorf32(v[k]);
                    s32 tx = Clamps32((s32)(tu * (f32)texture->width), 0, texture->width - 1);
                    s32 ty = Clamps32((s32)(tv * (f32)texture->height), 0, texture->height - 1);
                    u32 raw;
                    MemCopy(&raw, texture->texels + (size_t)(ty * texture->width + tx) * 4u, sizeof(raw));
                    if ((raw >> 24u) < material->alphaCut) continue;

                    v128f texel = UnpackColor4Uint(raw);
                    // gamma 2 is close enough to srgb for something seen from far away
                    if (material->linear) texel = VecMul(texel, texel);
                    color = VecMul(texel, color);
                }
                if (material->light)
                {
                    f32 w2k = 1.0f - l0[k] - l1[k];
                    float3 normal = F3Add(F3Add(F3MulF(vertices[0].normal, l0[k]), F3MulF(vertices[1].normal, l1[k])),
                                          F3MulF(vertices[2].normal, w2k));
                    color = VecMulf(color, LightAmount(material->light, normal));
                }
                color = VecClamp(color, VecZero(), VecOne());
                if (material->linear) color = VecSqrt(color);
                target->color[i + (s32)k] = PackColor4PtrToUintV(color) | 0xFF000000u;
                target->depth[i + (s32)k] = d[k];
            }
        }
    }
}

void Raster_Resolve(const u32* color, u32 colorStride, u32 super, u32 width, u32 rowBegin, u32 rowEnd, u32 empty,
                    u32* out, u32 outStride)
{
    const f32 samples = (f32)(super * super);
    for (u32 y = rowBegin; y < rowEnd; y++)
    {
        for (u32 x = 0; x < width; x++)
        {
            v128f sum = VecZero();
            u32 hits = 0u;
            for (u32 k = 0; k < super * super; k++)
            {
                u32 c = color[(y * super + k / super) * colorStride + x * super + k % super];
                if (!(c >> 24u)) continue;
                sum = VecAdd(sum, UnpackColor4Uint(c));
                hits++;
            }
            u32 texel = empty;
            if (hits)
            {
                v128f average = VecMulf(sum, 1.0f / (f32)hits);
                VecSetW(average, (f32)hits / samples);
                texel = PackColor4PtrToUintV(average);
            }
            out[y * outStride + x] = texel;
        }
    }
}
