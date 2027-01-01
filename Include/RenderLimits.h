#ifndef RENDER_LIMITS_H
#define RENDER_LIMITS_H

// shared by C and HLSL, CompileShaders.py rebuilds every shader that includes this file when it changes

// 1: terrain height maps also drive parallax occlusion mapping (desktop only), needs a C build and a shader compile.
// off: up to 20 height lookups per pixel for little visible gain. the height blend between layers works either way
#define TERRAIN_PARALLAX 0

// scene textures (the images packed into the texture pages) lose their top mips on android and web: width and
// height are divided by 2^this, android 2 = quarter resolution, web 1 = half. TEXTURE_PAGE_SIZE (Graphics.h)
// and the shader's page texel size follow it
#if defined(IS_MOBILE) && !defined(IS_WEB)
#define SCENE_TEXTURE_MIP_SKIP 2
#elif defined(IS_WEB)
#define SCENE_TEXTURE_MIP_SKIP 1
#else
#define SCENE_TEXTURE_MIP_SKIP 0
#endif

#ifdef IS_MOBILE
// phones share ram with the gpu: these fixed size buffers are all committed at startup (the gameplay scene stays far below)
#define MAX_ENTITY              (65535)
#elif defined(IS_WEB)
// every render set reserves its arrays for this many, they have to fit the 512 MB web heap (TLSF_MEMORY_SIZE)
#define MAX_ENTITY              (65535*2)
#else
#define MAX_ENTITY              (65535*8) /* 65k*2 */
#endif
#define MAX_GROUP               (MAX_ENTITY >> 1)
#define MAX_BUNDLES             (MAX_ENTITY >> 2)
#define MESH_LOD_COUNT          3u

#define SHADOW_MAP_SIZE            1024u /* default sun shadow map size, cascades are mips of one texture: 1024, 512, 256 */
#ifdef IS_MOBILE
#define SHADOW_MAP_SIZE_ULTRA      1024u
#else
#define SHADOW_MAP_SIZE_ULTRA      2048u /* only the Ultra preset, g_RenderSettings.shadowMapSize */
#endif
#define SHADOW_CASCADE_COUNT      3u
#define SHADOW_DISTANT_INDEX       SHADOW_CASCADE_COUNT        /* the distant shadow map's matrix follows the cascades' */
#define SHADOW_MATRIX_COUNT        (SHADOW_CASCADE_COUNT + 1u) /* cascades + the distant shadow map */
#define SKY_ENV_WIDTH              128u /* sky environment for image based lighting (SkyEnvironmentCompute.hlsl), plain equirect */
#define SKY_ENV_HEIGHT             64u
#define SKY_ENV_MIP_COUNT          5u   /* 128x64 down to 8x4, roughness picks the mip. one 16x16 group reduction */
#define SKY_IRRADIANCE_WIDTH       32u  /* cosine convolved sky, the diffuse ambient (SkyIrradianceCompute.hlsl) */
#define SKY_IRRADIANCE_HEIGHT      16u
#define MAX_REFLECTION_PROBES      16u  /* per scene, the forward shaders loop them from a uniform block */
#define REFLECTION_PROBE_FACE_SIZE 128u /* cube face capture, filtered into a SKY_ENV sized equirect per probe */
#define SSR_MIP_COUNT              5u /* half res reflection + 4 box filtered mips, written by one 16x16 group pass (SSRCompute.hlsl) */
#define SKY_PANORAMA_WIDTH         512u /* IS_MOBILE sky panorama (SkyPanoramaCompute.hlsl), 1 MB of rgba16f */
#define SKY_PANORAMA_HEIGHT        256u
#define SHADOW_MAX_DISTANCE        90.0f
#define SHADOW_CASCADE_BLEND       0.1f /* fraction of the split distance cross faded into the next cascade */
#define SHADOW_CAMERA_DISTANCE     200.0f
#define SHADOW_CASTER_DEPTH_MARGIN 450.0f
#define SHADOW_CASCADE_OVERLAP     1.0f
#define SHADOW_SPLIT_NEAR_DISTANCE 8.0f
#define SHADOW_PSSM_LAMBDA         0.8f

