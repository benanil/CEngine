// feeds scene bundles to the icon rasterizer and owns the atlas texture, see Include/IconRender.h

#include "Include/IconRender.h"
#include "Include/Graphics.h"
#include "Include/UIRenderer.h"
#include "Include/GLTFParser.h"
#include "Include/BasisBinding.h"
#include "Include/ImageBake.h"
#include "Include/FileSystem.h"
#include "Include/String.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Math/Half.h"

#define ICON_MAX_PARTS      16u
#define ICON_TEXTURE_SIZE   256    // texture mip the icons sample, at least this wide
#define ICON_FIRST_MIP      4u
#define ICON_ATLAS_SIZE     (ICON_SIZE * ICON_ATLAS_COLUMNS)
#define ICON_CELLS          (ICON_ATLAS_COLUMNS * ICON_ATLAS_COLUMNS)
#define ICON_BASIS_DIR      "Cache/RuntimeImages/Basis" // of runtime built bundles, SceneBundleAuthoring.c

static Texture     gAtlas;
static UIImageData gImages[ICON_CELLS];

// rgba8 of a mip of an image, the .basis next to the model or in the runtime cache. NULL when there is none
static u8* LoadImagePixels(const char* bundlePath, const char* imagePath, u32* width, u32* height)
{
    char path[2048], name[512];
    if (!imagePath || !imagePath[0]) return NULL;

    GetBaseDir(bundlePath, path);
    GetFileNameNoExt(imagePath, name);
    SDL_strlcat(path, name, sizeof(path));
    SDL_strlcat(path, ".basis", sizeof(path));
    if (!FileExist(path) && (!SharedBasisImagePath(imagePath, 0, ICON_BASIS_DIR, path) || !FileExist(path)))
    {
        AX_WARN("icon texture not found: %s", imagePath);
        return NULL;
    }

    u64 size = FileSize(path);
    char* file = size ? (char*)SDL_malloc(size) : NULL;
    if (!file || !ReadAllFile(path, file, size))
    {
        AX_WARN("icon texture read failed: %s", path);
        SDL_free(file);
        return NULL;
    }

    u8* pixels = NULL;
    for (s32 level = ICON_FIRST_MIP; level >= 0; level--)
    {
        int w = 0, h = 0;
        u8* decoded = (u8*)BasisuDecodeLevelRGBA(file, size, 0u, (u32)level, &w, &h);
        if (!decoded) continue; // the file has fewer mips
        if (pixels) DeAllocTLSF(pixels);
        pixels = decoded;
        *width = (u32)w;
        *height = (u32)h;
        if (w >= ICON_TEXTURE_SIZE) break;
    }
    SDL_free(file);
    return pixels;
}

static u32 MultiplyColor(u32 a, u32 b)
{
    u32 result = 0u;
    for (u32 shift = 0u; shift < 32u; shift += 8u)
        result |= ((((a >> shift) & 255u) * ((b >> shift) & 255u) + 127u) / 255u) << shift;
    return result;
}

// decodes lod 0 of a surface primitive out of the geometry heap mirror
static bool DecodePrimitive(const APrimitive* primitive, IconPart* part)
{
    u32 numVertices = (u32)primitive->numVertices;
    u32 numIndices = (u32)primitive->lodNumIndices[0];
    const AVertex* source = (const AVertex*)primitive->vertices;
    if (!source || !numVertices || !numIndices) return false;

    IconVertex* vertices = (IconVertex*)AllocTLSF(sizeof(IconVertex) * numVertices);
    u32* indices = (u32*)AllocTLSF(sizeof(u32) * numIndices);
    float3 min = { primitive->min[0], primitive->min[1], primitive->min[2] };
    float3 extent = { primitive->max[0] - min.x, primitive->max[1] - min.y, primitive->max[2] - min.z };
    const f32 unorm = 1.0f / 65535.0f;

    for (u32 v = 0; v < numVertices; v++)
    {
        u64 packed = source[v].position;
        vertices[v].position = (float3){
            min.x + extent.x * (f32)(packed & 0xFFFFu) * unorm,
            min.y + extent.y * (f32)((packed >> 16u) & 0xFFFFu) * unorm,
            min.z + extent.z * (f32)((packed >> 32u) & 0xFFFFu) * unorm
        };
        Half2ToFloat2(&vertices[v].uv.x, source[v].texCoord);
    }

    u32 base = (u32)(source - gGFX.SurfaceVertexBuffer);
    const u32* bundleIndices = gGFX.IndexBuffer + primitive->lodIndexOffset[0];
    for (u32 i = 0; i < numIndices; i++)
    {
        u32 index = bundleIndices[i] - base;
        indices[i] = index < numVertices ? index : 0u;
    }
    Icon_SmoothNormals(vertices, numVertices, indices, numIndices);

    part->vertices = vertices;
    part->indices = indices;
    part->numIndices = numIndices;
    return true;
}

