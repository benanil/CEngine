// frames a model for Include/MeshCapture.h and owns the icon atlas, see Include/IconRender.h

#include "Include/IconRender.h"
#include "Include/MeshCapture.h"
#include "Include/Graphics.h"
#include "Include/GPUDevice.h"
#include "Include/UIRenderer.h"
#include "Include/GLTFParser.h"
#include "Include/BasisBinding.h"
#include "Include/ImageBake.h"
#include "Include/FileSystem.h"
#include "Include/String.h"
#include "Include/Random.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Half.h"

#define ICON_MAX_DRAWS    32u
#define ICON_MAX_TEXTURES 32u
#define ICON_TEXTURE_SIZE 512    // texture mip the icons sample, at least this wide
#define ICON_FIRST_MIP    3u
#define ICON_MARGIN       0.07f  // of the icon, on every side
#define ICON_ATLAS_SIZE   (ICON_SIZE * ICON_ATLAS_COLUMNS)
#define ICON_CELLS        (ICON_ATLAS_COLUMNS * ICON_ATLAS_COLUMNS)
#define ICON_BASIS_DIR    "Cache/RuntimeImages/Basis" // of runtime built bundles, SceneBundleAuthoring.c

typedef struct IconTexture_
{
    u64             key;
    SDL_GPUTexture* texture;
} IconTexture;

static Texture     gAtlas;
static UIImageData gImages[ICON_CELLS];
static IconTexture gTextures[ICON_MAX_TEXTURES];
static u32         gNextTexture;

// a mip of an image from the .basis next to the model or in the runtime cache. type: 0 albedo, 1 normal map.
// NULL when there is none. kept for the icons that share it
static SDL_GPUTexture* LoadImage(const char* bundlePath, const char* imagePath, int type)
{
    char path[2048], name[512];
    if (!imagePath || !imagePath[0]) return NULL;

    GetBaseDir(bundlePath, path);
    GetFileNameNoExt(imagePath, name);
    SDL_strlcat(path, name, sizeof(path));
    SDL_strlcat(path, BASIS_EXT_RUNTIME, sizeof(path));
    if (!FileExist(path) && (!SharedBasisImagePath(imagePath, type, ICON_BASIS_DIR, path) || !FileExist(path)))
    {
        AX_WARN("icon texture not found: %s", imagePath);
        return NULL;
    }

    u64 key = StringToHash(path, 5381u) | 1ull;
    for (u32 i = 0; i < ICON_MAX_TEXTURES; i++)
        if (gTextures[i].key == key) return gTextures[i].texture;

    u64 size = FileSize(path);
    char* file = size ? (char*)SDL_malloc(size) : NULL;
    if (!file || !ReadAllFile(path, file, size))
    {
        AX_WARN("icon texture read failed: %s", path);
        SDL_free(file);
        return NULL;
    }

    u8* pixels = NULL;
    int width = 0, height = 0;
    for (s32 level = ICON_FIRST_MIP; level >= 0; level--)
    {
        int w = 0, h = 0;
        u8* decoded = (u8*)BasisuDecodeLevelRGBA(file, size, 0u, (u32)level, &w, &h);
        if (!decoded) continue; // the file has fewer mips
        if (pixels) DeAllocTLSF(pixels);
        pixels = decoded;
        width = w;
        height = h;
        if (w >= ICON_TEXTURE_SIZE) break;
    }
    SDL_free(file);
    if (!pixels) { AX_WARN("icon texture decode failed: %s", path); return NULL; }

    IconTexture* slot = &gTextures[gNextTexture++ % ICON_MAX_TEXTURES];
    if (slot->texture) SDL_ReleaseGPUTexture(g_GPUDevice, slot->texture);
    slot->texture = MeshCapture_CreateTexture(pixels, (u32)width, (u32)height);
    slot->key = key;
    DeAllocTLSF(pixels);
    return slot->texture;
}

static u32 MultiplyColor(u32 a, u32 b)
{
    u32 result = 0u;
    for (u32 shift = 0u; shift < 32u; shift += 8u)
        result |= ((((a >> shift) & 255u) * ((b >> shift) & 255u) + 127u) / 255u) << shift;
    return result;
}

//------------------------------------------------------------------------
// camera

// turns the two axes so that the model rotates by the angle in their plane
static void RotateRows(float3* a, float3* b, f32 degrees)
{
    f32 s = Sin(degrees * MATH_DegToRad), c = Cos(degrees * MATH_DegToRad);
    float3 oldA = *a, oldB = *b;
    *a = F3Sub(F3MulF(oldA, c), F3MulF(oldB, s));
    *b = F3Add(F3MulF(oldA, s), F3MulF(oldB, c));
}

