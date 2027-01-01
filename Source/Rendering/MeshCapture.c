// see Include/MeshCapture.h. a job: upload the meshes, draw every pass into a supersampled color + normal target,
// resolve into the output (Shaders/MeshCapture.hlsl, CaptureResolve.hlsl), all in one command buffer

#include "Include/MeshCapture.h"
#include "Include/Graphics.h"
#include "Include/GPUDevice.h"
#include "Include/ShaderPack.h"
#include "Include/Memory.h"
#include "Include/Platform.h"

#define CAPTURE_FORMAT       SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
#define CAPTURE_DEPTH_FORMAT SDL_GPU_TEXTUREFORMAT_D32_FLOAT

typedef struct CaptureVertexParams_ { f32 right[4], up[4], forward[4], center[4]; } CaptureVertexParams;
typedef struct CaptureDrawParams_ { f32 tint[4], keyDirection[4], fillDirection[4], mode[4], ambient[4]; } CaptureDrawParams;
typedef struct CaptureResolveParams_ { f32 source[4], target[4], fallback[4]; } CaptureResolveParams;

typedef struct CaptureDevice_
{
    SDL_GPUGraphicsPipeline* draw;
    SDL_GPUGraphicsPipeline* resolve;
    SDL_GPUSampler* material; // trilinear, repeat
    SDL_GPUSampler* point;    // nearest, clamp
    SDL_GPUTexture* white;
    SDL_GPUTexture* flat;     // normal map that changes nothing
} CaptureDevice;

static CaptureDevice gCapture;

typedef struct CaptureKept_
{
    SDL_GPUTexture *color, *normal, *depth;
    SDL_GPUBuffer *vertices, *indices;
    SDL_GPUTransferBuffer* upload;
    u32 width, height, vertexBytes, indexBytes;
} CaptureKept;

static CaptureKept gKept;

static SDL_GPUTexture* Target(u32 width, u32 height, SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage,
                              u32 levels, const char* label)
{
    SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = format, .usage = usage, .width = width, .height = height,
        .layer_count_or_depth = 1, .num_levels = levels, .sample_count = SDL_GPU_SAMPLECOUNT_1,
        .props = SDL_CreateProperties()
    };
    SDL_SetStringProperty(info.props, SDL_PROP_GPU_TEXTURE_CREATE_NAME_STRING, label);
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(g_GPUDevice, &info);
    SDL_DestroyProperties(info.props);
    if (!texture) AX_WARN("capture texture %s creation failed: %s", label, SDL_GetError());
    return texture;
}

SDL_GPUTexture* MeshCapture_CreateTexture(const u8* rgba, u32 width, u32 height)
{
    u32 levels = 1u;
    for (u32 size = Maxu32(width, height); size > 1u; size >>= 1u) levels++;
    SDL_GPUTexture* texture = Target(width, height, CAPTURE_FORMAT,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, levels, "CaptureSource");
    if (!texture) return NULL;

    u32 size = width * height * 4u;
    SDL_GPUTransferBuffer* transfer = SDL_CreateGPUTransferBuffer(g_GPUDevice,
        &(SDL_GPUTransferBufferCreateInfo){ .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = size });
    MemCopy(SDL_MapGPUTransferBuffer(g_GPUDevice, transfer, false), rgba, size);
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer);

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_UploadToGPUTexture(copy, &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transfer },
                           &(SDL_GPUTextureRegion){ .texture = texture, .w = width, .h = height, .d = 1 }, false);
    SDL_EndGPUCopyPass(copy);
    if (levels > 1u) SDL_GenerateMipmapsForGPUTexture(cmd, texture);
    SDL_SubmitGPUCommandBuffer(cmd);
    SDL_ReleaseGPUTransferBuffer(g_GPUDevice, transfer);
    return texture;
}

