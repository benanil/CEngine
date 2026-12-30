#ifndef SCENE_BUNDLE_AUTHORING_H
#define SCENE_BUNDLE_AUTHORING_H

#include "Graphics.h"
#include "GLTFParser.h"
#include "TextureSystem.h"

#if defined(__cplusplus)
extern "C" {
#endif

#define RUNTIME_BUNDLE_MAX_IMAGES    20u
#define RUNTIME_BUNDLE_MAX_TEXTURES  RUNTIME_BUNDLE_MAX_IMAGES
#define RUNTIME_BUNDLE_MAX_MATERIALS 24u
#define RUNTIME_BUNDLE_AUTHORING_BYTES (4096u + sizeof(AImage) * RUNTIME_BUNDLE_MAX_IMAGES + \
                                        sizeof(ATexture) * RUNTIME_BUNDLE_MAX_TEXTURES + \
                                        sizeof(AMaterial) * RUNTIME_BUNDLE_MAX_MATERIALS)

#define TEXTURE_REF_NONE 0u
#define MATERIAL_INDEX_INVALID 0xFFFFFFFFu

typedef u32 TextureRef;

typedef struct MaterialDesc_
{
    TextureRef         baseColorTexture;
    TextureRef         normalTexture;
    TextureRef         metallicRoughnessTexture;
    u32                baseColor;
    f32                metallic;
    f32                roughness;
    f32                alphaCutoff;
    AMaterialAlphaMode alphaMode;
    bool               doubleSided;
} MaterialDesc;

static inline MaterialDesc MaterialDesc_Default(void)
{
    MaterialDesc desc = {0};
    desc.baseColor   = 0xFFFFFFFFu;
    desc.roughness   = 1.0f;
    desc.alphaCutoff = 0.5f;
    desc.alphaMode   = AMaterialAlphaMode_Opaque;
    return desc;
}

TextureRef SceneBundle_AddImageFile(SceneBundle* bundle, const char* path);
// true when the image can be shown: the source file is there, or its baked entry (a published game ships only that).
// ask this, not the file system, before leaving a texture out. type 0: albedo, 1: normal, 2: metallic roughness
bool SceneBundle_HasImage(const char* path, int type);
TextureRef SceneBundle_AddImageMemory(SceneBundle* bundle, const void* rgba8Pixels, u32 width, u32 height);
// an image kept in the cache under a name, for content that is expensive to make: ask whether the cached one
// was made from the same key, and pass the pixels only when it was not (NULL uses the cached file). web and android
// find the entry the desktop baked under the same name
bool SceneBundle_NamedImageIsCurrent(const char* name, u32 width, u32 height, u64 key);
TextureRef SceneBundle_AddImageMemoryNamed(SceneBundle* bundle, const char* name, const void* rgba8Pixels, u32 width,
                                           u32 height, u64 key);
u32        SceneBundle_AddMaterial(SceneBundle* bundle, const MaterialDesc* desc);
void       SceneBundle_SetPrimitiveMaterial(SceneBundle* bundle, u32 meshIdx, u32 primitiveIdx, u32 material);
void       SceneBundle_SetMaterial(SceneBundle* bundle, u32 material);

s32 RuntimeBundleImages_Load(SceneBundle* bundle, Texture* staging);
// thread safe, rgba8 pixels
bool SavePNG(const char* path, const void* rgba8Pixels, u32 width, u32 height);
// only the compression step of the above, thread safe
void RuntimeBundleImages_Bake(SceneBundle* bundle);

#if defined(__cplusplus)
}
#endif

#endif