// a square view around everything the draws hold
static CaptureView FitView(const CaptureDraw* draws, u32 numDraws, const IconView* view)
{
    CaptureView out;
    out.up      = F3NormSafe(view->up);
    out.forward = F3NormSafe(view->face);
    out.right   = F3NormSafe(F3Cross(out.up, out.forward));
    RotateRows(&out.forward, &out.right, view->yaw);  // turn about the vertical
    RotateRows(&out.up, &out.forward, view->pitch);   // top toward the viewer
    RotateRows(&out.right, &out.up, -view->roll);     // lean

    float3 lo = { 1.0e9f, 1.0e9f, 1.0e9f }, hi = { -1.0e9f, -1.0e9f, -1.0e9f };
    for (u32 d = 0; d < numDraws; d++)
    {
        for (u32 i = 0; i < draws[d].numIndices; i++)
        {
            float3 p = draws[d].vertices[draws[d].indices[i]].position;
            float3 v = { F3Dot(out.right, p), F3Dot(out.up, p), F3Dot(out.forward, p) };
            lo = (float3){ Minf32(lo.x, v.x), Minf32(lo.y, v.y), Minf32(lo.z, v.z) };
            hi = (float3){ Maxf32(hi.x, v.x), Maxf32(hi.y, v.y), Maxf32(hi.z, v.z) };
        }
    }
    float3 middle = F3MulF(F3Add(lo, hi), 0.5f);
    out.center = F3Add(F3Add(F3MulF(out.right, middle.x), F3MulF(out.up, middle.y)), F3MulF(out.forward, middle.z));
    f32 half = Maxf32(Maxf32(hi.x - lo.x, hi.y - lo.y), 1.0e-6f) * 0.5f / (1.0f - 2.0f * ICON_MARGIN);
    out.halfExtent = (float3){ half, half, (hi.z - lo.z) * 0.51f + 1.0e-3f };
    return out;
}

//------------------------------------------------------------------------
// atlas

static bool EnsureAtlas(void)
{
    if (gAtlas.handle) return true;
    gAtlas = rCreateTexture(ICON_ATLAS_SIZE, ICON_ATLAS_SIZE, NULL, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                            TexFlags_MipMap, TEX_SAMPLER | TEX_COLOR_TARGET, "ItemIconAtlas");
    if (!gAtlas.handle) { AX_WARN("icon atlas creation failed"); return false; }

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GPUColorTargetInfo color = { .texture = gAtlas.handle, .load_op = SDL_GPU_LOADOP_CLEAR,
                                     .store_op = SDL_GPU_STOREOP_STORE };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &color, 1, NULL));
    SDL_SubmitGPUCommandBuffer(cmd);
    return true;
}

static bool DrawCell(u32 cell, const CaptureDraw* draws, u32 numDraws, const IconView* view, f32 exposure)
{
    if (cell >= ICON_CELLS) { AX_WARN("icon cell out of range: %u", cell); return false; }
    if (!numDraws || !EnsureAtlas()) return false;

    u32 x = cell % ICON_ATLAS_COLUMNS, y = cell / ICON_ATLAS_COLUMNS;
    CapturePass pass = { FitView(draws, numDraws, view), draws, numDraws };
    CaptureJob job = {
        .passes = &pass, .numPasses = 1u, .width = ICON_SIZE, .height = ICON_SIZE, .superSample = ICON_SUPERSAMPLE,
        .dilate = 2u, .lit = true, .exposure = exposure,
        .target = gAtlas.handle, .targetX = x * ICON_SIZE, .targetY = y * ICON_SIZE
    };
    if (!MeshCapture_Run(&job)) return false;

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GenerateMipmapsForGPUTexture(cmd, gAtlas.handle);
    SDL_SubmitGPUCommandBuffer(cmd);

    const f32 step = 1.0f / (f32)ICON_ATLAS_COLUMNS;
    gImages[cell] = (UIImageData){ .texture = gAtlas.handle, .uv = { (f32)x * step, (f32)y * step, step, step } };
    return true;
}

static void FreeDraws(const CaptureDraw* draws, u32 numDraws)
{
    for (u32 i = 0; i < numDraws; i++)
    {
        DeAllocTLSF((void*)draws[i].vertices);
        DeAllocTLSF((void*)draws[i].indices);
    }
}

