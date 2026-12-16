// Tree impostor: the lod 0 tree rendered on the cpu from three sides into an atlas, drawn as crossed planes.
// the views are split into bands of rows that rasterize in parallel (Include/SoftRaster.h). cpu, not gpu: it runs
// on loader threads, the basis compressor wants the pixels, and web and android load the atlas the desktop baked
#include "TreeGenInternal.h"
#include "Include/ParallelFor.h"
#include "Include/SoftRaster.h"
#include "Extern/stb/stb_image.h"

#define IMPOSTOR_BANDS     8u   // row bands of a view, the parallel work items with the views
#define IMPOSTOR_CAPTURE   (TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_SUPER)

typedef struct ImpostorCapture_
{
    u32* color[TREE_IMPOSTOR_VIEWS]; // rgb of covered samples, alpha 255
    f32* depth[TREE_IMPOSTOR_VIEWS];
    u32  average[TREE_IMPOSTOR_VIEWS]; // color of empty texels, so mips do not bleed dark edges
    const TreePart* bark;            // NULL for a bare tree
    const TreePart* leaves;
    RasterTexture barkTexture, leafTexture; // texels NULL when the load failed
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

static RasterTarget ViewTarget(const ImpostorCapture* capture, u32 view)
{
    return (RasterTarget){ capture->color[view], capture->depth[view], IMPOSTOR_CAPTURE, IMPOSTOR_CAPTURE };
}

static void RasterPart(const ImpostorCapture* capture, u32 view, s32 rowBegin, s32 rowEnd, const TreePart* part,
                       const RasterTexture* texture, const f32 tint[3])
{
    if (!texture->texels) return;
    RasterTarget target = ViewTarget(capture, view);
    float3 right = ViewRight(view), forward = ViewForward(view);
    f32 size = (f32)IMPOSTOR_CAPTURE;
    f32 bottom = capture->bottom, top = capture->top, radius = capture->radius;
    for (u32 i = 0; i + 2u < part->lodIndices[0]; i += 3u)
    {
        RasterVertex vertices[3] = { 0 };
        f32 shade = 0.0f;
        for (u32 k = 0; k < 3u; k++)
        {
            u32 v = part->indices[i + k];
            float3 pos = part->positions[v];
            vertices[k].position.x = (F3Dot(pos, right) / (2.0f * radius) + 0.5f) * size;
            vertices[k].position.y = (top - pos.y) / (top - bottom) * size;
            vertices[k].position.z = F3Dot(pos, forward);
            vertices[k].uv = part->texCoords[v];
            shade += part->colors ? (f32)(part->colors[v] & 0xFFu) * (1.0f / (255.0f * 3.0f)) : 1.0f / 3.0f;
        }
        RasterMaterial material = {
            .tint     = VecMulf(VecSetR(tint[0], tint[1], tint[2], 0.0f), shade), // linear, like the shade
            .texture  = texture,
            .alphaCut = 128u,
            .linear   = true
        };
        Raster_Triangle(&target, rowBegin, rowEnd, vertices, &material);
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
        RasterTarget target = ViewTarget(capture, view);
        Raster_Clear(&target, (u32)rowBegin, (u32)rowEnd);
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
    for (u32 item = begin; item < end; item++)
    {
        u32 view = item / IMPOSTOR_BANDS;
        u32 rowBegin = (item % IMPOSTOR_BANDS) * rows;
        Raster_Resolve(capture->color[view], IMPOSTOR_CAPTURE, TREE_IMPOSTOR_SUPER, TREE_IMPOSTOR_SIZE, rowBegin,
                       rowBegin + rows, capture->average[view], capture->atlas + view * TREE_IMPOSTOR_SIZE,
                       TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS);
    }
}

static RasterTexture LoadTexture(const char* path)
{
    RasterTexture texture = { 0 };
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

    if (capture.barkTexture.texels) stbi_image_free((void*)capture.barkTexture.texels);
    if (capture.leafTexture.texels) stbi_image_free((void*)capture.leafTexture.texels);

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
