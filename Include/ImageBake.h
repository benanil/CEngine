#ifndef IMAGE_BAKE_H
#define IMAGE_BAKE_H
#include <stdbool.h>

// basis compression progress, mobile selects the background mobile variants. out: true while work remains
bool ImageBake_Progress(bool mobile, unsigned int* done, unsigned int* total);

void SaveSceneImages(struct SceneBundle_* scene, const char* savePath, bool deleteRemaining);

// unusded for now 
// void SaveSceneImagesAsync(struct SceneBundle_* scene, const char* path, bool deleteRemaining, AsyncCallback callback);

// result: 1 fine, 2 some file is not exist, 3 not enough images for scene
int LoadSceneImages(const char* texturePath, struct Texture_* textures, int numImages);

// loads the cached basis images of a gltf into a bundle local staging array
int LoadBundleImagesFromCache(const char* gltfPath, struct SceneBundle_* bundle, struct Texture_* staging);

// shared per image basis cache (cacheDir/<key>.basis), key = normalized source path, size,
// write time and texture type, so a source used by many bundles compresses once.
// bake compresses the missing entries, callers serialize bakes. load is safe concurrently.
// load result: 1 fine, 2 some image failed (placeholder texture written)
void BakeSharedBasisImages(struct SceneBundle_* bundle, const char* cacheDir);
int  LoadSharedBasisImages(struct SceneBundle_* bundle, const char* cacheDir, struct Texture_* textures);
// where the entry of an image lives, type 0: albedo. false for an empty source path
bool SharedBasisImagePath(const char* imagePath, int type, const char* cacheDir, char out[2048]);

#endif