#define POINT_SHADOW_SIZE          256u
#define POINT_SHADOW_FACE_COUNT    6u
#define POINT_SHADOW_ATLAS_WIDTH   (POINT_SHADOW_SIZE * POINT_SHADOW_FACE_COUNT)
#define POINT_SHADOW_MAX_LIGHTS    16u
#define POINT_SHADOW_LAYER_COUNT   (POINT_SHADOW_FACE_COUNT * POINT_SHADOW_MAX_LIGHTS)
#define POINT_SHADOW_NEAR_PLANE    0.05f

#define SPOT_SHADOW_SIZE           256u
#define LOCAL_SHADOW_SIZE_ULTRA    512u /* point and spot shadow maps under the Ultra preset */
#define SPOT_SHADOW_MAX_LIGHTS     16u
#define SPOT_SHADOW_NEAR_PLANE     0.05f

// froxel volumetric fog: fixed camera aligned grid, slices spread exponentially between near and far (view depth, meters)
// alternative value 240x136x64
#define FROXEL_X                   160u
#define FROXEL_Y                   90u
#define FROXEL_Z                   64u
#define FROXEL_NEAR                0.5f
#define FROXEL_FAR                 100.0f
#define FROXEL_GROUP_SIZE          4u /* inject pass: one 4x4x4 cluster per workgroup, lights are culled per cluster */
#define FROXEL_MAX_CLUSTER_LIGHTS  32u

// TonemapParams.enableFlags bits
#define TONEMAP_FLAG_BLOOM         (1u << 0)
#define TONEMAP_FLAG_GOD_RAYS      (1u << 1)
#define TONEMAP_FLAG_TILE_HEAT     (1u << 2)
#define TONEMAP_FLAG_AUTO_EXPOSURE (1u << 3)
#define TONEMAP_FLAG_DOF           (1u << 4)
#define TONEMAP_FLAG_VOLUMETRIC    (1u << 5) /* fog from the froxel volume instead of the analytic height fog */
#define TONEMAP_FLAG_CHROMATIC     (1u << 6) /* radial lateral chromatic aberration on the scene and bloom */
#define TONEMAP_FLAG_FLAME_COVER   (1u << 7) /* Particles_RenderCover filled its mask, not on mobile */

#define AnimMtxNumF32           8 /* fp16_3x3 rotation:5 + fp32 pos: 3 = 8 */
#define MAX_BONES               255u
#define INSTANCE_TINT_BONE      (MAX_BONES - 1u) // slot of the instance tint in the bone buffer, a skin has fewer joints
#define FOOT_IK_MAX_OFFSET      0.35f /* model units a foot can be moved up or down by the leg IK */
#define MaxBoneDepth            32
#define BONE_ANGLE_MAX_DEG      70.0f /* range of the neck, spine and arm angles of an animation instance */
// 1024 animation is 512mb memory on gpu
#define MAX_ANIM_INSTANCES      1024ull
#define ANIM_NUM_FRAMES         24
#define MAX_ANIM_DURATION       8
#define MAX_ANIM_COUNT          192 /* 256 at most, an instance and the network name a clip with 8 bits */
#define MAX_SKIN_COUNT          128
#define ANIM_POSE_NUM_INT32     4u
#define INV_BIND_NUM_INT32      16u /* fp32 4x4 inverse-bind matrix (16 floats) */
#define MAX_GPU_ANIM_FRAMES     (ANIM_NUM_FRAMES * MAX_ANIM_DURATION * 128) /* of all clips together, 100 mb of poses */
#define ANIM_NODE_COUNT         (MAX_BONES * 2)
#define ANIM_CHILD_PACKED_COUNT ((ANIM_NODE_COUNT + 3) / 4)
#define ANIMATION_PRECISION     0.001f
#define ANIMATION_MAX_METERS    (4095.0f * ANIMATION_PRECISION)


#if defined(IS_MOBILE) || defined(IS_WEB)
#define MAX_LINE_COUNT (65536 * 8) /* 8 MB */
#else
#define MAX_LINE_COUNT (MAX_ENTITY * 100)
#endif
// 1: CullDrawArgsCompute draws the AABBs it culls as lines (RenderLines). it binds two more storage buffers then,
// 10 in its compute stage: past the 8 WebGPU guarantees, so keep it 0 for web builds
#define CULL_DEBUG_AABBS 0
#define MAX_LIGHT_COUNT 1024u

