#include "RenderingInternal.h"
#include "Include/ShaderPack.h"
#include "Source/Terrain/TerrainInternal.h"
#include "Include/Slug.h"

SDL_GPUComputePipeline* g_AnimComputePipeline            = NULL;
SDL_GPUComputePipeline* g_CullDrawArgsComputePipeline    = NULL;
SDL_GPUComputePipeline* g_BuildLightGridComputePipeline  = NULL;
SDL_GPUComputePipeline* g_ReconstructNormalComputePipeline = NULL;
SDL_GPUComputePipeline* g_TonemapComputePipeline         = NULL;
SDL_GPUComputePipeline* g_PostSPDComputePipeline          = NULL;
SDL_GPUComputePipeline* g_BloomUpsampleComputePipeline   = NULL;
SDL_GPUComputePipeline* g_DOFGatherComputePipeline        = NULL;
SDL_GPUComputePipeline* g_SkyCompositeComputePipeline = NULL;
SDL_GPUComputePipeline* g_SkyPanoramaComputePipeline  = NULL;
SDL_GPUComputePipeline* g_GodRayComputePipeline       = NULL;
SDL_GPUComputePipeline* g_FroxelInjectComputePipeline    = NULL;
SDL_GPUComputePipeline* g_FroxelIntegrateComputePipeline = NULL;
SDL_GPUComputePipeline* g_AutoExposureAdaptComputePipeline   = NULL;
SDL_GPUComputePipeline* g_HiZBuildComputePipeline        = NULL;
SDL_GPUComputePipeline* g_HiZDownscaleSPDComputePipeline = NULL;
SDL_GPUComputePipeline* g_HBAOComputePipeline            = NULL;
SDL_GPUComputePipeline* g_HBAOBlurComputePipeline        = NULL;
SDL_GPUComputePipeline* g_ContactShadowsComputePipeline  = NULL;
SDL_GPUComputePipeline* g_SSRComputePipeline             = NULL;
SDL_GPUComputePipeline* g_SkyEnvironmentComputePipeline  = NULL;
SDL_GPUComputePipeline* g_SkyIrradianceComputePipeline   = NULL;
SDL_GPUComputePipeline* g_ReflectionProbeFilterComputePipeline     = NULL;
SDL_GPUComputePipeline* g_EnvironmentPrefilterComputePipeline     = NULL;
SDL_GPUComputePipeline* g_MLAAEdgeMaskComputePipeline    = NULL;
SDL_GPUComputePipeline* g_MLAALineLengthComputePipeline  = NULL;
SDL_GPUComputePipeline* g_MLAABlendComputePipeline       = NULL;

static void InitComputePipelines(void)
{
    g_AnimComputePipeline              = ShaderPackCreateCompute("Animation/AnimationCompute");
    g_CullDrawArgsComputePipeline      = ShaderPackCreateCompute("PreProcessing/CullDrawArgsCompute");
    // clustered light culling for the forward shaders and the froxel fog: one workgroup per cluster column
    g_BuildLightGridComputePipeline    = ShaderPackCreateCompute("PreProcessing/BuildLightGridCompute");
    // Forward+ AO helper: reconstructs world normals from the prepass depth for HBAO.
    g_ReconstructNormalComputePipeline = ShaderPackCreateCompute("ReconstructNormalCompute");
    g_HiZBuildComputePipeline          = ShaderPackCreateCompute("PreProcessing/HiZBuildCompute");
    // AMD FFX SPD: whole reduction chain (tex_hiz mip1..mipN) in one dispatch, wave/LDS min-reduction instead of a per-mip loop.
    g_HiZDownscaleSPDComputePipeline   = ShaderPackCreateCompute("PreProcessing/HiZDownscaleSPDCompute");
    g_TonemapComputePipeline           = ShaderPackCreateCompute("PostProcessing/TonemapCompute");
    // AMD FFX SPD: one read of the scene builds the bloom mip chain, the luminance sums and the DOF half res prefilter.
    g_PostSPDComputePipeline           = ShaderPackCreateCompute("PostProcessing/PostSPDCompute");
    g_DOFGatherComputePipeline         = ShaderPackCreateCompute("PostProcessing/DOFGatherCompute");
    g_BloomUpsampleComputePipeline     = ShaderPackCreateCompute("PostProcessing/BloomUpsampleCompute");
    // Sky is shaded here (not in the tonemap) so bloom and auto exposure can see it.
    g_SkyCompositeComputePipeline      = ShaderPackCreateCompute("PostProcessing/SkyCompositeCompute");
#ifdef IS_MOBILE
    g_SkyPanoramaComputePipeline       = ShaderPackCreateCompute("PostProcessing/SkyPanoramaCompute");
#endif
    g_GodRayComputePipeline            = ShaderPackCreateCompute("PostProcessing/GodRayCompute");
    // froxel fog: cascade, point, spot shadow maps, history volume, density noise in, lights / shadow matrices / cascades as buffers
    g_FroxelInjectComputePipeline      = ShaderPackCreateCompute("PostProcessing/FroxelInjectCompute");
    g_FroxelIntegrateComputePipeline   = ShaderPackCreateCompute("PostProcessing/FroxelIntegrateCompute");
    // Auto exposure adaptation from PostSPD's luminance sums + DOF focus, owns the persistent exposure buffer.
    g_AutoExposureAdaptComputePipeline = ShaderPackCreateCompute("PostProcessing/AutoExposureAdaptCompute");
    g_HBAOComputePipeline              = ShaderPackCreateCompute("PostProcessing/HBAOCompute");
    g_HBAOBlurComputePipeline          = ShaderPackCreateCompute("PostProcessing/HBAOBlurCompute");
    g_ContactShadowsComputePipeline    = ShaderPackCreateCompute("PostProcessing/ContactShadowsCompute");
    g_SSRComputePipeline               = ShaderPackCreateCompute("PostProcessing/SSRCompute");
    g_SkyEnvironmentComputePipeline    = ShaderPackCreateCompute("PostProcessing/SkyEnvironmentCompute");
    g_SkyIrradianceComputePipeline     = ShaderPackCreateCompute("PostProcessing/SkyIrradianceCompute");
    g_ReflectionProbeFilterComputePipeline     = ShaderPackCreateCompute("PostProcessing/ReflectionProbeFilterCompute");
    g_EnvironmentPrefilterComputePipeline     = ShaderPackCreateCompute("PostProcessing/EnvironmentPrefilterCompute");
    g_MLAAEdgeMaskComputePipeline      = ShaderPackCreateCompute("PostProcessing/MLAAEdgeMaskCompute");
    g_MLAALineLengthComputePipeline    = ShaderPackCreateCompute("PostProcessing/MLAALineLengthCompute");
    g_MLAABlendComputePipeline         = ShaderPackCreateCompute("PostProcessing/MLAABlendCompute");
}

