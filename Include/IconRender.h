#ifndef ICON_RENDER_H
#define ICON_RENDER_H

#include "Common.h"
#include "Math/Vector.h"

// ui icons: a model rendered on the gpu (Include/MeshCapture.h) with a fixed camera and light straight into a cell
// of one atlas texture, which the ui samples. nothing is read back

#define ICON_SIZE          128u
#define ICON_SUPERSAMPLE   4u
#define ICON_ATLAS_COLUMNS 12u // 144 cells

typedef struct IconVertex_
{
    float3 position;
    float3 normal;
    float2 uv;
} IconVertex;

// one color of a procedural model
typedef struct IconPart_
{
    const IconVertex* vertices;
    const u32*        indices;
    u32               numIndices;
    u32               color; // 0xAABBGGRR
} IconPart;

// how a model is looked at. up and face are model space axes: what points to the top of the icon and what
// points at the viewer. the angles (degrees) turn it from there, yaw about the vertical, then pitch toward
// the viewer, then roll in the screen plane (positive leans the top to the right)
typedef struct IconView_
{
    float3 up, face;
    f32    yaw, pitch, roll;
} IconView;

// one primitive of a bundle's mesh, moved by offset
typedef struct IconPrimitive_
{
    u32    mesh, primitive;
    float3 offset;
} IconPrimitive;

struct SceneBundle_;
struct UIImageData_;

// draws into a cell, centered and as large as fits. false when nothing was drawn
bool IconAtlas_DrawParts(u32 cell, const IconPart* parts, u32 numParts, const IconView* view);
// a static bundle that is in a scene, with its base color and normal maps. path: what the bundle was loaded from,
// the textures are looked for next to it. select NULL: every primitive. tint multiplies every material,
// exposure scales the light: textures made for the sun need more than 1
bool IconAtlas_DrawBundle(u32 cell, const struct SceneBundle_* bundle, const char* path, const IconView* view, u32 tint,
                          f32 exposure, const IconPrimitive* select, u32 numSelect);

// NULL until the cell was drawn. valid for the whole run, hand it to a clay image element
const struct UIImageData_* IconAtlas_Image(u32 cell);
void IconAtlas_Destroy(void); // UIDestroy

#endif // ICON_RENDER_H