static bool InitPipelines(void)
{
    if (gCapture.draw && gCapture.resolve) return true;
    MeshCapture_ReloadShaders(); // whatever a failed attempt left

    SDL_GPUShader* vertex = ShaderPackCreateVertex("MeshCaptureVert");
    SDL_GPUShader* fragment = ShaderPackCreateFragment("MeshCaptureFrag");
    SDL_GPUShader* resolveVertex = ShaderPackCreateVertex("CaptureResolveVert");
    SDL_GPUShader* resolveFragment = ShaderPackCreateFragment("CaptureResolveFrag");
    if (!vertex || !fragment || !resolveVertex || !resolveFragment)
    {
        AX_WARN("capture shaders are missing, run Shaders/CompileShaders.py");
        return false;
    }

    const SDL_GPUVertexAttribute attributes[5] = {
        { .location = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,      .offset = offsetof(CaptureVertex, position) },
        { .location = 1, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,      .offset = offsetof(CaptureVertex, normal) },
        { .location = 2, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4,      .offset = offsetof(CaptureVertex, tangent) },
        { .location = 3, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2,      .offset = offsetof(CaptureVertex, uv) },
        { .location = 4, .format = SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, .offset = offsetof(CaptureVertex, color) }
    };
    const SDL_GPUVertexBufferDescription buffer = { .slot = 0, .pitch = sizeof(CaptureVertex),
                                                    .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX };
    const SDL_GPUColorTargetDescription targets[2] = { { .format = CAPTURE_FORMAT }, { .format = CAPTURE_FORMAT } };

    gCapture.draw = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader   = vertex,
        .fragment_shader = fragment,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .vertex_input_state = { .vertex_buffer_descriptions = &buffer, .num_vertex_buffers = 1,
                                .vertex_attributes = attributes, .num_vertex_attributes = 5 },
        .rasterizer_state = { .cull_mode = SDL_GPU_CULLMODE_NONE, .fill_mode = SDL_GPU_FILLMODE_FILL },
        .depth_stencil_state = { .enable_depth_test = true, .enable_depth_write = true,
                                 .compare_op = SDL_GPU_COMPAREOP_LESS },
        .target_info = { .color_target_descriptions = targets, .num_color_targets = 2,
                         .has_depth_stencil_target = true, .depth_stencil_format = CAPTURE_DEPTH_FORMAT }
    });
    gCapture.resolve = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader   = resolveVertex,
        .fragment_shader = resolveFragment,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .rasterizer_state = { .cull_mode = SDL_GPU_CULLMODE_NONE, .fill_mode = SDL_GPU_FILLMODE_FILL },
        .target_info = { .color_target_descriptions = targets, .num_color_targets = 1 }
    });
    SDL_ReleaseGPUShader(g_GPUDevice, vertex);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment);
    SDL_ReleaseGPUShader(g_GPUDevice, resolveVertex);
    SDL_ReleaseGPUShader(g_GPUDevice, resolveFragment);
    if (!gCapture.draw || !gCapture.resolve) { AX_WARN("capture pipeline creation failed: %s", SDL_GetError()); return false; }

    if (!gCapture.material)
    {
        gCapture.material = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
            .min_filter = SDL_GPU_FILTER_LINEAR, .mag_filter = SDL_GPU_FILTER_LINEAR,
            .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR,
            .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT, .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
            .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
            .enable_anisotropy = true, .max_anisotropy = 8.0f, .max_lod = 16.0f
        });
        gCapture.point = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
            .min_filter = SDL_GPU_FILTER_NEAREST, .mag_filter = SDL_GPU_FILTER_NEAREST,
            .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
            .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE
        });
        const u8 white[4] = { 255, 255, 255, 255 }, flat[4] = { 128, 128, 255, 255 };
        gCapture.white = MeshCapture_CreateTexture(white, 1u, 1u);
        gCapture.flat = MeshCapture_CreateTexture(flat, 1u, 1u);
    }
    return true;
}

// every draw's vertices and indices in one buffer each
static void UploadMeshes(SDL_GPUCommandBuffer* cmd, const CaptureJob* job, u32 numVertices, u32 numIndices,
                         SDL_GPUBuffer* vertexBuffer, SDL_GPUBuffer* indexBuffer, SDL_GPUTransferBuffer* transfer,
                         bool cycle)
{
    u32 vertexBytes = numVertices * (u32)sizeof(CaptureVertex);
    u8* mapped = (u8*)SDL_MapGPUTransferBuffer(g_GPUDevice, transfer, cycle);
    u32 vertexAt = 0u, indexAt = vertexBytes;
    for (u32 p = 0; p < job->numPasses; p++)
    {
        for (u32 d = 0; d < job->passes[p].numDraws; d++)
        {
            const CaptureDraw* draw = &job->passes[p].draws[d];
            MemCopy(mapped + vertexAt, draw->vertices, draw->numVertices * sizeof(CaptureVertex));
            MemCopy(mapped + indexAt, draw->indices, draw->numIndices * sizeof(u32));
            vertexAt += draw->numVertices * (u32)sizeof(CaptureVertex);
            indexAt += draw->numIndices * (u32)sizeof(u32);
        }
    }
    SDL_UnmapGPUTransferBuffer(g_GPUDevice, transfer);

    SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
    SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = transfer },
                          &(SDL_GPUBufferRegion){ .buffer = vertexBuffer, .size = vertexBytes }, cycle);
    SDL_UploadToGPUBuffer(copy, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = transfer, .offset = vertexBytes },
                          &(SDL_GPUBufferRegion){ .buffer = indexBuffer, .size = numIndices * (u32)sizeof(u32) }, cycle);
    SDL_EndGPUCopyPass(copy);
}

