#include "Include/SceneBundleAuthoring.h"
#include "Include/AssetManager.h"
#include "Include/ImageBake.h"
#include "Include/FileSystem.h"
#include "Include/Memory.h"
#include "Include/Platform.h"
#include "Include/Algorithm.h"
#include "Include/Random.h"

#define XXH_INLINE_ALL
#include "Extern/xxhash.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#define STBIW_MALLOC(size)       ( AllocTLSF(size) )
#define STBIW_FREE(ptr)          ( DeAllocTLSF(ptr) )
#define STBIW_REALLOC(ptr, size) ( ReAllocTLSF(ptr, size) )
#include "Extern/stb/stb_image_write.h"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_mutex.h>

#define RUNTIME_IMAGE_DIR "Cache/RuntimeImages"
#define RUNTIME_BASIS_DIR RUNTIME_IMAGE_DIR "/Basis"

static SDL_SpinLock gBakeMutexLock;
static SDL_Mutex*   gBakeMutex;

static SDL_Mutex* BakeMutex(void)
{
    SDL_LockSpinlock(&gBakeMutexLock);
    if (!gBakeMutex) gBakeMutex = SDL_CreateMutex();
    SDL_UnlockSpinlock(&gBakeMutexLock);
    return gBakeMutex;
}

static char* WriteU63(char* p, u64 value)
{
    return p + IntToString(p, (s64)(value >> 1), 0);
}

static bool PathEquals(const char* a, const char* b)
{
    int length = StringLength(a);
    return length == StringLength(b) && StringEqual(a, b, length);
}

static void WritePNGChunk(void* context, void* data, int size)
{
    AFileWrite(data, (u64)size, *(AFile*)context, 1);
}

bool SavePNG(const char* path, const void* rgba8Pixels, u32 width, u32 height)
{
    AFile file = AFileOpen(path, AOpenFlag_WriteBinary);
    if (!AFileExist(file)) return false;
    int ok = stbi_write_png_to_func(WritePNGChunk, &file, (int)width, (int)height, 4, rgba8Pixels, (int)(width * 4u));
    AFileClose(file);
    return ok != 0;
}

// writes the png to path.tmp and renames it, a reader never sees a half written file
static bool WriteRuntimeImage(const char* path, const void* rgba8Pixels, u32 width, u32 height)
{
    char tmpPath[272];
    char* t = WStr(tmpPath, path);
    t = WStr(t, ".tmp");
    *t = '\0';
    EnsurePath(path);

    if (!SavePNG(tmpPath, rgba8Pixels, width, height) || !RenameFile(tmpPath, path))
    {
        AX_WARN("runtime image write failed: %s", path);
        return false;
    }
    return true;
}

static u16 TextureRefToIndex(TextureRef ref)
{
    return ref == TEXTURE_REF_NONE ? (u16)0xFFFFu : (u16)(ref - 1u);
}

static void InitGLTFTexture(GLTFTexture* texture, u16 index)
{
    texture->scale    = MakeFloat16(1.0f);
    texture->strength = MakeFloat16(1.0f);
    texture->index    = index;
    texture->texCoord = 0;
}

bool SceneBundle_HasImage(const char* path, int type)
{
    if (!path || !path[0]) return false;
    if (FileExist(path)) return true;
    char baked[2048];
    return SharedBasisImagePath(path, type, RUNTIME_BASIS_DIR, baked) && FileExist(baked);
}

TextureRef SceneBundle_AddImageFile(SceneBundle* bundle, const char* path)
{
    if (!path || !bundle->images || !bundle->textures) return TEXTURE_REF_NONE;

    for (s32 t = 0; t < bundle->numTextures; t++)
    {
        s32 source = bundle->textures[t].source;
        if (source >= 0 && source < bundle->numImages && bundle->images[source].path &&
            PathEquals(bundle->images[source].path, path))
            return (TextureRef)(t + 1);
    }

    if (bundle->numImages >= (s32)RUNTIME_BUNDLE_MAX_IMAGES || bundle->numTextures >= (s32)RUNTIME_BUNDLE_MAX_TEXTURES)
    {
        AX_WARN("runtime bundle image capacity reached: %s", path);
        return TEXTURE_REF_NONE;
    }

    s32 image = bundle->numImages++;
    size_t pathBytes = (size_t)StringLength(path) + 1u;
    char* pathCopy = (char*)Pow2Alloc((Pow2Allocator*)bundle->allocator, pathBytes);
    MemCopy(pathCopy, path, pathBytes);
    bundle->images[image].path = pathCopy;
    bundle->images[image].bufferViewIndex = -1;

    s32 texture = bundle->numTextures++;
    bundle->textures[texture].sampler = -1;
    bundle->textures[texture].source  = image;
    bundle->textures[texture].name    = NULL;
    return (TextureRef)(texture + 1);
}

TextureRef SceneBundle_AddImageMemory(SceneBundle* bundle, const void* rgba8Pixels, u32 width, u32 height)
{
    if (!rgba8Pixels || width == 0u || height == 0u) return TEXTURE_REF_NONE;

    size_t byteSize = (size_t)width * height * 4u;
    u64 hash = XXH3_64bits_withSeed(rgba8Pixels, byteSize, MurmurHash(((u64)width << 32) | height));

    char path[256];
    char* p = WStr(path, RUNTIME_IMAGE_DIR "/");
    p = WriteU63(p, hash);
    p = WStr(p, ".png");
    *p = '\0';

#ifndef BAKE_ASSETS // prebaked assets (web): the png is never read, the basis cache entry is found by its path
    if (!FileExist(path) && !WriteRuntimeImage(path, rgba8Pixels, width, height))
        return TEXTURE_REF_NONE;
#endif
    return SceneBundle_AddImageFile(bundle, path);
}