static void InitSamplers(void)
{
    if (g_RenderState.sampler) return; // nothing in them changes with the pipelines, which are created again on reload

    g_RenderState.sampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter      = SDL_GPU_FILTER_LINEAR,
        .mag_filter      = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode     = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR,
        .address_mode_u  = SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        .address_mode_v  = SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        .address_mode_w  = SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        .min_lod         = 0.0f,
        .max_lod         = 12.0f
    });

    g_RenderState.hiZSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter      = SDL_GPU_FILTER_NEAREST,
        .mag_filter      = SDL_GPU_FILTER_NEAREST,
        .mipmap_mode     = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .min_lod         = 0.0f,
        .max_lod         = 32.0f
    });
    g_RenderState.linearClampSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter      = SDL_GPU_FILTER_LINEAR,
        .mag_filter      = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode     = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .min_lod         = 0.0f,
        .max_lod         = 0.0f
    });
    g_RenderState.linearMipClampSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter      = SDL_GPU_FILTER_LINEAR,
        .mag_filter      = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode     = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR,
        .address_mode_u  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .min_lod         = 0.0f,
        .max_lod         = (f32)(SSR_MIP_COUNT - 1u)
    });
    g_RenderState.skyEnvSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter      = SDL_GPU_FILTER_LINEAR,
        .mag_filter      = SDL_GPU_FILTER_LINEAR,
        .mipmap_mode     = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR,
        .address_mode_u  = SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        .address_mode_v  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .min_lod         = 0.0f,
        .max_lod         = (f32)(SKY_ENV_MIP_COUNT - 1u)
    });

    g_RenderState.shadowSampler = SDL_CreateGPUSampler(g_GPUDevice, &(SDL_GPUSamplerCreateInfo){
        .min_filter      = SDL_GPU_FILTER_NEAREST,
        .mag_filter      = SDL_GPU_FILTER_NEAREST,
        .mipmap_mode     = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
        .address_mode_u  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_v  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .address_mode_w  = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        .min_lod         = 0.0f,
        .max_lod         = SHADOW_CASCADE_COUNT
    });
}

static void InitLinePipeline(void)
{
    SDL_GPUShader* vertex_shader   = ShaderPackCreateVertex("LineDebugVert");
    SDL_GPUShader* fragment_shader = ShaderPackCreateFragment("LineDebugFrag");

    const SDL_GPUVertexAttribute vertex_attributes[2] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_FLOAT3, .offset = 0 },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_UINT, .offset = sizeof(f32) * 3 }
    };

    SDL_GPUTextureFormat colorFormat = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    SDL_GPUGraphicsPipelineCreateInfo pipelinedesc = {
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_LINELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = colorFormat },
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target  = true
        },
        .multisample_state  = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){
                0, sizeof(LineVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0
            },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = vertex_attributes,
            .num_vertex_attributes = ARRAY_SIZE(vertex_attributes)
        }
    };

    g_RenderState.linePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &pipelinedesc);
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
}

// gizmo overlay: same shaders and vertex format as the debug lines, but triangles
// (the gizmo builds camera facing quads for thick lines) and no depth target so it
// always draws on top
static void InitGizmoLinePipeline(void)
{
    SDL_GPUShader* vertex_shader   = ShaderPackCreateVertex("LineDebugVert");
    SDL_GPUShader* fragment_shader = ShaderPackCreateFragment("LineDebugFrag");

    const SDL_GPUVertexAttribute vertex_attributes[2] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_FLOAT3, .offset = 0 },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_UINT, .offset = sizeof(f32) * 3 }
    };

    g_GizmoLinePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM }
        },
        .multisample_state  = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){
                0, sizeof(LineVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0
            },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = vertex_attributes,
            .num_vertex_attributes = ARRAY_SIZE(vertex_attributes)
        }
    });
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
}

