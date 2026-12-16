// Tree impostor: the lod 0 tree rendered from three sides into a color and a normal atlas, drawn as crossed
// planes. the desktop bakes the atlases on the gpu (Include/MeshCapture.h) when the tree or its textures changed,
// web and android load what the desktop baked
#include "TreeGenInternal.h"
#include "Include/MeshCapture.h"
#include "Include/GPUDevice.h"
#include "Include/FileSystem.h"
#include "Include/String.h"
#include "Include/Random.h"
#include "Extern/stb/stb_image.h"

#include <SDL3/SDL_filesystem.h>

#define IMPOSTOR_SUPER      4u   // per side
#define IMPOSTOR_DILATE     3u   // pixels of color around the silhouette, the mips average it in
#define IMPOSTOR_VERSION    1u   // bump when the bake itself changes, the atlases are then rendered again
#define IMPOSTOR_ALPHA_CUT  0.5f // of the leaf textures
#define IMPOSTOR_WIDTH      (TREE_IMPOSTOR_SIZE * TREE_IMPOSTOR_VIEWS)

typedef struct ImpostorFrame_
{
    f32 radius, bottom, top;
} ImpostorFrame;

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

static ImpostorFrame FrameOf(const TreePart* leaves, float3 mn, float3 mx)
{
    // furthest leaf from the trunk axis, every view direction has to fit it
    f32 radiusSqr = 1.0e-4f;
    for (u32 v = 0; v < leaves->numVertices; v++)
    {
        float3 p = leaves->positions[v];
        radiusSqr = Maxf32(radiusSqr, p.x * p.x + p.z * p.z);
    }
    return (ImpostorFrame){ Sqrtf(radiusSqr), mn.y, Maxf32(mx.y, mn.y + 0.01f) };
}

void BuildImpostor(TreePart* impostor, const TreePart* leaves, float3 mn, float3 mx)
{
    ImpostorFrame frame = FrameOf(leaves, mn, mx);
    impostor->tangents = (float3*)TreeAlloc(sizeof(float3) * impostor->maxVertices); // for the normal atlas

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
            float3 p = F3MulF(right, side * frame.radius);
            p.y = upper ? frame.top : mn.y;
            impostor->positions[first + k] = p;
            // the plane's own frame: the normal atlas holds the canopy normals in it
            impostor->normals[first + k] = ViewForward(view);
            impostor->tangents[first + k] = right;
            // half a texel inside the view, so the neighbours do not bleed in
            f32 inset = 0.5f / (f32)IMPOSTOR_WIDTH;
            f32 u = ((f32)view + (side > 0.0f ? 1.0f : 0.0f)) / (f32)TREE_IMPOSTOR_VIEWS - side * inset;
            impostor->texCoords[first + k] = (float2){ u, upper ? 0.0f : 1.0f };
            impostor->colors[first + k] = 0xFFFFFFFFu;
        }
        impostor->numVertices += 4u;
        AppendQuadIndices(impostor, first);
    }
    impostor->lodIndices[2] = 6u * TREE_IMPOSTOR_VIEWS;
}

//------------------------------------------------------------------------
// bake

static u64 HashBytes(u64 hash, const void* data, size_t size)
{
    const u8* bytes = (const u8*)data;
    size_t words = size / 4u;
    for (size_t i = 0; i < words; i++)
    {
        u32 word;
        MemCopy(&word, bytes + i * 4u, 4u);
        hash = (hash ^ word) * 0x100000001B3ull;
    }
    return hash;
}

static u64 HashFile(u64 hash, const char* path)
{
    SDL_PathInfo info = { 0 };
    SDL_GetPathInfo(path, &info);
    hash = HashBytes(hash, &info.modify_time, sizeof(info.modify_time));
    u32 name = StringToHash(path, 5381u);
    return HashBytes(hash, &name, sizeof(name));
}

static u64 HashPart(u64 hash, const TreePart* part)
{
    hash = HashBytes(hash, part->positions, sizeof(float3) * part->numVertices);
    hash = HashBytes(hash, part->normals, sizeof(float3) * part->numVertices);
    hash = HashBytes(hash, part->texCoords, sizeof(float2) * part->numVertices);
    if (part->colors) hash = HashBytes(hash, part->colors, sizeof(u32) * part->numVertices);
    return HashBytes(hash, part->indices, sizeof(u32) * part->lodIndices[0]);
}

