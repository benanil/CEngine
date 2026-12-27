#ifndef GPU_DEVICE_H
#define GPU_DEVICE_H

// apart from Graphics.h because the C++ files need the device and cannot include that one
#include <SDL3/SDL_gpu.h>
#include "Include/Common.h"

#if defined(__cplusplus)
extern "C" {
#endif

AX_ENGINE_DATA SDL_GPUDevice* g_GPUDevice;

// submits a command buffer of uploads or gpu side copies. done when it returns, except on web where it only submits.
// not for downloads: those need their own fence before the transfer buffer is mapped
void GPUSubmitUpload(SDL_GPUCommandBuffer* cmd);

// between Begin and End the cycled UpdateGPUBufferCycle calls share one staging buffer and one command buffer, a submit
// of their own costs ~60 us each. main thread. Flush submits what is recorded so far: call it before submitting a
// command buffer that reads updated buffers. on web they do nothing, mapping is a round trip there
void GPUBeginUploads(void);
void GPUFlushUploads(void);
void GPUEndUploads(void);

#if defined(__cplusplus)
}
#endif

#endif // GPU_DEVICE_H