SDL_GPUGraphicsPipeline* g_OutlinePipeline;
SDL_GPUGraphicsPipeline* g_GizmoLinePipeline;
SDL_GPUGraphicsPipeline* g_TerrainTrianglePipeline;
SDL_GPUGraphicsPipeline* g_TerrainTriangleWirePipeline;
SDL_GPUGraphicsPipeline* g_TerrainTriangleDepthPipeline;
SDL_GPUGraphicsPipeline* g_TerrainTriangleShadowPipeline;

static void InitTerrainTrianglePipeline(void)
{
    SDL_GPUShader* vertex_shader   = ShaderPackCreateVertex("TerrainChunkVert");
    SDL_GPUShader* fragment_shader = ShaderPackCreateFragment("TerrainChunkFrag");

    const SDL_GPUVertexAttribute vertex_attributes[3] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_UINT,  .offset = offsetof(tVertex, position) },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_UINT,  .offset = offsetof(tVertex, normal) },
        { .location = 2, .buffer_slot = 0, .format = VFORMAT_UINT,  .offset = offsetof(tVertex, materials) },
    };

    SDL_GPUGraphicsPipelineCreateInfo colorDesc = {
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT },
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target  = true
        },
        .rasterizer_state = (SDL_GPURasterizerState){ .cull_mode = SDL_GPU_CULLMODE_NONE },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = g_RenderState.sceneSampleCount },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){
                0, sizeof(tVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0
            },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = vertex_attributes,
            .num_vertex_attributes = ARRAY_SIZE(vertex_attributes)
        }
    };
    g_TerrainTrianglePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &colorDesc);
    // wireframe debug view: the depth prepass stays filled, so the edges get a depth bias toward the camera
    colorDesc.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_LINE;
    colorDesc.rasterizer_state.enable_depth_bias = true;
    colorDesc.rasterizer_state.depth_bias_constant_factor = 2.0f;
    colorDesc.rasterizer_state.depth_bias_slope_factor = 2.0f;
    g_TerrainTriangleWirePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &colorDesc);

    SDL_GPUShader* depth_fragment_shader = ShaderPackCreateFragment("TerrainDepthOnlyFrag");
    SDL_GPUGraphicsPipelineCreateInfo depthDesc = {
        .vertex_shader   = vertex_shader,
        .fragment_shader = depth_fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT },
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target  = true
        },
        .rasterizer_state = (SDL_GPURasterizerState){ .cull_mode = SDL_GPU_CULLMODE_NONE },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){
                0, sizeof(tVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0
            },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = vertex_attributes,
            .num_vertex_attributes = ARRAY_SIZE(vertex_attributes)
        }
    };
    g_TerrainTriangleDepthPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &depthDesc);
    // shadow maps are standard-Z, unlike the reversed-Z camera depth
    depthDesc.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    depthDesc.target_info.depth_stencil_format = g_ShadowDepthFormat;
    SDL_GPUShader* shadow_fragment_shader = ShaderPackCreateShader("TerrainShadowFrag", SDL_GPU_SHADERSTAGE_FRAGMENT, "shadowFrag");
    depthDesc.fragment_shader = shadow_fragment_shader;
    g_TerrainTriangleShadowPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &depthDesc);
    SDL_ReleaseGPUShader(g_GPUDevice, shadow_fragment_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, depth_fragment_shader);
}

// editor selection outline: the selected primitive re-draws as an inverted hull, the
// vertex shader grows it along the normals (ported from the old engine's outline)
static void InitOutlinePipeline(void)
{
    SDL_GPUShader* vertex_shader   = ShaderPackCreateVertex("OutlineVert");
    SDL_GPUShader* fragment_shader = ShaderPackCreateFragment("OutlineFrag");

    const SDL_GPUVertexAttribute vertex_attributes[3] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_UINT2,  .offset = offsetof(AVertex, position) },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_UINT,   .offset = offsetof(AVertex, octTbn)   },
        { .location = 2, .buffer_slot = 0, .format = VFORMAT_HALF2,  .offset = offsetof(AVertex, texCoord) }
    };

    g_OutlinePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM },
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target  = true
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        // front face culling keeps only the back of the grown hull, the scene depth hides
        // the interior so a silhouette ring remains (replaces the old stencil masking)
        .rasterizer_state = (SDL_GPURasterizerState){
            .cull_mode  = SDL_GPU_CULLMODE_FRONT,
            .front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE
        },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test  = true,
            .enable_depth_write = false,
            .compare_op         = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
        },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){
                0, sizeof(AVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0
            },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = vertex_attributes,
            .num_vertex_attributes = ARRAY_SIZE(vertex_attributes)
        }
    });
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
}