// png with mips. transparent texels take the average visible color, so the smaller mips do not darken
static SDL_GPUTexture* LoadTexture(const char* path, bool cutout)
{
    int width = 0, height = 0, channels = 0;
    u8* pixels = stbi_load(path, &width, &height, &channels, 4);
    if (!pixels) { AX_WARN("impostor texture load failed: %s", path); return NULL; }

    if (cutout)
    {
        u64 sum[3] = { 0, 0, 0 }, count = 0;
        for (size_t i = 0; i < (size_t)width * height; i++)
        {
            if (pixels[i * 4u + 3u] < 128u) continue;
            for (u32 c = 0; c < 3u; c++) sum[c] += pixels[i * 4u + c];
            count++;
        }
        for (size_t i = 0; i < (size_t)width * height && count; i++)
        {
            if (pixels[i * 4u + 3u] >= 8u) continue;
            for (u32 c = 0; c < 3u; c++) pixels[i * 4u + c] = (u8)(sum[c] / count);
        }
    }
    SDL_GPUTexture* texture = MeshCapture_CreateTexture(pixels, (u32)width, (u32)height);
    stbi_image_free(pixels);
    return texture;
}

static CaptureDraw DrawOfPart(const TreePart* part)
{
    CaptureVertex* vertices = (CaptureVertex*)TreeAlloc(sizeof(CaptureVertex) * part->numVertices);
    for (u32 v = 0; v < part->numVertices; v++)
    {
        float3 tangent = part->tangents ? part->tangents[v] : F3Zero();
        vertices[v] = (CaptureVertex){
            .position = part->positions[v],
            .normal   = part->normals[v],
            .tangent  = { tangent.x, tangent.y, tangent.z, 1.0f },
            .uv       = part->texCoords[v],
            .color    = part->colors ? part->colors[v] | 0xFF000000u : 0xFFFFFFFFu // r: the canopy's shade
        };
    }
    return (CaptureDraw){ .vertices = vertices, .indices = part->indices, .numVertices = part->numVertices,
                          .numIndices = part->lodIndices[0], .tint = 0xFFFFFFFFu };
}

// texels further from the silhouette than the dilation reaches get the view's average, mips reach that far
static void FillEmpty(u32* atlas)
{
    for (u32 view = 0; view < TREE_IMPOSTOR_VIEWS; view++)
    {
        u64 sum[3] = { 0, 0, 0 }, count = 0;
        for (u32 y = 0; y < TREE_IMPOSTOR_SIZE; y++)
            for (u32 x = view * TREE_IMPOSTOR_SIZE; x < (view + 1u) * TREE_IMPOSTOR_SIZE; x++)
            {
                u32 texel = atlas[y * IMPOSTOR_WIDTH + x];
                if (!(texel >> 24u)) continue;
                for (u32 c = 0; c < 3u; c++) sum[c] += (texel >> (c * 8u)) & 255u;
                count++;
            }
        if (!count) continue;
        u32 average = (u32)(sum[0] / count) | (u32)(sum[1] / count) << 8u | (u32)(sum[2] / count) << 16u;
        for (u32 y = 0; y < TREE_IMPOSTOR_SIZE; y++)
            for (u32 x = view * TREE_IMPOSTOR_SIZE; x < (view + 1u) * TREE_IMPOSTOR_SIZE; x++)
                if (atlas[y * IMPOSTOR_WIDTH + x] == 0u) atlas[y * IMPOSTOR_WIDTH + x] = average;
    }
}

