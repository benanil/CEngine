// Tree impostor: the lod 0 tree rendered on the cpu from three sides into an atlas, drawn as crossed planes.
// the views are split into bands of rows that rasterize in parallel
#include "TreeGenInternal.h"
#include "Include/ParallelFor.h"
#include "Extern/stb/stb_image.h"

#define IMPOSTOR_BANDS     8u   // row bands of a view, the parallel work items with the views
#define IMPOSTOR_CAPTURE   (TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_SUPER)

typedef struct ImpostorTexture_
{
    u8* texels; // rgba8, NULL when the load failed
    s32 width, height;
} ImpostorTexture;

typedef struct ImpostorCapture_
{
    u32* color[TREE_IMPOSTOR_VIEWS]; // rgb of covered samples, alpha 255
    f32* depth[TREE_IMPOSTOR_VIEWS];
    u32  average[TREE_IMPOSTOR_VIEWS]; // color of empty texels, so mips do not bleed dark edges
    const TreePart* bark;            // NULL for a bare tree
    const TreePart* leaves;
    ImpostorTexture barkTexture, leafTexture;
    f32  barkTint[3];
    f32  radius, bottom, top;
    u32* atlas;
} ImpostorCapture;

static const f32 white[3] = { 1.0f, 1.0f, 1.0f };

static float3 ViewRight(u32 view)
{
    f32 angle = MATH_PI * (f32)view / (f32)TREE_IMPOSTOR_VIEWS;
    return (float3){ Cos(angle), 0.0f, Sin(angle) };
}

static float3 ViewForward(u32 view)
{
    f32 angle = MATH_PI * (f32)view / (f32)TREE_IMPOSTOR_VIEWS;
    return (float3){ -Sin(angle), 0.0f, Cos(angle) };
}

// textures are sampled nearest, the supersampling hides it. tint and shade are linear. only rows rowBegin..rowEnd
static void RasterTriangle(u32* color, f32* depthBuffer, s32 rowBegin, s32 rowEnd, const float3 p[3], const float2 uv[3],
                           v128f tint, const ImpostorTexture* texture)
{
    f32 area = (p[1].x - p[0].x) * (p[2].y - p[0].y) - (p[1].y - p[0].y) * (p[2].x - p[0].x);
    if (Absf32(area) < 1.0e-6f) return;
    f32 invArea = 1.0f / area;
    s32 size = (s32)IMPOSTOR_CAPTURE;
    s32 x0 = Clamps32((s32)Minf32(p[0].x, Minf32(p[1].x, p[2].x)), 0, size - 1);
    s32 x1 = Clamps32((s32)Maxf32(p[0].x, Maxf32(p[1].x, p[2].x)) + 1, 0, size - 1);
    s32 y0 = Clamps32((s32)Minf32(p[0].y, Minf32(p[1].y, p[2].y)), rowBegin, rowEnd - 1);
    s32 y1 = Clamps32((s32)Maxf32(p[0].y, Maxf32(p[1].y, p[2].y)) + 1, rowBegin, rowEnd - 1);
    if (Maxf32(p[0].y, Maxf32(p[1].y, p[2].y)) < (f32)rowBegin || Minf32(p[0].y, Minf32(p[1].y, p[2].y)) >= (f32)rowEnd) return;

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
            s32 i = y * size + x;
            v128f depth = VecFmadd(w0, VecSet1(p[0].z), VecFmadd(w1, VecSet1(p[1].z), VecMul(w2, VecSet1(p[2].z))));
            v128f inside = VecAnd(VecAnd(VecCmpGe(w0, VecZero()), VecCmpGe(w1, VecZero())), VecCmpGe(w2, VecZero()));
            inside = VecAnd(inside, VecAnd(VecCmpGe(px, VecSet1((f32)x0)), VecCmpLe(px, VecSet1((f32)x1 + 0.5f))));
            inside = VecAnd(inside, VecCmpGt(depth, VecLoad(depthBuffer + i)));
            u32 covered = (u32)VecMovemask(inside);
            if (!covered) continue;

            ALIGNSIMD f32 u[4], v[4], d[4];
            VecStore(u, VecFmadd(w0, VecSet1(uv[0].x), VecFmadd(w1, VecSet1(uv[1].x), VecMul(w2, VecSet1(uv[2].x)))));
            VecStore(v, VecFmadd(w0, VecSet1(uv[0].y), VecFmadd(w1, VecSet1(uv[1].y), VecMul(w2, VecSet1(uv[2].y)))));
            VecStore(d, depth);
            for (u32 k = 0; k < 4u; k++)
            {
                if (!(covered & (1u << k))) continue;
                f32 tu = u[k] - Floorf32(u[k]), tv = v[k] - Floorf32(v[k]);
                s32 tx = Clamps32((s32)(tu * (f32)texture->width), 0, texture->width - 1);
                s32 ty = Clamps32((s32)(tv * (f32)texture->height), 0, texture->height - 1);
                u32 raw;
                MemCopy(&raw, texture->texels + (size_t)(ty * texture->width + tx) * 4u, sizeof(raw));
                if ((raw >> 24u) < 128u) continue;

                // gamma 2 is close enough to srgb for a distant impostor
                v128f linear = UnpackColor4Uint(raw);
                linear = VecSqrt(VecClamp(VecMul(VecMul(linear, linear), tint), VecZero(), VecOne()));
                color[i + (s32)k] = PackColor4PtrToUintV(linear) | 0xFF000000u;
                depthBuffer[i + (s32)k] = d[k];
            }
        }
    }
}