bool IconAtlas_DrawParts(u32 cell, const IconPart* parts, u32 numParts, const IconView* view)
{
    CaptureDraw draws[ICON_MAX_DRAWS];
    u32 numDraws = 0u;
    for (u32 p = 0; p < numParts && numDraws < ICON_MAX_DRAWS; p++)
    {
        const IconPart* part = &parts[p];
        if (!part->numIndices) continue;
        // the parts share their vertex array, copy the range this one uses
        u32 first = part->indices[0], last = first;
        for (u32 i = 1; i < part->numIndices; i++)
        {
            first = Minu32(first, part->indices[i]);
            last = Maxu32(last, part->indices[i]);
        }
        u32 numVertices = last - first + 1u;
        CaptureVertex* vertices = (CaptureVertex*)AllocTLSF(sizeof(CaptureVertex) * numVertices);
        u32* indices = (u32*)AllocTLSF(sizeof(u32) * part->numIndices);
        for (u32 v = 0; v < numVertices; v++)
        {
            const IconVertex* source = &part->vertices[first + v];
            vertices[v] = (CaptureVertex){ .position = source->position, .normal = source->normal,
                                           .uv = source->uv, .color = 0xFFFFFFFFu };
        }
        for (u32 i = 0; i < part->numIndices; i++) indices[i] = part->indices[i] - first;
        draws[numDraws++] = (CaptureDraw){ .vertices = vertices, .indices = indices, .numVertices = numVertices,
                                           .numIndices = part->numIndices, .tint = part->color };
    }
    bool drawn = DrawCell(cell, draws, numDraws, view, 1.0f);
    FreeDraws(draws, numDraws);
    return drawn;
}

// area weighted normals, and tangents along u for the normal map
static void BuildFrames(CaptureVertex* vertices, u32 numVertices, const u32* indices, u32 numIndices)
{
    float3* bitangents = (float3*)AllocTLSF(sizeof(float3) * numVertices);
    for (u32 v = 0; v < numVertices; v++)
    {
        vertices[v].normal = F3Zero();
        bitangents[v] = F3Zero();
        MemsetZero(vertices[v].tangent, sizeof(vertices[v].tangent));
    }
    for (u32 i = 0; i + 2u < numIndices; i += 3u)
    {
        CaptureVertex* a = &vertices[indices[i]];
        CaptureVertex* b = &vertices[indices[i + 1u]];
        CaptureVertex* c = &vertices[indices[i + 2u]];
        float3 e1 = F3Sub(b->position, a->position), e2 = F3Sub(c->position, a->position);
        float3 face = F3Cross(e1, e2);
        f32 du1 = b->uv.x - a->uv.x, dv1 = b->uv.y - a->uv.y, du2 = c->uv.x - a->uv.x, dv2 = c->uv.y - a->uv.y;
        f32 det = du1 * dv2 - du2 * dv1;
        float3 tangent = F3Zero(), bitangent = F3Zero();
        if (Absf32(det) > 1.0e-12f)
        {
            f32 sign = det < 0.0f ? -1.0f : 1.0f;
            tangent = F3MulF(F3Sub(F3MulF(e1, dv2), F3MulF(e2, dv1)), sign);
            bitangent = F3MulF(F3Sub(F3MulF(e2, du1), F3MulF(e1, du2)), sign);
        }
        CaptureVertex* corners[3] = { a, b, c };
        for (u32 k = 0; k < 3u; k++)
        {
            corners[k]->normal = F3Add(corners[k]->normal, face);
            corners[k]->tangent[0] += tangent.x;
            corners[k]->tangent[1] += tangent.y;
            corners[k]->tangent[2] += tangent.z;
            bitangents[indices[i + k]] = F3Add(bitangents[indices[i + k]], bitangent);
        }
    }
    for (u32 v = 0; v < numVertices; v++)
    {
        float3 tangent = { vertices[v].tangent[0], vertices[v].tangent[1], vertices[v].tangent[2] };
        // the green channel points against v
        float3 across = F3Cross(vertices[v].normal, tangent);
        vertices[v].tangent[3] = F3Dot(across, bitangents[v]) > 0.0f ? -1.0f : 1.0f;
    }
    DeAllocTLSF(bitangents);
}