static void InitSlugPipeline(void)
{
    SDL_GPUShader* vertex_shader     = ShaderPackCreateVertex("UI/SlugVert");
    SDL_GPUShader* fragment_shader   = ShaderPackCreateFragment("UI/SlugFrag");
    
    SDL_GPUShader* vertex_2d_shader = ShaderPackCreateShader("Slug2DVert", SDL_GPU_SHADERSTAGE_VERTEX, "vert2d");

    const SDL_GPUVertexAttribute vertex_attributes[6] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_FLOAT4, .offset = offsetof(SlugVertex, pos)   },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_FLOAT4, .offset = offsetof(SlugVertex, tex)   },
        { .location = 2, .buffer_slot = 0, .format = VFORMAT_FLOAT4, .offset = offsetof(SlugVertex, jac)   },
        { .location = 3, .buffer_slot = 0, .format = VFORMAT_FLOAT4, .offset = offsetof(SlugVertex, band)  },
        { .location = 4, .buffer_slot = 0, .format = VFORMAT_UINT  , .offset = offsetof(SlugVertex, color) },
        { .location = 5, .buffer_slot = 0, .format = VFORMAT_F32   , .offset = offsetof(SlugVertex, z)     }
    };
    SDL_GPUColorTargetDescription colorTarget = {
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .blend_state = {
            .enable_blend = true,
            .color_write_mask = 0xF,
            .color_blend_op = SDL_GPU_BLENDOP_ADD,
            .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA
        }
    };

    SDL_GPUGraphicsPipelineCreateInfo pipelinedesc = {
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &colorTarget
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){ 0, sizeof(SlugVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0 },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = vertex_attributes,
            .num_vertex_attributes = ARRAY_SIZE(vertex_attributes)
        }
    };

    g_RenderState.slugPipeline   = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &pipelinedesc);
    // 2d text draws over the swapchain after the scene upscale blit
    colorTarget.format           = SDL_GetGPUSwapchainTextureFormat(g_GPUDevice, g_SDLWindow);
    pipelinedesc.vertex_shader   = vertex_2d_shader;
    g_RenderState.slug2DPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &pipelinedesc);
    colorTarget.format           = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    pipelinedesc.vertex_shader   = vertex_shader;

    pipelinedesc.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    pipelinedesc.target_info.has_depth_stencil_target = true;
    pipelinedesc.depth_stencil_state = (SDL_GPUDepthStencilState){
        .enable_depth_test  = true,
        .enable_depth_write = false,
        .compare_op         = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL
    };
    g_RenderState.slugDepthPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &pipelinedesc);
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_2d_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
}

static void InitUIShapePipeline(void)
{
    SDL_GPUShader* vertex_shader   = ShaderPackCreateVertex("UI/UIShapeVert");
    SDL_GPUShader* fragment_shader = ShaderPackCreateFragment("UI/UIShapeFrag");

    SDL_GPUColorTargetDescription colorTarget = {
        .format = SDL_GetGPUSwapchainTextureFormat(g_GPUDevice, g_SDLWindow), // ui renders to the swapchain at native resolution
        .blend_state = {
            .enable_blend = true,
            .color_write_mask = 0xF,
            .color_blend_op = SDL_GPU_BLENDOP_ADD,
            .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA
        }
    };

    SDL_GPUGraphicsPipelineCreateInfo pipelinedesc = {
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &colorTarget
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 }
    };

    g_RenderState.uiShapePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &pipelinedesc);
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
}

static void InitUIImagePipeline(void)
{
    SDL_GPUShader* vertex_shader   = ShaderPackCreateVertex("UI/UIImageVert");
    SDL_GPUShader* fragment_shader = ShaderPackCreateFragment("UI/UIImageFrag");

    SDL_GPUColorTargetDescription colorTarget = {
        .format = SDL_GetGPUSwapchainTextureFormat(g_GPUDevice, g_SDLWindow), // ui renders to the swapchain at native resolution
        .blend_state = {
            .enable_blend = true,
            .color_write_mask = 0xF,
            .color_blend_op = SDL_GPU_BLENDOP_ADD,
            .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA
        }
    };

    g_RenderState.uiImagePipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &(SDL_GPUGraphicsPipelineCreateInfo){
        .vertex_shader   = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &colorTarget
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 }
    });
    SDL_ReleaseGPUShader(g_GPUDevice, vertex_shader);
    SDL_ReleaseGPUShader(g_GPUDevice, fragment_shader);
}