static void RasterPart(const ImpostorCapture* capture, u32 view, s32 rowBegin, s32 rowEnd, const TreePart* part,
                       const ImpostorTexture* texture, const f32 tint[3])
{
    if (!texture->texels) return;
    float3 right = ViewRight(view), forward = ViewForward(view);
    f32 size = (f32)IMPOSTOR_CAPTURE;
    f32 bottom = capture->bottom, top = capture->top, radius = capture->radius;
    for (u32 i = 0; i + 2u < part->lodIndices[0]; i += 3u)
    {
        float3 p[3];
        float2 uv[3];
        f32 shade = 0.0f;
        for (u32 k = 0; k < 3u; k++)
        {
            u32 v = part->indices[i + k];
            float3 pos = part->positions[v];
            p[k].x = (F3Dot(pos, right) / (2.0f * radius) + 0.5f) * size;
            p[k].y = (top - pos.y) / (top - bottom) * size;
            p[k].z = F3Dot(pos, forward);
            uv[k] = part->texCoords[v];
            shade += part->colors ? (f32)(part->colors[v] & 0xFFu) * (1.0f / (255.0f * 3.0f)) : 1.0f / 3.0f;
        }
        v128f shaded = VecMulf(VecSetR(tint[0], tint[1], tint[2], 0.0f), shade);
        RasterTriangle(capture->color[view], capture->depth[view], rowBegin, rowEnd, p, uv, shaded, texture);
    }
}

// one work item is a band of supersampled rows of one view
static void RasterBands(u32 begin, u32 end, void* userData)
{
    const ImpostorCapture* capture = (const ImpostorCapture*)userData;
    u32 rows = IMPOSTOR_CAPTURE / IMPOSTOR_BANDS;
    for (u32 item = begin; item < end; item++)
    {
        u32 view = item / IMPOSTOR_BANDS;
        s32 rowBegin = (s32)((item % IMPOSTOR_BANDS) * rows);
        s32 rowEnd = rowBegin + (s32)rows;
        for (u32 i = (u32)rowBegin * IMPOSTOR_CAPTURE; i < (u32)rowEnd * IMPOSTOR_CAPTURE; i++)
        {
            capture->color[view][i] = 0u;
            capture->depth[view][i] = -1.0e9f;
        }
        if (capture->bark) RasterPart(capture, view, rowBegin, rowEnd, capture->bark, &capture->barkTexture, capture->barkTint);
        RasterPart(capture, view, rowBegin, rowEnd, capture->leaves, &capture->leafTexture, white);
    }
}

static u32 AverageColor(const u32* color)
{
    v128f sum = VecZero();
    u32 covered = 0u;
    for (u32 i = 0; i < IMPOSTOR_CAPTURE * IMPOSTOR_CAPTURE; i++)
    {
        if (!(color[i] >> 24u)) continue;
        sum = VecAdd(sum, UnpackColor4Uint(color[i]));
        covered++;
    }
    return PackColor4PtrToUintV(VecMulf(sum, 1.0f / (f32)Maxu32(covered, 1u))) & 0x00FFFFFFu;
}

// box filters a band of atlas rows of one view. alpha is the coverage
static void ResolveBands(u32 begin, u32 end, void* userData)
{
    const ImpostorCapture* capture = (const ImpostorCapture*)userData;
    u32 rows = TREE_IMPOSTOR_SIZE / IMPOSTOR_BANDS;
    const f32 samples = (f32)(TREE_IMPOSTOR_SUPER * TREE_IMPOSTOR_SUPER);
    for (u32 item = begin; item < end; item++)
    {
        u32 view = item / IMPOSTOR_BANDS;
        u32 rowBegin = (item % IMPOSTOR_BANDS) * rows;
        const u32* color = capture->color[view];
        for (u32 y = rowBegin; y < rowBegin + rows; y++)
        {
            for (u32 x = 0; x < TREE_IMPOSTOR_SIZE; x++)
            {
                v128f sum = VecZero();
                u32 hits = 0u;
                for (u32 k = 0; k < TREE_IMPOSTOR_SUPER * TREE_IMPOSTOR_SUPER; k++)
                {
                    u32 sx = x * TREE_IMPOSTOR_SUPER + k % TREE_IMPOSTOR_SUPER;
                    u32 sy = y * TREE_IMPOSTOR_SUPER + k / TREE_IMPOSTOR_SUPER;
                    u32 c = color[sy * IMPOSTOR_CAPTURE + sx];
                    if (!(c >> 24u)) continue;
                    sum = VecAdd(sum, UnpackColor4Uint(c));
                    hits++;
                }
                u32 texel = capture->average[view];
                if (hits)
                {
                    // rgb is the average of the covered samples, alpha the share of them
                    v128f average = VecMulf(sum, 1.0f / (f32)hits);
                    VecSetW(average, (f32)hits / samples);
                    texel = PackColor4PtrToUintV(average);
                }
                capture->atlas[y * TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS + view * TREE_IMPOSTOR_SIZE + x] = texel;
            }
        }
    }
}

