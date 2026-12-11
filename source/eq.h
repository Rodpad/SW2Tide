// 15-band graphic equaliser (2/3 octave peaking filters) on the output audio.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EQ_BANDS 15
#define EQ_MAX_DB 12

extern const float EQ_FREQS[EQ_BANDS];

// Gains in dB (-EQ_MAX_DB..EQ_MAX_DB). Safe to call from any thread.
void eqSet(const float *gains_db, bool on);
// Filters interleaved stereo s16 in place (the audio thread).
void eqProcess(int16_t *pcm, size_t frames, int rate);
void eqResetState(void);  // after a seek/skip, so old audio doesn't ring on