// Forward+ opaque pipelines. Single HDR color target,
// depth EQUAL for prepass reuse, or LESS_OR_EQUAL when MSAA uses a separate depth target. The fragment
// stage binds 8 sampled textures (material pages + shadow atlases + AO/contact) and 7 storage
// buffers (materials, descriptors, lights, light grid/index, point/spot shadow matrices),
// the surface shader an 8th one with the shadow cascades.
static void InitForwardPipelines(void)
{
    SDL_GPUShader* sur_vert = ShaderPackCreateVertex("SurfaceForwardVert");
    SDL_GPUShader* sur_frag = ShaderPackCreateFragment("SurfaceForwardFrag");
    SDL_GPUShader* ski_vert = ShaderPackCreateVertex("SkinnedForwardVert");
    SDL_GPUShader* ski_frag = ShaderPackCreateFragment("SkinnedForwardFrag");

    const SDL_GPUVertexAttribute sur_attributes[3] = {
        { .location = 0, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT2, .offset = offsetof(AVertex, position) },
        { .location = 1, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT,  .offset = offsetof(AVertex, octTbn)   },
        { .location = 2, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_HALF2, .offset = offsetof(AVertex, texCoord) }
    };
    const SDL_GPUVertexAttribute ski_attributes[5] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_HALF4,  .offset = 0 },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_UINT,   .offset = offsetof(ASkinedVertex, octTbn)   },
        { .location = 2, .buffer_slot = 0, .format = VFORMAT_HALF2,  .offset = offsetof(ASkinedVertex, texCoord) },
        { .location = 3, .buffer_slot = 0, .format = VFORMAT_UBYTE4, .offset = offsetof(ASkinedVertex, joints)   },
        { .location = 4, .buffer_slot = 0, .format = VFORMAT_UINT,   .offset = offsetof(ASkinedVertex, weights)  }
    };

    SDL_GPUCompareOp opaqueCompareOp = g_RenderState.sceneSampleCount == SDL_GPU_SAMPLECOUNT_1 ?
                                      SDL_GPU_COMPAREOP_EQUAL : SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;

    SDL_GPUGraphicsPipelineCreateInfo desc = {
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT },
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target  = true
        },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test  = true,
            .enable_depth_write = g_RenderState.sceneSampleCount != SDL_GPU_SAMPLECOUNT_1,
            .compare_op         = opaqueCompareOp
        },
        .multisample_state  = (SDL_GPUMultisampleState){ .sample_count = g_RenderState.sceneSampleCount },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){ 0, sizeof(AVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0 },
            .num_vertex_buffers    = 1,
            .vertex_attributes     = sur_attributes,
            .num_vertex_attributes = ARRAY_SIZE(sur_attributes)
        }
    };

    desc.vertex_shader   = sur_vert;
    desc.fragment_shader = sur_frag;
    g_RenderState.surface.forwardPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &desc);

    SDL_GPUShader* leaf_vert = ShaderPackCreateVertex("FoliageForwardVert");
    SDL_GPUShader* leaf_frag = ShaderPackCreateFragment("FoliageForwardFrag");
    desc.vertex_shader   = leaf_vert;
    desc.fragment_shader = leaf_frag;
    g_RenderState.leafForwardPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &desc);
    desc.vertex_shader   = sur_vert;
    desc.fragment_shader = sur_frag;

    SDL_GPUColorTargetDescription transparentColorTarget = {
        .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
        .blend_state = {
            .enable_blend = true,
            .color_write_mask = 0xF,
            .color_blend_op = SDL_GPU_BLENDOP_ADD,
            .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA
        }
    };
    desc.target_info.color_target_descriptions = &transparentColorTarget;
    desc.depth_stencil_state.enable_depth_write = false;
    desc.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
    SDL_GPUShader* transparent_frag = ShaderPackCreateFragment("TransparentForwardFrag"); // SurfaceForward without SSR
    desc.fragment_shader = transparent_frag;
    g_RenderState.transparentForwardPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &desc);
    desc.fragment_shader = sur_frag;
    SDL_ReleaseGPUShader(g_GPUDevice, transparent_frag);

    // with msaa the forward pass cannot reuse the 1 sample prepass depth, and a shader that discards
    // and writes depth is shaded before it is depth tested. foliage overlaps so much that it pays to
    // draw its depth first and shade only the visible pixels
    if (g_RenderState.sceneSampleCount != SDL_GPU_SAMPLECOUNT_1)
    {
        desc.target_info.color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT };
        desc.depth_stencil_state.enable_depth_write = false;
        desc.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_EQUAL;
        desc.vertex_shader   = leaf_vert;
        desc.fragment_shader = leaf_frag;
        g_RenderState.foliageForwardPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &desc);

        SDL_GPUShader* depth_vert = ShaderPackCreateVertex("FoliageDepthOnlyVert");
        SDL_GPUShader* depth_frag = ShaderPackCreateFragment("SurfaceDepthOnlyFrag");
        desc.vertex_shader   = depth_vert;
        desc.fragment_shader = depth_frag;
        desc.target_info.color_target_descriptions = &(SDL_GPUColorTargetDescription){
            .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
            .blend_state = { .enable_color_write_mask = true, .color_write_mask = 0 }
        };
        desc.depth_stencil_state.enable_depth_write = true;
        desc.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
        g_RenderState.foliageDepthPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &desc);
        SDL_ReleaseGPUShader(g_GPUDevice, depth_vert); SDL_ReleaseGPUShader(g_GPUDevice, depth_frag);
    }

    desc.vertex_shader   = ski_vert;
    desc.fragment_shader = ski_frag;
    desc.target_info.color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT };
    desc.depth_stencil_state.enable_depth_write = g_RenderState.sceneSampleCount != SDL_GPU_SAMPLECOUNT_1;
    desc.depth_stencil_state.compare_op = opaqueCompareOp;
    desc.vertex_input_state = (SDL_GPUVertexInputState){
        .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){ 0, sizeof(ASkinedVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0 },
        .num_vertex_buffers    = 1,
        .vertex_attributes     = ski_attributes,
        .num_vertex_attributes = ARRAY_SIZE(ski_attributes)
    };
    g_RenderState.skinned.forwardPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &desc);

    SDL_ReleaseGPUShader(g_GPUDevice, leaf_vert); SDL_ReleaseGPUShader(g_GPUDevice, leaf_frag);
    SDL_ReleaseGPUShader(g_GPUDevice, sur_vert); SDL_ReleaseGPUShader(g_GPUDevice, sur_frag);
    SDL_ReleaseGPUShader(g_GPUDevice, ski_vert); SDL_ReleaseGPUShader(g_GPUDevice, ski_frag);
}

