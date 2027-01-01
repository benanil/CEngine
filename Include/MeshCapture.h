#ifndef MESH_CAPTURE_H
#define MESH_CAPTURE_H

#include "Common.h"
#include "Math/Vector.h"
#include <SDL3/SDL_gpu.h>

// renders meshes offscreen on the gpu with an orthographic camera, supersampled, into straight alpha images:
// ui icons (IconAtlas.c) and tree impostors (TreeImpostor.c). its own command buffer, call it from the thread
// that owns the device, outside of a render pass

typedef struct CaptureVertex_
{
    float3 position;
    float3 normal;
    f32    tangent[4]; // only read with a normal map
    float2 uv;
    u32    color;      // 0xAABBGGRR
} CaptureVertex;

typedef struct CaptureDraw_
{
    const CaptureVertex* vertices;
    const u32*           indices;
    u32 numVertices, numIndices;
    SDL_GPUTexture* albedo; // NULL: white
    SDL_GPUTexture* normal; // tangent space, x y in rg. NULL: the vertex normals alone
    u32 tint;               // 0xAABBGGRR, multiplies the vertex colors
    f32 alphaCut;           // texels of the top mip with a lower alpha are holes, 0: opaque
} CaptureDraw;

// what the camera frames: unit axes in model space, forward points at the viewer
typedef struct CaptureView_
{
    float3 right, up, forward;
    float3 center;
    float3 halfExtent; // along right, up, forward
} CaptureView;

// one image: the draws as seen by the view
typedef struct CapturePass_
{
    CaptureView        view;
    const CaptureDraw* draws;
    u32                numDraws;
} CapturePass;

typedef struct CaptureJob_
{
    const CapturePass* passes;    // their images lie side by side
    u32 numPasses;
    u32 width, height;            // of one image
    u32 superSample;              // per side
    u32 dilate;                   // pixels the colors spread into the transparent surroundings
    bool lit;                     // icons: the built in key and fill light. false: albedo
    bool portrait;                // lit with a side key and little fill, the form of a figure shows
    f32  exposure;                // of lit color on textured draws (their albedo is dark), flat colors are not scaled
    // either textures to write into (usage must include color target), at targetX, targetY
    SDL_GPUTexture* target;
    u32 targetX, targetY;
    // or rgba8 cpu images of numPasses * width x height, the call then waits for the gpu. normals optional
    u8* outColor;
    u8* outNormal;
    // a picture made again every few frames: the gpu targets and buffers stay for the next one (target jobs only,
    // one user at a time) until MeshCapture_ReleaseKept
    bool keep;
} CaptureJob;

bool MeshCapture_Run(const CaptureJob* job);
void MeshCapture_ReleaseKept(void);
// rgba8 with a full mip chain, release with SDL_ReleaseGPUTexture
SDL_GPUTexture* MeshCapture_CreateTexture(const u8* rgba, u32 width, u32 height);

void MeshCapture_ReloadShaders(void); // after a shader hot reload
void MeshCapture_Destroy(void);

#endif // MESH_CAPTURE_H
