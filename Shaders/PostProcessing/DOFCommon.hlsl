#ifndef DOF_COMMON_HLSL
#define DOF_COMMON_HLSL

// Depth of field shared state. AutoExposureAdaptCompute writes it into ExposureBuffer once per frame,
// before PostSPDCompute, so the half res prefilter and the tonemap composite see the same focus:
//   [0] exposure, [1] focus distance (meters), [2] coc scale, [3] coc bias
// Thin lens circle of confusion is linear in reversed-Z device depth (z = B / (depth + A)), so the
// signed CoC in half res pixels is one mad: + near field, - far field, 0 in focus.
#define DOF_TILE_SIZE  8u     // half res pixels per CoC tile, also the gather workgroup size
#define DOF_MAX_RADIUS 16.0f  // half res pixels, the gather dilates 2 tiles so this is the reach limit

float DofCoC(float depth, float cocScale, float cocBias, float maxRadius)
{
    return clamp(depth * cocScale + cocBias, -maxRadius, maxRadius);
}

#endif