static void CreatePipelineWithDesc(RenderSetShared* buffers, SDL_GPUGraphicsPipelineCreateInfo* desc,
                                   SDL_GPUShader* vertexDepth, SDL_GPUShader* fragmentDepth,
                                   SDL_GPUShader* vertexShadow, SDL_GPUShader* fragmentShadow,
                                   SDL_GPUShader* pointShadowVertex, SDL_GPUShader* pointShadowFragment,
                                   SDL_GPUShader* spotShadowVertex, SDL_GPUShader* spotShadowFragment)
{
    // The camera depth pre-pass uses reversed-Z (GREATER_OR_EQUAL); the shadow passes below
    // render to standard-Z shadow maps and keep LESS_OR_EQUAL (the desc's incoming value).
    desc->vertex_shader     = vertexDepth; desc->fragment_shader = fragmentDepth;
    desc->depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
    buffers->depthPipeline  = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, desc);
    desc->depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    desc->target_info.depth_stencil_format = g_ShadowDepthFormat; // the shadow maps' depth attachment
    desc->vertex_shader     = vertexShadow; desc->fragment_shader = fragmentShadow;
    buffers->shadowPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, desc);
    desc->vertex_shader     = pointShadowVertex; desc->fragment_shader = pointShadowFragment;
    buffers->pointShadowPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, desc);
    desc->vertex_shader     = spotShadowVertex; desc->fragment_shader = spotShadowFragment;
    buffers->spotShadowPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, desc);
    SDL_ReleaseGPUShader(g_GPUDevice, vertexDepth);       SDL_ReleaseGPUShader(g_GPUDevice, fragmentDepth);
    SDL_ReleaseGPUShader(g_GPUDevice, vertexShadow);      SDL_ReleaseGPUShader(g_GPUDevice, fragmentShadow);
    SDL_ReleaseGPUShader(g_GPUDevice, pointShadowVertex); SDL_ReleaseGPUShader(g_GPUDevice, pointShadowFragment);
    SDL_ReleaseGPUShader(g_GPUDevice, spotShadowVertex);  SDL_ReleaseGPUShader(g_GPUDevice, spotShadowFragment);
}