static bool Render(u8* color, u8* normal, const TreePart* bark, const char* barkPath, const char* barkNormalPath,
                   u32 barkTint, const TreePart* leaves, const char* leafPath, ImpostorFrame frame)
{
    SDL_GPUTexture* leafMap = LoadTexture(leafPath, true);
    SDL_GPUTexture* barkMap = bark ? LoadTexture(barkPath, false) : NULL;
    SDL_GPUTexture* barkNormal = bark ? LoadTexture(barkNormalPath, false) : NULL;

    CaptureDraw draws[2];
    u32 numDraws = 0u;
    if (bark && barkMap)
    {
        draws[numDraws] = DrawOfPart(bark);
        draws[numDraws].albedo = barkMap;
        draws[numDraws].normal = barkNormal;
        draws[numDraws++].tint = barkTint;
    }
    draws[numDraws] = DrawOfPart(leaves);
    draws[numDraws].albedo = leafMap;
    draws[numDraws++].alphaCut = IMPOSTOR_ALPHA_CUT;

    CapturePass passes[TREE_IMPOSTOR_VIEWS];
    for (u32 view = 0; view < TREE_IMPOSTOR_VIEWS; view++)
    {
        passes[view] = (CapturePass){
            .view = {
                .right      = ViewRight(view),
                .up         = F3Up(),
                .forward    = ViewForward(view),
                .center     = { 0.0f, (frame.top + frame.bottom) * 0.5f, 0.0f },
                .halfExtent = { frame.radius, (frame.top - frame.bottom) * 0.5f, frame.radius * 1.5f }
            },
            .draws = draws,
            .numDraws = numDraws
        };
    }
    CaptureJob job = {
        .passes = passes, .numPasses = TREE_IMPOSTOR_VIEWS, .width = TREE_IMPOSTOR_SIZE, .height = TREE_IMPOSTOR_SIZE,
        .superSample = IMPOSTOR_SUPER, .dilate = IMPOSTOR_DILATE, .outColor = color, .outNormal = normal
    };
    bool ok = leafMap && MeshCapture_Run(&job);

    if (leafMap) SDL_ReleaseGPUTexture(g_GPUDevice, leafMap);
    if (barkMap) SDL_ReleaseGPUTexture(g_GPUDevice, barkMap);
    if (barkNormal) SDL_ReleaseGPUTexture(g_GPUDevice, barkNormal);
    return ok;
}

void BakeImpostorTextures(SceneBundle* bundle, const char* name, const TreePart* bark, const char* barkPath,
                          const char* barkNormalPath, u32 barkTint, const TreePart* leaves, const char* leafPath,
                          float3 mn, float3 mx, TextureRef* outColor, TextureRef* outNormal)
{
    char normalName[96];
    SDL_snprintf(normalName, sizeof(normalName), "%s_n", name);

    u64 key = HashPart(0xcbf29ce484222325ull ^ IMPOSTOR_VERSION ^ (IMPOSTOR_SUPER << 8u), leaves);
    key = HashFile(key, leafPath);
    if (bark)
    {
        key = HashPart(key, bark);
        key = HashFile(HashFile(key, barkPath), barkNormalPath);
        key = HashBytes(key, &barkTint, sizeof(barkTint));
    }

    u8* color = NULL;
    u8* normal = NULL;
#ifndef BAKE_ASSETS
    if (!SceneBundle_NamedImageIsCurrent(name, IMPOSTOR_WIDTH, TREE_IMPOSTOR_SIZE, key) ||
        !SceneBundle_NamedImageIsCurrent(normalName, IMPOSTOR_WIDTH, TREE_IMPOSTOR_SIZE, key))
    {
        color = (u8*)TreeAlloc((size_t)IMPOSTOR_WIDTH * TREE_IMPOSTOR_SIZE * 4u);
        normal = (u8*)TreeAlloc((size_t)IMPOSTOR_WIDTH * TREE_IMPOSTOR_SIZE * 4u);
        if (Render(color, normal, bark, barkPath, barkNormalPath, barkTint, leaves, leafPath, FrameOf(leaves, mn, mx)))
            FillEmpty((u32*)color);
        else
        {
            AX_WARN("impostor bake failed: %s", name);
            color = normal = NULL; // an earlier atlas is used when there is one
        }
    }
#endif
    *outColor = SceneBundle_AddImageMemoryNamed(bundle, name, color, IMPOSTOR_WIDTH, TREE_IMPOSTOR_SIZE, key);
    *outNormal = SceneBundle_AddImageMemoryNamed(bundle, normalName, normal, IMPOSTOR_WIDTH, TREE_IMPOSTOR_SIZE, key);
}
