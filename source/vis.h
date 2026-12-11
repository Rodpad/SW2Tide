// Spectrum bars for the visualiser, from what is playing now.
#pragma once
#include <stdbool.h>
#define VIS_BANDS_MAX 128
// Fills levels[0..bands-1] (0..1) and peaks; call once per frame.
void visUpdate(float *levels, float *peaks, int bands, bool playing);
