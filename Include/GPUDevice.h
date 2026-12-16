#ifndef GPU_DEVICE_H
#define GPU_DEVICE_H

// apart from Graphics.h because the C++ files need the device and cannot include that one
#include <SDL3/SDL_gpu.h>
#include "Include/Common.h"

#if defined(__cplusplus)
extern "C" {
#endif

AX_ENGINE_DATA SDL_GPUDevice* g_GPUDevice;

#if defined(__cplusplus)
}
#endif

#endif // GPU_DEVICE_H
