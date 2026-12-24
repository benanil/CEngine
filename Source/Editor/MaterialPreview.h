// rendered sphere thumbnails of materials, made on a worker thread and cached
#ifndef MATERIAL_PREVIEW_H
#define MATERIAL_PREVIEW_H

#include "Include/Material.h"
#include "Include/UIRenderer.h"

// NULL until the image is made, ask again next frame. persist keeps it on disk for the next run
UIImageData* MaterialPreview_Get(const MaterialAsset* asset, bool persist);
// thumbnail of an image file
UIImageData* MaterialPreview_Image(const char* path);
// the preview of a .mat file, follows edits of the file. NULL until made or when it can't be read
UIImageData* MaterialPreview_File(const char* path);

#endif // MATERIAL_PREVIEW_H
