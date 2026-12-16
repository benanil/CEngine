#ifndef ICON_RENDER_H
#define ICON_RENDER_H

#include "Common.h"
#include "Math/Vector.h"

// item icons: a small cpu renderer draws a model into an rgba8 image with a fixed camera and light, the images
// live in one atlas texture for the ui. no shaders and no gpu readback, so every platform gets the same icons.
// IconRaster.c is the renderer, IconAtlas.c feeds it scene bundles and owns the texture

#define ICON_SIZE          128u
#define ICON_SUPERSAMPLE   3u
#define ICON_ATLAS_COLUMNS 8u // 64 cells
#define ICON_SCRATCH_SIZE  (ICON_SIZE * ICON_SUPERSAMPLE * ICON_SIZE * ICON_SUPERSAMPLE * 8u)

typedef struct IconVertex_
{
    float3 position;
    float3 normal;
    float2 uv;
} IconVertex;

// one material of a model
typedef struct IconPart_
{
    const IconVertex* vertices;
    const u32*        indices;
    u32               numIndices;
    u32               color;   // 0xAABBGGRR, multiplies the texture
    const u8*         texture; // rgba8, may be NULL
    u32               textureWidth, textureHeight;
} IconPart;

// how a model is looked at. up and face are model space axes: what points to the top of the icon and what
// points at the viewer. the angles (degrees) turn it from there, yaw about the vertical, then pitch toward
// the viewer, then roll in the screen plane (positive leans the top to the right)
typedef struct IconView_
{
    float3 up, face;
    f32    yaw, pitch, roll;
} IconView;

// renders the parts centered and as large as fits. outRGBA: ICON_SIZE^2 * 4 bytes, straight alpha.
// scratch: ICON_SCRATCH_SIZE bytes
void Icon_Rasterize(const IconPart* parts, u32 numParts, const IconView* view, u8* outRGBA, void* scratch);

// area weighted vertex normals from the triangles
void Icon_SmoothNormals(IconVertex* vertices, u32 numVertices, const u32* indices, u32 numIndices);

//------------------------------------------------------------------------
// IconAtlas.c

struct SceneBundle_;
struct UIImageData_;

// a loaded static bundle with its base color textures. path: what the bundle was loaded from, the textures
// are looked for next to it. tint multiplies every material. false when there is nothing to draw
bool Icon_RasterizeBundle(const struct SceneBundle_* bundle, const char* path, const IconView* view, u32 tint,
                          u8* outRGBA, void* scratch);

void IconAtlas_Set(u32 cell, const u8* rgba);
// NULL until the cell was set. valid for the whole run, hand it to a clay image element
const struct UIImageData_* IconAtlas_Image(u32 cell);
void IconAtlas_Destroy(void); // UIDestroy

#endif // ICON_RENDER_H