// lod 0 of a surface primitive out of the geometry heap mirror
static bool DecodePrimitive(const APrimitive* primitive, float3 offset, CaptureDraw* draw)
{
    u32 numVertices = (u32)primitive->numVertices;
    u32 numIndices = (u32)primitive->lodNumIndices[0];
    const AVertex* source = (const AVertex*)primitive->vertices;
    if (!source || !numVertices || !numIndices) return false;

    CaptureVertex* vertices = (CaptureVertex*)AllocTLSF(sizeof(CaptureVertex) * numVertices);
    u32* indices = (u32*)AllocTLSF(sizeof(u32) * numIndices);
    float3 min = { primitive->min[0], primitive->min[1], primitive->min[2] };
    float3 extent = { primitive->max[0] - min.x, primitive->max[1] - min.y, primitive->max[2] - min.z };
    const f32 unorm = 1.0f / 65535.0f;

    for (u32 v = 0; v < numVertices; v++)
    {
        u64 packed = source[v].position;
        vertices[v].position = (float3){
            offset.x + min.x + extent.x * (f32)(packed & 0xFFFFu) * unorm,
            offset.y + min.y + extent.y * (f32)((packed >> 16u) & 0xFFFFu) * unorm,
            offset.z + min.z + extent.z * (f32)((packed >> 32u) & 0xFFFFu) * unorm
        };
        Half2ToFloat2(&vertices[v].uv.x, source[v].texCoord);
        // the vertex color the model was painted with: rgb 5 bits each (white when it has none), see MeshBake.c
        u32 painted = (u32)(packed >> 48u);
        u32 r = ((painted & 31u) * 255u + 15u) / 31u, g = (((painted >> 5u) & 31u) * 255u + 15u) / 31u;
        u32 b = (((painted >> 10u) & 31u) * 255u + 15u) / 31u;
        vertices[v].color = 0xFF000000u | (b << 16u) | (g << 8u) | r;
    }

    u32 base = (u32)(source - gGFX.SurfaceVertexBuffer);
    const u32* bundleIndices = gGFX.IndexBuffer + primitive->lodIndexOffset[0];
    for (u32 i = 0; i < numIndices; i++)
    {
        u32 index = bundleIndices[i] - base;
        indices[i] = index < numVertices ? index : 0u;
    }
    BuildFrames(vertices, numVertices, indices, numIndices);

    draw->vertices = vertices;
    draw->indices = indices;
    draw->numVertices = numVertices;
    draw->numIndices = numIndices;
    return true;
}

static SDL_GPUTexture* MaterialImage(const SceneBundle* bundle, const char* path, u32 texture, int type)
{
    if (texture >= (u32)bundle->numTextures || (u32)bundle->textures[texture].source >= (u32)bundle->numImages) return NULL;
    return LoadImage(path, bundle->images[bundle->textures[texture].source].path, type);
}

bool IconAtlas_DrawBundle(u32 cell, const SceneBundle* bundle, const char* path, const IconView* view, u32 tint,
                          f32 exposure, const IconPrimitive* select, u32 numSelect)
{
    if (!bundle || bundle->numSkins > 0) { AX_WARN("icons are made from static models only"); return false; }

    IconPrimitive all[ICON_MAX_DRAWS];
    if (!select)
    {
        numSelect = 0u;
        for (s32 m = 0; m < bundle->numMeshes; m++)
            for (s32 p = 0; p < bundle->meshes[m].numPrimitives && numSelect < ICON_MAX_DRAWS; p++)
                all[numSelect++] = (IconPrimitive){ (u32)m, (u32)p, F3Zero() };
        select = all;
    }

    CaptureDraw draws[ICON_MAX_DRAWS];
    u32 numDraws = 0u;
    for (u32 s = 0; s < numSelect && numDraws < ICON_MAX_DRAWS; s++)
    {
        if (select[s].mesh >= (u32)bundle->numMeshes) continue;
        const AMesh* mesh = &bundle->meshes[select[s].mesh];
        if (select[s].primitive >= (u32)mesh->numPrimitives) continue;
        const APrimitive* primitive = &mesh->primitives[select[s].primitive];

        CaptureDraw draw = { .tint = tint };
        if (!DecodePrimitive(primitive, select[s].offset, &draw)) continue;
        if (primitive->material < bundle->numMaterials)
        {
            const AMaterial* material = &bundle->materials[primitive->material];
            draw.tint = MultiplyColor(material->baseColorFactor, tint);
            draw.albedo = MaterialImage(bundle, path, material->baseColorTexture.index, 0);
            draw.normal = MaterialImage(bundle, path, material->textures[0].index, 1);
            draw.alphaCut = material->alphaMode != AMaterialAlphaMode_Opaque ? material->alphaCutoff : 0.0f;
        }
        draws[numDraws++] = draw;
    }

    bool drawn = DrawCell(cell, draws, numDraws, view, exposure);
    if (!drawn) AX_WARN("nothing to draw in the icon of %s", path);
    FreeDraws(draws, numDraws);
    return drawn;
}

const UIImageData* IconAtlas_Image(u32 cell)
{
    return cell < ICON_CELLS && gImages[cell].texture ? &gImages[cell] : NULL;
}

void IconAtlas_Destroy(void)
{
    if (gAtlas.handle) ReleaseTexture(&gAtlas);
    for (u32 i = 0; i < ICON_MAX_TEXTURES; i++)
        if (gTextures[i].texture) SDL_ReleaseGPUTexture(g_GPUDevice, gTextures[i].texture);
    MeshCapture_Destroy();
    gAtlas = (Texture){ 0 };
    MemsetZero(gImages, sizeof(gImages));
    MemsetZero(gTextures, sizeof(gTextures));
}