static void InitDepthOnlyPipelines(void)
{
    SDL_GPUShader* sur_ver               = ShaderPackCreateVertex("SurfaceDepthOnlyVert");
    SDL_GPUShader* ski_ver               = ShaderPackCreateVertex("SkinnedDepthOnlyVert");
    SDL_GPUShader* sur_frag              = ShaderPackCreateFragment("SurfaceDepthOnlyFrag");
    SDL_GPUShader* ski_frag              = ShaderPackCreateFragment("SkinnedDepthOnlyFrag");
    SDL_GPUShader* sur_shadow_ver        = ShaderPackCreateVertex("Shadow/SurfaceShadowDepthOnlyVert");
    SDL_GPUShader* ski_shadow_ver        = ShaderPackCreateVertex("Shadow/SkinnedShadowDepthOnlyVert");
    SDL_GPUShader* sur_shadow_frag       = ShaderPackCreateFragment("Shadow/SurfaceShadowDepthOnlyFrag");
    SDL_GPUShader* ski_shadow_frag       = ShaderPackCreateFragment("Shadow/SkinnedShadowDepthOnlyFrag");
    SDL_GPUShader* sur_point_shadow_ver  = ShaderPackCreateVertex("Shadow/SurfacePointShadowDepthOnlyVert");
    SDL_GPUShader* ski_point_shadow_ver  = ShaderPackCreateVertex("Shadow/SkinnedPointShadowDepthOnlyVert");
    SDL_GPUShader* sur_spot_shadow_ver   = ShaderPackCreateVertex("Shadow/SurfaceSpotShadowDepthOnlyVert");
    SDL_GPUShader* ski_spot_shadow_ver   = ShaderPackCreateVertex("Shadow/SkinnedSpotShadowDepthOnlyVert");
    SDL_GPUShader* sur_point_shadow_frag = ShaderPackCreateFragment("Shadow/SurfacePointShadowDepthOnlyFrag");
    SDL_GPUShader* ski_point_shadow_frag = ShaderPackCreateFragment("Shadow/SkinnedPointShadowDepthOnlyFrag");
    SDL_GPUShader* sur_spot_shadow_frag  = ShaderPackCreateFragment("Shadow/SurfacePointShadowDepthOnlyFrag");
    SDL_GPUShader* ski_spot_shadow_frag  = ShaderPackCreateFragment("Shadow/SkinnedPointShadowDepthOnlyFrag");

    const SDL_GPUVertexAttribute sur_attributes[3] = {
        { .location = 0, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT2,  .offset = offsetof(AVertex, position) },
        { .location = 1, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_UINT,   .offset = offsetof(AVertex, octTbn)   },
        { .location = 2, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_HALF2,  .offset = offsetof(AVertex, texCoord) }
    };
    const SDL_GPUVertexAttribute ski_attributes[5] = {
        { .location = 0, .buffer_slot = 0, .format = VFORMAT_HALF4,  .offset = 0 },
        { .location = 1, .buffer_slot = 0, .format = VFORMAT_UINT,   .offset = offsetof(ASkinedVertex, octTbn)   },
        { .location = 2, .buffer_slot = 0, .format = VFORMAT_HALF2,  .offset = offsetof(ASkinedVertex, texCoord) },
        { .location = 3, .buffer_slot = 0, .format = VFORMAT_UBYTE4, .offset = offsetof(ASkinedVertex, joints)   },
        { .location = 4, .buffer_slot = 0, .format = VFORMAT_UINT,   .offset = offsetof(ASkinedVertex, weights)  }
    };

    SDL_GPUGraphicsPipelineCreateInfo sur_desc = {
        .primitive_type  = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info     = (SDL_GPUGraphicsPipelineTargetInfo){
            .num_color_targets         = 1,
            .color_target_descriptions = &(SDL_GPUColorTargetDescription){ .format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT },
            .depth_stencil_format      = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target  = true
        },
        .depth_stencil_state = (SDL_GPUDepthStencilState){
            .enable_depth_test  = true,
            .enable_depth_write = true,
            .compare_op         = SDL_GPU_COMPAREOP_LESS_OR_EQUAL
        },
        .multisample_state = (SDL_GPUMultisampleState){ .sample_count = SDL_GPU_SAMPLECOUNT_1 },
        .vertex_input_state = (SDL_GPUVertexInputState){
            .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){ 0, sizeof(AVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0 },
            .num_vertex_buffers = 1,
            .vertex_attributes = sur_attributes,
            .num_vertex_attributes = ARRAY_SIZE(sur_attributes)
        }
    };
    SDL_GPUGraphicsPipelineCreateInfo ski_desc = sur_desc;
    ski_desc.vertex_input_state = (SDL_GPUVertexInputState){
        .vertex_buffer_descriptions = &(SDL_GPUVertexBufferDescription){ 0, sizeof(ASkinedVertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0 },
        .num_vertex_buffers = 1,
        .vertex_attributes = ski_attributes,
        .num_vertex_attributes = ARRAY_SIZE(ski_attributes)
    };

    SDL_GPUShader* leaf_ver        = ShaderPackCreateVertex("FoliageDepthOnlyVert");
    SDL_GPUShader* leaf_shadow_ver = ShaderPackCreateVertex("Shadow/FoliageShadowDepthOnlyVert");
    SDL_GPUGraphicsPipelineCreateInfo leaf_desc = sur_desc;
    leaf_desc.vertex_shader   = leaf_ver;
    leaf_desc.fragment_shader = sur_frag;
    leaf_desc.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL; // reversed-Z camera depth
    g_RenderState.leafDepthPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &leaf_desc);
    leaf_desc.vertex_shader   = leaf_shadow_ver;
    leaf_desc.fragment_shader = sur_shadow_frag;
    leaf_desc.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    leaf_desc.target_info.depth_stencil_format = g_ShadowDepthFormat;
    g_RenderState.leafShadowPipeline = SDL_CreateGPUGraphicsPipeline(g_GPUDevice, &leaf_desc);
    SDL_ReleaseGPUShader(g_GPUDevice, leaf_ver); SDL_ReleaseGPUShader(g_GPUDevice, leaf_shadow_ver);

    CreatePipelineWithDesc(&g_RenderState.surface, &sur_desc, sur_ver, sur_frag, sur_shadow_ver, sur_shadow_frag, sur_point_shadow_ver, sur_point_shadow_frag, sur_spot_shadow_ver, sur_spot_shadow_frag);
    CreatePipelineWithDesc(&g_RenderState.skinned, &ski_desc, ski_ver, ski_frag, ski_shadow_ver, ski_shadow_frag, ski_point_shadow_ver, ski_point_shadow_frag, ski_spot_shadow_ver, ski_spot_shadow_frag);
}
extern void InitShadows();

void InitRenderPipelines(void)
{
    InitSamplers();
    InitForwardPipelines();
    InitDepthOnlyPipelines();
    InitShadows();
    InitLinePipeline();
    InitGizmoLinePipeline();
    InitTerrainTrianglePipeline();
    InitOutlinePipeline();
    InitSlugPipeline();
    InitUIShapePipeline();
    InitUIImagePipeline();
    InitComputePipelines();
    Particles_CreatePipelines();
}

extern void DestroyShadows();

