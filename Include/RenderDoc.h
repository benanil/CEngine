#ifndef RENDERDOC_H
#define RENDERDOC_H

#include <stdbool.h>
#include "IntFloat.h"

// RenderDoc in-app API. the capture library has to be loaded before the GPU device is created.
// start the engine from RenderDoc, or with --renderdoc (loads it from its install folder),
// or on android launch the app from the RenderDoc desktop UI (see Android/HowToBuildAndroid.md)
void RenderDocInit(s32 argc, char* argv[]); // call before GraphicsInit
bool RenderDocAvailable(void);              // the capture library is loaded in this process
void RenderDocCaptureFrame(void);           // captures the next presented frame, opens the replay UI on desktop
void RenderDocRelaunch(void);               // desktop: restart this exe with --renderdoc, then quit
void RenderDocUpdate(void);                 // once per frame, opens the replay UI after a finished capture
u32  RenderDocCaptureCount(void);

#endif
