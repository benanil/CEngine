// frames a model in front of an orthographic camera and draws it with Include/SoftRaster.h, see Include/IconRender.h

#include "Include/IconRender.h"
#include "Include/SoftRaster.h"

#define ICON_RENDER_SIZE (ICON_SIZE * ICON_SUPERSAMPLE)
#define ICON_MARGIN      0.07f // of the icon, on every side

typedef struct IconCamera_
{
    float3 right, up, forward; // model -> view rows, forward points at the viewer
    float3 center;             // view space
    f32    scale;              // view units -> supersampled pixels
} IconCamera;

static float3 ToView(const IconCamera* camera, float3 p)
{
    return (float3){ F3Dot(camera->right, p), F3Dot(camera->up, p), F3Dot(camera->forward, p) };
}

// turns the three rows so that the model rotates by the angle about a view axis
static void RotateRows(float3* a, float3* b, f32 degrees)
{
    f32 s = Sin(degrees * MATH_DegToRad), c = Cos(degrees * MATH_DegToRad);
    float3 oldA = *a, oldB = *b;
    *a = F3Sub(F3MulF(oldA, c), F3MulF(oldB, s));
    *b = F3Add(F3MulF(oldA, s), F3MulF(oldB, c));
}

static IconCamera MakeCamera(const IconPart* parts, u32 numParts, const IconView* view)
{
    IconCamera camera;
    camera.up      = F3NormSafe(view->up);
    camera.forward = F3NormSafe(view->face);
    camera.right   = F3NormSafe(F3Cross(camera.up, camera.forward));
    RotateRows(&camera.forward, &camera.right, view->yaw);   // turn about the vertical
    RotateRows(&camera.up, &camera.forward, view->pitch);    // top toward the viewer
    RotateRows(&camera.right, &camera.up, -view->roll);      // lean

    float3 lo = { 1.0e9f, 1.0e9f, 1.0e9f }, hi = { -1.0e9f, -1.0e9f, -1.0e9f };
    for (u32 p = 0; p < numParts; p++)
    {
        for (u32 i = 0; i < parts[p].numIndices; i++)
        {
            float3 v = ToView(&camera, parts[p].vertices[parts[p].indices[i]].position);
            lo = (float3){ Minf32(lo.x, v.x), Minf32(lo.y, v.y), Minf32(lo.z, v.z) };
            hi = (float3){ Maxf32(hi.x, v.x), Maxf32(hi.y, v.y), Maxf32(hi.z, v.z) };
        }
    }
    camera.center = F3MulF(F3Add(lo, hi), 0.5f);
    f32 extent = Maxf32(Maxf32(hi.x - lo.x, hi.y - lo.y), 1.0e-6f);
    camera.scale = (f32)ICON_RENDER_SIZE * (1.0f - 2.0f * ICON_MARGIN) / extent;
    return camera;
}

// key light from the upper left, a weak fill from the right
static const RasterLight gIconLight = {
    .keyDirection = { -0.47f, 0.66f, 0.59f }, .fillDirection = { 0.80f, -0.10f, 0.59f },
    .ambient = 0.40f, .key = 0.68f, .fill = 0.20f
};

static void DrawPart(const IconCamera* camera, const IconPart* part, const RasterTarget* target)
{
    RasterTexture texture = { part->texture, (s32)part->textureWidth, (s32)part->textureHeight };
    // albedo of the game's textures is dark without its sky light
    f32 exposure = part->texture ? 1.2f : 1.0f;
    RasterMaterial material = {
        .tint    = VecMulf(VecSetR((f32)(part->color & 255u), (f32)((part->color >> 8) & 255u),
                                   (f32)((part->color >> 16) & 255u), 0.0f), exposure / 255.0f),
        .texture = part->texture ? &texture : NULL,
        .light   = &gIconLight,
        .edge    = 1.0e-4f
    };

    const f32 half = (f32)ICON_RENDER_SIZE * 0.5f;
    for (u32 i = 0; i + 2u < part->numIndices; i += 3u)
    {
        RasterVertex vertices[3];
        for (u32 k = 0; k < 3u; k++)
        {
            const IconVertex* v = &part->vertices[part->indices[i + k]];
            float3 p = F3Sub(ToView(camera, v->position), camera->center);
            vertices[k].position = (float3){ half + p.x * camera->scale, half - p.y * camera->scale, p.z };
            vertices[k].normal = ToView(camera, v->normal);
            vertices[k].uv = v->uv;
        }
        Raster_Triangle(target, 0, (s32)ICON_RENDER_SIZE, vertices, &material);
    }
}

// supersamples -> straight alpha pixels
static void Resolve(const u32* color, u8* out)
{
    Raster_Resolve(color, ICON_RENDER_SIZE, ICON_SUPERSAMPLE, ICON_SIZE, 0u, ICON_SIZE, 0u, (u32*)out, ICON_SIZE);

    // empty pixels take a neighbor's color, so bilinear filtering does not darken the edges
    for (u32 y = 0; y < ICON_SIZE; y++)
    {
        for (u32 x = 0; x < ICON_SIZE; x++)
        {
            u8* o = out + (y * ICON_SIZE + x) * 4u;
            if (o[3]) continue;
            const u8* near = NULL;
            if (x > 0u && o[-1]) near = o - 4;
            else if (x + 1u < ICON_SIZE && o[7]) near = o + 4;
            else if (y > 0u && o[3 - (s32)ICON_SIZE * 4]) near = o - ICON_SIZE * 4u;
            else if (y + 1u < ICON_SIZE && o[3 + ICON_SIZE * 4u]) near = o + ICON_SIZE * 4u;
            if (!near) continue;
            o[0] = near[0]; o[1] = near[1]; o[2] = near[2];
        }
    }
}

void Icon_Rasterize(const IconPart* parts, u32 numParts, const IconView* view, u8* outRGBA, void* scratch)
{
    RasterTarget target = {
        (u32*)scratch, (f32*)scratch + ICON_RENDER_SIZE * ICON_RENDER_SIZE, ICON_RENDER_SIZE, ICON_RENDER_SIZE
    };
    Raster_Clear(&target, 0u, ICON_RENDER_SIZE);

    IconCamera camera = MakeCamera(parts, numParts, view);
    for (u32 p = 0; p < numParts; p++) DrawPart(&camera, &parts[p], &target);
    Resolve(target.color, outRGBA);
}

void Icon_SmoothNormals(IconVertex* vertices, u32 numVertices, const u32* indices, u32 numIndices)
{
    for (u32 v = 0; v < numVertices; v++) vertices[v].normal = F3Zero();
    for (u32 i = 0; i + 2u < numIndices; i += 3u)
    {
        IconVertex* a = &vertices[indices[i]];
        IconVertex* b = &vertices[indices[i + 1u]];
        IconVertex* c = &vertices[indices[i + 2u]];
        float3 face = F3Cross(F3Sub(b->position, a->position), F3Sub(c->position, a->position));
        a->normal = F3Add(a->normal, face);
        b->normal = F3Add(b->normal, face);
        c->normal = F3Add(c->normal, face);
    }
}
