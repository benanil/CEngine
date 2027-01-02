#ifndef STATS_OVERLAY_H
#define STATS_OVERLAY_H

#include "Include/Common.h"

// fps, frame time, scene counters, memory use and the chunk of the camera in the top right corner (at the left edge while the game runs), F7 shows and hides it.
// in the editor and in the shipped game, both call it once a frame while the ui is built

// top: ui units left free above it
void StatsOverlay_Update(f32 top);
void StatsOverlay_Show(bool show);

#endif // STATS_OVERLAY_H