static void DestroyRenderSetBufferPipelines(RenderSetShared buffer)
{
    if (buffer.forwardPipeline)     SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, buffer.forwardPipeline);
    if (buffer.shadowPipeline)      SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, buffer.shadowPipeline);
    if (buffer.depthPipeline)       SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, buffer.depthPipeline);
    if (buffer.pointShadowPipeline) SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, buffer.pointShadowPipeline);
    if (buffer.spotShadowPipeline)  SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, buffer.spotShadowPipeline);
}

void DestroyRenderPipelines(void)
{
    DestroyShadows();
    Particles_DestroyPipelines();
    DestroyRenderSetBufferPipelines(g_RenderState.surface);
    DestroyRenderSetBufferPipelines(g_RenderState.skinned);
    
	if (g_RenderState.linePipeline)          SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.linePipeline);
    if (g_OutlinePipeline)                   SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_OutlinePipeline);
    if (g_GizmoLinePipeline)                 SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_GizmoLinePipeline);
    if (g_TerrainTrianglePipeline)           SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_TerrainTrianglePipeline);
    if (g_TerrainTriangleWirePipeline)       SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_TerrainTriangleWirePipeline);
    if (g_TerrainTriangleDepthPipeline)      SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_TerrainTriangleDepthPipeline);
    if (g_TerrainTriangleShadowPipeline)     SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_TerrainTriangleShadowPipeline);
    if (g_RenderState.slugPipeline)          SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.slugPipeline);
    if (g_RenderState.slug2DPipeline)        SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.slug2DPipeline);
    if (g_RenderState.slugDepthPipeline)     SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.slugDepthPipeline);
    if (g_RenderState.uiShapePipeline)       SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.uiShapePipeline);
    if (g_RenderState.uiImagePipeline)       SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.uiImagePipeline);
    if (g_RenderState.transparentForwardPipeline) SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.transparentForwardPipeline);
    if (g_RenderState.leafForwardPipeline)        SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.leafForwardPipeline);
    if (g_RenderState.leafDepthPipeline)          SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.leafDepthPipeline);
    if (g_RenderState.leafShadowPipeline)         SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.leafShadowPipeline);
    if (g_RenderState.foliageDepthPipeline)       SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.foliageDepthPipeline);
    if (g_RenderState.foliageForwardPipeline)     SDL_ReleaseGPUGraphicsPipeline(g_GPUDevice, g_RenderState.foliageForwardPipeline);
    g_RenderState.foliageDepthPipeline = g_RenderState.foliageForwardPipeline = NULL; // only recreated with msaa
    
    if (g_AnimComputePipeline)             SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_AnimComputePipeline);
    if (g_CullDrawArgsComputePipeline)     SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_CullDrawArgsComputePipeline);
    if (g_BuildLightGridComputePipeline)   SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_BuildLightGridComputePipeline);
    if (g_ReconstructNormalComputePipeline) SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_ReconstructNormalComputePipeline);
    if (g_TonemapComputePipeline)          SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_TonemapComputePipeline);
    if (g_PostSPDComputePipeline)          SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_PostSPDComputePipeline);
    if (g_BloomUpsampleComputePipeline)    SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_BloomUpsampleComputePipeline);
    if (g_DOFGatherComputePipeline)        SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_DOFGatherComputePipeline);
    if (g_AutoExposureAdaptComputePipeline)   SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_AutoExposureAdaptComputePipeline);
    if (g_SkyCompositeComputePipeline)        SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_SkyCompositeComputePipeline);
    if (g_SkyPanoramaComputePipeline)         SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_SkyPanoramaComputePipeline);
    if (g_GodRayComputePipeline)              SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_GodRayComputePipeline);
    if (g_FroxelInjectComputePipeline)        SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_FroxelInjectComputePipeline);
    if (g_FroxelIntegrateComputePipeline)     SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_FroxelIntegrateComputePipeline);
    if (g_HiZBuildComputePipeline)         SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_HiZBuildComputePipeline);
    if (g_HiZDownscaleSPDComputePipeline)  SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_HiZDownscaleSPDComputePipeline);
    if (g_HBAOComputePipeline)             SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_HBAOComputePipeline);
    if (g_HBAOBlurComputePipeline)         SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_HBAOBlurComputePipeline);
    if (g_ContactShadowsComputePipeline)   SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_ContactShadowsComputePipeline);
    if (g_SSRComputePipeline)              SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_SSRComputePipeline);
    if (g_SkyEnvironmentComputePipeline)   SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_SkyEnvironmentComputePipeline);
    if (g_SkyIrradianceComputePipeline)    SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_SkyIrradianceComputePipeline);
    if (g_ReflectionProbeFilterComputePipeline)     SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_ReflectionProbeFilterComputePipeline);
    if (g_EnvironmentPrefilterComputePipeline)      SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_EnvironmentPrefilterComputePipeline);
    if (g_MLAAEdgeMaskComputePipeline)     SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_MLAAEdgeMaskComputePipeline);
    if (g_MLAALineLengthComputePipeline)   SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_MLAALineLengthComputePipeline);
    if (g_MLAABlendComputePipeline)        SDL_ReleaseGPUComputePipeline(g_GPUDevice, g_MLAABlendComputePipeline);
}