static ImpostorTexture LoadTexture(const char* path)
{
    ImpostorTexture texture = { 0 };
    s32 channels = 0;
    texture.texels = stbi_load(path, &texture.width, &texture.height, &channels, 4);
    if (!texture.texels) AX_WARN("impostor texture load failed: %s", path);
    return texture;
}

void BuildImpostor(TreePart* impostor, u32* atlas, const TreePart* bark, const char* barkPath, const f32 barkTint[3],
                   const TreePart* leaves, const char* leafPath, float3 mn, float3 mx)
{
    // furthest leaf from the trunk axis, every view direction has to fit it
    f32 radiusSqr = 1.0e-4f;
    for (u32 v = 0; v < leaves->numVertices; v++)
    {
        float3 p = leaves->positions[v];
        radiusSqr = Maxf32(radiusSqr, p.x * p.x + p.z * p.z);
    }

    ImpostorCapture capture = {
        .bark   = bark,
        .leaves = leaves,
        .radius = Sqrtf(radiusSqr),
        .bottom = mn.y,
        .top    = Maxf32(mx.y, mn.y + 0.01f),
        .atlas  = atlas
    };
    for (u32 c = 0; c < 3u; c++) capture.barkTint[c] = barkTint[c];
    for (u32 view = 0; view < TREE_IMPOSTOR_VIEWS; view++)
    {
        capture.color[view] = (u32*)TreeAlloc(sizeof(u32) * IMPOSTOR_CAPTURE * IMPOSTOR_CAPTURE);
        capture.depth[view] = (f32*)TreeAlloc(sizeof(f32) * IMPOSTOR_CAPTURE * IMPOSTOR_CAPTURE);
    }
    // loaded once, the bands only read them
    if (bark) capture.barkTexture = LoadTexture(barkPath);
    capture.leafTexture = LoadTexture(leafPath);

    ParallelFor(TREE_IMPOSTOR_VIEWS * IMPOSTOR_BANDS, 1u, RasterBands, &capture);
    for (u32 view = 0; view < TREE_IMPOSTOR_VIEWS; view++) capture.average[view] = AverageColor(capture.color[view]);
    ParallelFor(TREE_IMPOSTOR_VIEWS * IMPOSTOR_BANDS, 1u, ResolveBands, &capture);

    if (capture.barkTexture.texels) stbi_image_free(capture.barkTexture.texels);
    if (capture.leafTexture.texels) stbi_image_free(capture.leafTexture.texels);

    // lod 0 and 1 draw nothing
    AppendDegenerate(impostor);
    AppendDegenerate(impostor);
    impostor->lodIndices[0] = impostor->lodIndices[1] = 3u;

    for (u32 view = 0; view < TREE_IMPOSTOR_VIEWS; view++)
    {
        float3 right = ViewRight(view);
        u32 first = impostor->numVertices;
        for (u32 k = 0; k < 4u; k++)
        {
            // 0 bottom left, 1 bottom right, 2 top right, 3 top left
            f32 side = (k == 1u || k == 2u) ? 1.0f : -1.0f;
            bool upper = k >= 2u;
            float3 p = F3MulF(right, side * capture.radius);
            p.y = upper ? capture.top : mn.y;
            impostor->positions[first + k] = p;
            // rounded like the canopy so the planes are not lit flat
            float3 rounded = F3MulF(right, side * 0.6f);
            rounded.y = upper ? 1.0f : 0.3f;
            impostor->normals[first + k] = F3NormSafe(rounded);
            // half a texel inside the view, so the neighbours do not bleed in
            f32 inset = 0.5f / (f32)(TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS);
            f32 u = ((f32)view + (side > 0.0f ? 1.0f : 0.0f)) / (f32)TREE_IMPOSTOR_VIEWS - side * inset;
            impostor->texCoords[first + k] = (float2){ u, upper ? 0.0f : 1.0f };
            impostor->colors[first + k] = 0xFFFFFFFFu;
        }
        impostor->numVertices += 4u;
        AppendQuadIndices(impostor, first);
    }
    impostor->lodIndices[2] = 6u * TREE_IMPOSTOR_VIEWS;
}