// Clustered light culling (BuildLightGridCompute), shared by the forward shaders and the froxel fog. One cluster is
// FROXEL_GROUP_SIZE^3 froxels (the fog inject workgroup), the last depth slice reaches to infinity for surfaces past
// FROXEL_FAR. Each cluster keeps up to MAX_LIGHTS_PER_CLUSTER local light indices at a fixed offset.
#define LIGHT_CLUSTER_X          (FROXEL_X / FROXEL_GROUP_SIZE)
#define LIGHT_CLUSTER_Y          ((FROXEL_Y + FROXEL_GROUP_SIZE - 1u) / FROXEL_GROUP_SIZE)
#define LIGHT_CLUSTER_Z          (FROXEL_Z / FROXEL_GROUP_SIZE)
#define LIGHT_CLUSTER_COUNT      (LIGHT_CLUSTER_X * LIGHT_CLUSTER_Y * LIGHT_CLUSTER_Z)
#define MAX_LIGHTS_PER_CLUSTER   FROXEL_MAX_CLUSTER_LIGHTS

// grass (Grass.hlsl, TerrainGrass.c): an instance is a tuft, its first blades are the ones the farther lods keep.
// a blade has 5 vertices and GRASS_BLADE_TRIANGLES near and mid. the far lod, and phones everywhere, draw one triangle
#ifdef IS_MOBILE
#define GRASS_BLADES_NEAR  5u
#define GRASS_BLADES_MID   3u
#define GRASS_BLADES_FAR   2u
#define GRASS_BLADE_TRIANGLES 1u
#else
#define GRASS_BLADES_NEAR  12u
#define GRASS_BLADES_MID   6u
#define GRASS_BLADES_FAR   3u
#define GRASS_BLADE_TRIANGLES 3u
#endif
#define GRASS_BLADE_VERTS  5u
#define GRASS_TUFT_RADIUS  0.24f /* meters the blade roots spread around the tuft, tufts are ~0.36 apart */
#define GRASS_SLOPE_MAX    2.0f  /* rise per meter the packed ground slope can hold */
#define GRASS_CHUNK_METERS 16.0f /* T_CHUNK_CELLS * T_VOXEL_SIZE, the range of the packed tuft position */

// compute particles: one ring pool, emits past the pool size or the per frame request limit are dropped
#define PARTICLE_MAX       131072u
#define PARTICLE_MAX_EMITS 256u

// the roof grid of the wet surfaces (WeatherManager.c, Wetness.hlsl), around the camera
#define WET_CELLS     24
#define WET_CELL_SIZE 1.5f
// one r8 mask atlas shared by every particle, textures are packed with 1 px gutters
#define PARTICLE_ATLAS_SIZE   1024u
#define PARTICLE_MAX_TEXTURES 255u

// max animation bounds is ANIMATION_MAX_METERS because we use ANIMATION_PRECISION bit precision
#if defined(IS_MOBILE) && !defined(IS_WEB)
// android: the gameplay scene uses ~0.25M vertices and ~1M indices (GeometryHeapLogUsage in Main.c logs it), these
// keep ~4x headroom. a frame capture (RenderDoc) copies every referenced buffer, so reserved size costs memory twice
#define MAX_SURFACE_VERTEX                   1000000ull /* 16 MB */
#define MAX_INDEX                            3000000ull /* 12 MB */
#elif defined(IS_WEB) || defined(IS_MOBILE)
// wasm32 has a 4GB address space shared by the CPU mirrors, TLSF and the emscripten heap
#define MAX_SURFACE_VERTEX                   4000000ull
#define MAX_INDEX                            12000000ull
#else
#define MAX_SURFACE_VERTEX                   16000000ull /* 256 megabytes */
#define MAX_INDEX  48000000ull /* 196 megabytes */
#endif
#define MAX_SKINNED_SOURCE_VERTEX            524288ull /* 16 mb, a character of many parts and its armour sets */
#define MAX_VERTEX MAX_SURFACE_VERTEX

#endif