// cache file of an image kept under a name, <path>.hash holds the key it was written with
static void NamedImagePath(const char* name, u32 width, u32 height, char path[256])
{
    u64 key = XXH3_64bits_withSeed(name, (size_t)StringLength(name), MurmurHash(((u64)width << 32) | height));
    char* p = WStr(path, RUNTIME_IMAGE_DIR "/named_");
    p = WriteU63(p, key);
    p = WStr(p, ".png");
    *p = '\0';
}

bool SceneBundle_NamedImageIsCurrent(const char* name, u32 width, u32 height, u64 key)
{
    char path[256], hashPath[272];
    NamedImagePath(name, width, height, path);
    char* h = WStr(hashPath, path);
    h = WStr(h, ".hash");
    *h = '\0';

    u64 stored = 0;
    return FileExist(path) && FileSize(hashPath) == sizeof(stored) &&
           ReadAllFile(hashPath, (char*)&stored, sizeof(stored)) && stored == key;
}

TextureRef SceneBundle_AddImageMemoryNamed(SceneBundle* bundle, const char* name, const void* rgba8Pixels, u32 width,
                                           u32 height, u64 key)
{
    if (!name || width == 0u || height == 0u) return TEXTURE_REF_NONE;
    char path[256];
    NamedImagePath(name, width, height, path);

#ifndef BAKE_ASSETS
    // a rewritten png is newer than its basis entry, which makes BakeSharedBasisImages compress it again
    if (rgba8Pixels && WriteRuntimeImage(path, rgba8Pixels, width, height))
    {
        char hashPath[272];
        char* h = WStr(hashPath, path);
        h = WStr(h, ".hash");
        *h = '\0';
        AFile file = AFileOpen(hashPath, AOpenFlag_WriteBinary);
        if (AFileExist(file))
        {
            AFileWrite(&key, sizeof(key), file, 1);
            AFileClose(file);
        }
    }
    // without pixels, or when the write failed, the image on disk is used. a missing one is drawn as opaque white
    else if (!FileExist(path)) return TEXTURE_REF_NONE;
#else
    (void)rgba8Pixels; (void)key; // prebaked assets: nothing reads the png, the basis cache entry is found by this path
#endif
    return SceneBundle_AddImageFile(bundle, path);
}

u32 SceneBundle_AddMaterial(SceneBundle* bundle, const MaterialDesc* desc)
{
    if (!bundle->materials || bundle->numMaterials >= (s32)RUNTIME_BUNDLE_MAX_MATERIALS)
    {
        AX_WARN("runtime bundle material capacity reached");
        return MATERIAL_INDEX_INVALID;
    }

    AMaterial* material = &bundle->materials[bundle->numMaterials];
    MemsetZero(material, sizeof(*material));

    InitGLTFTexture(&material->baseColorTexture,         TextureRefToIndex(desc->baseColorTexture));
    InitGLTFTexture(&material->specularTexture,          0xFFFFu);
    InitGLTFTexture(&material->metallicRoughnessTexture, TextureRefToIndex(desc->metallicRoughnessTexture));
    InitGLTFTexture(&material->textures[0],              TextureRefToIndex(desc->normalTexture));
    InitGLTFTexture(&material->textures[1],              0xFFFFu);
    InitGLTFTexture(&material->textures[2],              0xFFFFu);

    material->metallicFactor  = PackUnorm16(desc->metallic);
    material->roughnessFactor = PackUnorm16(desc->roughness);
    material->baseColorFactor = desc->baseColor;
    material->diffuseColor    = desc->baseColor;
    material->specularColor   = 0xFFFFFFFFu;
    material->alphaCutoff     = desc->alphaCutoff;
    material->alphaMode       = desc->alphaMode;
    material->doubleSided     = desc->doubleSided;
    material->ior             = 1.5f;
    return (u32)bundle->numMaterials++;
}

void SceneBundle_SetPrimitiveMaterial(SceneBundle* bundle, u32 meshIdx, u32 primitiveIdx, u32 material)
{
    if (meshIdx >= (u32)bundle->numMeshes) return;
    AMesh* mesh = &bundle->meshes[meshIdx];
    if (primitiveIdx >= (u32)mesh->numPrimitives) return;
    mesh->primitives[primitiveIdx].material = (u16)material;
}

void SceneBundle_SetMaterial(SceneBundle* bundle, u32 material)
{
    for (s32 m = 0; m < bundle->numMeshes; m++)
        for (s32 p = 0; p < bundle->meshes[m].numPrimitives; p++)
            bundle->meshes[m].primitives[p].material = (u16)material;
}

void RuntimeBundleImages_Bake(SceneBundle* bundle)
{
    if (bundle->numImages <= 0) return;

    // per image cache shared by every runtime bundle, one bake at a time so two bundles
    // never compress the same source concurrently. entries land via rename, loads need no lock
    SDL_Mutex* mutex = BakeMutex();
    SDL_LockMutex(mutex);
    BakeSharedBasisImages(bundle, RUNTIME_BASIS_DIR);
    SDL_UnlockMutex(mutex);
}

s32 RuntimeBundleImages_Load(SceneBundle* bundle, Texture* staging)
{
    if (bundle->numImages <= 0) return 1;
    RuntimeBundleImages_Bake(bundle);
    return LoadSharedBasisImages(bundle, RUNTIME_BASIS_DIR, staging) == 1;
}