bool Icon_RasterizeBundle(const SceneBundle* bundle, const char* path, const IconView* view, u32 tint,
                          u8* outRGBA, void* scratch)
{
    if (!bundle || bundle->numSkins > 0) { AX_WARN("icons are made from static models only"); return false; }

    IconPart parts[ICON_MAX_PARTS];
    u8* textures[ICON_MAX_PARTS];
    u32 numParts = 0u;

    for (s32 m = 0; m < bundle->numMeshes; m++)
    {
        for (s32 p = 0; p < bundle->meshes[m].numPrimitives && numParts < ICON_MAX_PARTS; p++)
        {
            const APrimitive* primitive = &bundle->meshes[m].primitives[p];
            IconPart* part = &parts[numParts];
            MemsetZero(part, sizeof(*part));
            if (!DecodePrimitive(primitive, part)) continue;
            part->color = tint;
            textures[numParts] = NULL;

            if (primitive->material < bundle->numMaterials)
            {
                const AMaterial* material = &bundle->materials[primitive->material];
                part->color = MultiplyColor(material->baseColorFactor, tint);
                u32 texture = material->baseColorTexture.index;
                if (texture < (u32)bundle->numTextures && (u32)bundle->textures[texture].source < (u32)bundle->numImages)
                    textures[numParts] = LoadImagePixels(path, bundle->images[bundle->textures[texture].source].path,
                                                         &part->textureWidth, &part->textureHeight);
                part->texture = textures[numParts];
            }
            numParts++;
        }
    }

    if (numParts) Icon_Rasterize(parts, numParts, view, outRGBA, scratch);
    else AX_WARN("nothing to draw in the icon of %s", path);

    for (u32 i = 0; i < numParts; i++)
    {
        DeAllocTLSF((void*)parts[i].vertices);
        DeAllocTLSF((void*)parts[i].indices);
        if (textures[i]) DeAllocTLSF(textures[i]);
    }
    return numParts > 0u;
}

void IconAtlas_Set(u32 cell, const u8* rgba)
{
    if (cell >= ICON_CELLS) { AX_WARN("icon cell out of range: %u", cell); return; }
    if (!gAtlas.handle)
    {
        gAtlas = rCreateTexture(ICON_ATLAS_SIZE, ICON_ATLAS_SIZE, NULL, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                TexFlags_None, TEX_SAMPLER, "ItemIconAtlas");
        if (!gAtlas.handle) { AX_WARN("icon atlas creation failed"); return; }
    }

    u32 x = cell % ICON_ATLAS_COLUMNS, y = cell / ICON_ATLAS_COLUMNS;
    UploadTextureRegion(gAtlas, 0u, x * ICON_SIZE, y * ICON_SIZE, ICON_SIZE, ICON_SIZE, ICON_SIZE, ICON_SIZE, rgba);

    const f32 step = 1.0f / (f32)ICON_ATLAS_COLUMNS;
    gImages[cell] = (UIImageData){ .texture = gAtlas.handle, .uv = { (f32)x * step, (f32)y * step, step, step } };
}

const UIImageData* IconAtlas_Image(u32 cell)
{
    return cell < ICON_CELLS && gImages[cell].texture ? &gImages[cell] : NULL;
}

void IconAtlas_Destroy(void)
{
    if (gAtlas.handle) ReleaseTexture(&gAtlas);
    gAtlas = (Texture){0};
    MemsetZero(gImages, sizeof(gImages));
}