static void Store3(f32 out[4], float3 v, f32 w)
{
    out[0] = v.x; out[1] = v.y; out[2] = v.z; out[3] = w;
}

static void DrawPasses(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass, const CaptureJob* job)
{
    u32 width = job->width * job->superSample, height = job->height * job->superSample;
    u32 firstIndex = 0u;
    s32 vertexOffset = 0;
    for (u32 p = 0; p < job->numPasses; p++)
    {
        const CaptureView* view = &job->passes[p].view;
        SDL_SetGPUViewport(pass, &(SDL_GPUViewport){ (f32)(p * width), 0.0f, (f32)width, (f32)height, 0.0f, 1.0f });
        SDL_SetGPUScissor(pass, &(SDL_Rect){ (int)(p * width), 0, (int)width, (int)height });

        CaptureVertexParams camera;
        Store3(camera.right, view->right, 1.0f / Maxf32(view->halfExtent.x, 1.0e-6f));
        Store3(camera.up, view->up, 1.0f / Maxf32(view->halfExtent.y, 1.0e-6f));
        Store3(camera.forward, view->forward, 1.0f / Maxf32(view->halfExtent.z, 1.0e-6f));
        Store3(camera.center, view->center, 0.0f);
        SDL_PushGPUVertexUniformData(cmd, 0, &camera, sizeof(camera));

        for (u32 d = 0; d < job->passes[p].numDraws; d++)
        {
            const CaptureDraw* draw = &job->passes[p].draws[d];
            // key light from the upper left, a weak fill from the right, view space. a portrait turns the key further
            // to the side and takes ambient away: lit from the front the figure reads flat
            CaptureDrawParams params = {
                .tint          = { (f32)(draw->tint & 255u) / 255.0f, (f32)((draw->tint >> 8) & 255u) / 255.0f,
                                   (f32)((draw->tint >> 16) & 255u) / 255.0f, 1.0f },
                .keyDirection  = { -0.47f, 0.66f, 0.59f, 0.68f },
                .fillDirection = { 0.80f, -0.10f, 0.59f, 0.20f },
                .mode          = { job->lit ? 1.0f : 0.0f, draw->alphaCut, draw->normal ? 1.0f : 0.0f, draw->albedo ? job->exposure : 1.0f },
                .ambient       = { 0.40f }
            };
            if (job->portrait)
            {
                SDL_memcpy(params.keyDirection,  (f32[4]){ -0.74f, 0.46f, 0.49f, 0.92f }, sizeof(params.keyDirection));
                SDL_memcpy(params.fillDirection, (f32[4]){ 0.88f, 0.05f, 0.47f, 0.22f }, sizeof(params.fillDirection));
                params.ambient[0] = 0.20f;
            }
            SDL_GPUTextureSamplerBinding maps[2] = {
                { .texture = draw->albedo ? draw->albedo : gCapture.white, .sampler = gCapture.material },
                { .texture = draw->normal ? draw->normal : gCapture.flat, .sampler = gCapture.material }
            };
            SDL_BindGPUFragmentSamplers(pass, 0, maps, 2);
            SDL_PushGPUFragmentUniformData(cmd, 0, &params, sizeof(params));
            SDL_DrawGPUIndexedPrimitives(pass, draw->numIndices, 1, firstIndex, vertexOffset, 0);
            firstIndex += draw->numIndices;
            vertexOffset += (s32)draw->numVertices;
        }
    }
}

static void Resolve(SDL_GPUCommandBuffer* cmd, const CaptureJob* job, SDL_GPUTexture* source, SDL_GPUTexture* output,
                    u32 x, u32 y, float3 fallback)
{
    u32 width = job->width * job->numPasses, height = job->height, super = job->superSample;
    SDL_GPUColorTargetInfo color = { .texture = output, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &color, 1, NULL);
    SDL_SetGPUViewport(pass, &(SDL_GPUViewport){ (f32)x, (f32)y, (f32)width, (f32)height, 0.0f, 1.0f });
    SDL_SetGPUScissor(pass, &(SDL_Rect){ (int)x, (int)y, (int)width, (int)height });
    SDL_BindGPUGraphicsPipeline(pass, gCapture.resolve);

    CaptureResolveParams params = {
        .source = { (f32)(width * super), (f32)(height * super), (f32)super, (f32)job->dilate },
        .target = { (f32)x, (f32)y, (f32)job->width, 0.0f }
    };
    Store3(params.fallback, fallback, 0.0f);
    SDL_BindGPUFragmentSamplers(pass, 0, &(SDL_GPUTextureSamplerBinding){ source, gCapture.point }, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, &params, sizeof(params));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

void MeshCapture_ReleaseKept(void)
{
    if (gKept.color) SDL_ReleaseGPUTexture(g_GPUDevice, gKept.color);
    if (gKept.normal) SDL_ReleaseGPUTexture(g_GPUDevice, gKept.normal);
    if (gKept.depth) SDL_ReleaseGPUTexture(g_GPUDevice, gKept.depth);
    if (gKept.vertices) SDL_ReleaseGPUBuffer(g_GPUDevice, gKept.vertices);
    if (gKept.indices) SDL_ReleaseGPUBuffer(g_GPUDevice, gKept.indices);
    if (gKept.upload) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, gKept.upload);
    gKept = (CaptureKept){ 0 };
}

bool MeshCapture_Run(const CaptureJob* job)
{
    if (!job || !job->numPasses || !job->width || !job->height || !job->superSample) { AX_WARN("empty capture job"); return false; }
    if (!job->target && !job->outColor) { AX_WARN("capture job has no output"); return false; }
    if (!InitPipelines()) return false;

    u32 numVertices = 0u, numIndices = 0u;
    for (u32 p = 0; p < job->numPasses; p++)
        for (u32 d = 0; d < job->passes[p].numDraws; d++)
        {
            numVertices += job->passes[p].draws[d].numVertices;
            numIndices += job->passes[p].draws[d].numIndices;
        }
    if (!numVertices || !numIndices) { AX_WARN("capture job has no triangles"); return false; }

    bool readback = job->outColor != NULL;
    u32 outWidth = job->width * job->numPasses, outHeight = job->height;
    u32 superWidth = outWidth * job->superSample, superHeight = outHeight * job->superSample;
    SDL_GPUTextureUsageFlags sampled = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;

    SDL_GPUTexture* outputs[2] = { NULL, NULL };
    SDL_GPUTransferBuffer* downloads[2] = { NULL, NULL };
    u32 numOutputs = readback ? (job->outNormal ? 2u : 1u) : 0u;
    for (u32 i = 0; i < numOutputs; i++)
    {
        outputs[i] = Target(outWidth, outHeight, CAPTURE_FORMAT, sampled, 1u, "CaptureOutput");
        downloads[i] = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = outWidth * outHeight * 4u });
    }

    u32 vertexBytes = numVertices * (u32)sizeof(CaptureVertex), indexBytes = numIndices * (u32)sizeof(u32);
    bool keep = job->keep && !readback;
    if (keep && (gKept.width != superWidth || gKept.height != superHeight ||
                 gKept.vertexBytes < vertexBytes || gKept.indexBytes < indexBytes)) MeshCapture_ReleaseKept();
    CaptureKept own = { 0 };
    CaptureKept* res = keep ? &gKept : &own;
    if (!res->color)
    {
        res->width = superWidth; res->height = superHeight;
        res->vertexBytes = vertexBytes; res->indexBytes = indexBytes;
        res->color = Target(superWidth, superHeight, CAPTURE_FORMAT, sampled, 1u, "CaptureColor");
        res->normal = Target(superWidth, superHeight, CAPTURE_FORMAT, sampled, 1u, "CaptureNormal");
        res->depth = Target(superWidth, superHeight, CAPTURE_DEPTH_FORMAT,
                            SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, 1u, "CaptureDepth");
        res->vertices = SDL_CreateGPUBuffer(g_GPUDevice,
            &(SDL_GPUBufferCreateInfo){ .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = vertexBytes });
        res->indices = SDL_CreateGPUBuffer(g_GPUDevice,
            &(SDL_GPUBufferCreateInfo){ .usage = SDL_GPU_BUFFERUSAGE_INDEX, .size = indexBytes });
        res->upload = SDL_CreateGPUTransferBuffer(g_GPUDevice, &(SDL_GPUTransferBufferCreateInfo){
            .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = vertexBytes + indexBytes });
    }
    SDL_GPUTexture *color = res->color, *normal = res->normal, *depth = res->depth;
    SDL_GPUBuffer *vertexBuffer = res->vertices, *indexBuffer = res->indices;
    SDL_GPUTransferBuffer* upload = res->upload;

    bool ok = color && normal && depth && vertexBuffer && indexBuffer && upload && (!readback || (outputs[0] && downloads[0]));
    if (ok)
    {
        SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(g_GPUDevice);
        UploadMeshes(cmd, job, numVertices, numIndices, vertexBuffer, indexBuffer, upload, keep);

        SDL_GPUColorTargetInfo targets[2] = {
            { .texture = color,  .cycle = keep, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE },
            { .texture = normal, .cycle = keep, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE }
        };
        SDL_GPUDepthStencilTargetInfo depthInfo = {
            .texture = depth, .cycle = keep, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_DONT_CARE,
            .stencil_load_op = SDL_GPU_LOADOP_DONT_CARE, .stencil_store_op = SDL_GPU_STOREOP_DONT_CARE, .clear_depth = 1.0f
        };
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, targets, 2, &depthInfo);
        SDL_BindGPUGraphicsPipeline(pass, gCapture.draw);
        SDL_BindGPUVertexBuffers(pass, 0, &(SDL_GPUBufferBinding){ .buffer = vertexBuffer }, 1);
        SDL_BindGPUIndexBuffer(pass, &(SDL_GPUBufferBinding){ .buffer = indexBuffer }, SDL_GPU_INDEXELEMENTSIZE_32BIT);
        DrawPasses(cmd, pass, job);
        SDL_EndGPURenderPass(pass);

        float3 black = { 0.0f, 0.0f, 0.0f }, up = { 0.5f, 0.5f, 1.0f };
        if (!readback) Resolve(cmd, job, color, job->target, job->targetX, job->targetY, black);
        else
        {
            Resolve(cmd, job, color, outputs[0], 0u, 0u, black);
            if (numOutputs == 2u) Resolve(cmd, job, normal, outputs[1], 0u, 0u, up);

            SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
            for (u32 i = 0; i < numOutputs; i++)
                SDL_DownloadFromGPUTexture(copy,
                    &(SDL_GPUTextureRegion){ .texture = outputs[i], .w = outWidth, .h = outHeight, .d = 1 },
                    &(SDL_GPUTextureTransferInfo){ .transfer_buffer = downloads[i] });
            SDL_EndGPUCopyPass(copy);
        }

        if (!readback) ok = SDL_SubmitGPUCommandBuffer(cmd);
        else
        {
            SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
            ok = fence && SDL_WaitForGPUFences(g_GPUDevice, true, &fence, 1);
            if (fence) SDL_ReleaseGPUFence(g_GPUDevice, fence);
            for (u32 i = 0; i < numOutputs && ok; i++)
            {
                const void* mapped = SDL_MapGPUTransferBuffer(g_GPUDevice, downloads[i], false);
                ok = mapped != NULL;
                if (!ok) break;
                MemCopy(i ? job->outNormal : job->outColor, mapped, (size_t)outWidth * outHeight * 4u);
                SDL_UnmapGPUTransferBuffer(g_GPUDevice, downloads[i]);
            }
        }
    }
    if (!ok) AX_WARN("capture failed: %s", SDL_GetError());

    // releases are deferred until the gpu is done with them
    for (u32 i = 0; i < numOutputs; i++)
    {
        if (outputs[i]) SDL_ReleaseGPUTexture(g_GPUDevice, outputs[i]);
        if (downloads[i]) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, downloads[i]);
    }
    if (!keep)
    {
        if (color) SDL_ReleaseGPUTexture(g_GPUDevice, color);
        if (normal) SDL_ReleaseGPUTexture(g_GPUDevice, normal);
        if (depth) SDL_ReleaseGPUTexture(g_GPUDevice, depth);
        if (vertexBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, vertexBuffer);
        if (indexBuffer) SDL_ReleaseGPUBuffer(g_GPUDevice, indexBuffer);
        if (upload) SDL_ReleaseGPUTransferBuffer(g_GPUDevice, upload);
    }
    else if (!ok) MeshCapture_ReleaseKept();
    return ok;
}

void MeshCapture_ReloadShaders(void)
{
    if (gCapture.draw) SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, gCapture.draw);
    if (gCapture.resolve) SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, gCapture.resolve);
    gCapture.draw = gCapture.resolve = NULL;
}

void MeshCapture_Destroy(void)
{
    MeshCapture_ReloadShaders();
    MeshCapture_ReleaseKept();
    if (gCapture.material) SDL_ReleaseGPUSampler(g_GPUDevice, gCapture.material);
    if (gCapture.point) SDL_ReleaseGPUSampler(g_GPUDevice, gCapture.point);
    if (gCapture.white) SDL_ReleaseGPUTexture(g_GPUDevice, gCapture.white);
    if (gCapture.flat) SDL_ReleaseGPUTexture(g_GPUDevice, gCapture.flat);
    gCapture = (CaptureDevice){ 0 };
}
