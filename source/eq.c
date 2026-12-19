#include "eq.h"
#ifndef SW2_PLUGIN
#include "link.h"
#endif

#include <switch.h>
#include <math.h>
#include <string.h>

const float EQ_FREQS[EQ_BANDS] = {25,   40,   63,   100,  160,  250,   400,  630,
                                  1000, 1600, 2500, 4000, 6300, 10000, 16000};

const EqPreset EQ_PRESETS[EQ_PRESET_COUNT] = {
    {"Flat", {0}},
    {"Bass", {6, 6, 5, 4, 3, 1.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
    {"Treble", {0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 6}},
    {"Vocal", {-2, -2, -1, -1, 0, 1, 2, 3, 3, 3, 2, 1, 0, -1, -1}},
    {"Rock", {4, 4, 3, 2, 0, -1, -2, -1, 0, 1, 2, 3, 4, 4, 4}},
    {"Electronic", {5, 5, 4, 2, 0, -1, -1, 0, 0, 1, 2, 3, 3, 4, 4}},
    {"Loudness", {6, 5, 4, 2, 0, 0, -1, -1, 0, 0, 1, 2, 3, 4, 4}},
};

typedef struct {
    float b0, b1, b2, a1, a2;
} Coef;

static Mutex g_lock;
static float g_gain[EQ_BANDS];
static bool g_on;
static u32 g_version = 1;  // bumped by eqSet

// Audio thread only:
static u32 g_used_version;
static int g_used_rate;
static Coef g_coef[EQ_BANDS];
static bool g_active[EQ_BANDS];
static float g_pre = 1;
static bool g_any;
static float g_z[EQ_BANDS][2][2];  // per band, per channel: transposed direct form II state

void eqSet(const float *gains_db, bool on)
{
#ifndef SW2_PLUGIN
    if (linkOn()) {  // the background player plays: its equaliser
        LinkCall c = {.fn = LF_EQ, .a = on};
        for (int i = 0; i < EQ_BANDS; i++) c.f[i] = gains_db[i];
        linkCall(&c, NULL, NULL);
        return;
    }
#endif
    mutexLock(&g_lock);
    for (int i = 0; i < EQ_BANDS; i++) {
        float g = gains_db[i];
        g_gain[i] = g > EQ_MAX_DB ? EQ_MAX_DB : g < -EQ_MAX_DB ? -EQ_MAX_DB : g;
    }
    g_on = on;
    g_version++;
    mutexUnlock(&g_lock);
}

void eqResetState(void) { memset(g_z, 0, sizeof g_z); }

// RBJ peaking EQ; Q 2.15 is 2/3 octave wide.
static void design(int rate)
{
    float gain[EQ_BANDS];
    bool on;
    mutexLock(&g_lock);
    memcpy(gain, g_gain, sizeof gain);
    on = g_on;
    g_used_version = g_version;
    mutexUnlock(&g_lock);
    g_used_rate = rate;
    g_any = false;
    float max_gain = -1e9f;
    bool seen = false;
    for (int i = 0; i < EQ_BANDS; i++) {
        bool in_range = on && EQ_FREQS[i] < rate * 0.45f;
        if (in_range) {
            seen = true;
            if (gain[i] > max_gain) max_gain = gain[i];
        }
        g_active[i] = in_range && fabsf(gain[i]) >= 0.1f;
        if (!g_active[i]) continue;
        g_any = true;
        float A = powf(10.f, gain[i] / 40.f), w = 2.f * (float)M_PI * EQ_FREQS[i] / rate;
        float alpha = sinf(w) / (2.f * 2.15f), c = cosf(w);
        float a0 = 1 + alpha / A;
        g_coef[i] = (Coef){(1 + alpha * A) / a0, (-2 * c) / a0, (1 - alpha * A) / a0, (-2 * c) / a0,
                           (1 - alpha / A) / a0};
    }
    // Pre-gain puts the top of the curve at 0 dB: if any band is boosted, turn
    // everything down by the biggest boost so it can't clip; if every band is cut,
    // turn everything up by the smallest cut so the EQ doesn't just make it quieter.
    g_pre = seen ? powf(10.f, -max_gain / 20.f) : 1.f;
    eqResetState();
}

void eqProcess(int16_t *pcm, size_t frames, int rate)
{
    if (g_used_version != g_version || g_used_rate != rate) design(rate);
    if (!g_any) return;
    for (size_t f = 0; f < frames; f++) {
        for (int ch = 0; ch < 2; ch++) {
            float x = pcm[2 * f + ch] * g_pre;
            for (int i = 0; i < EQ_BANDS; i++) {
                if (!g_active[i]) continue;
                const Coef *k = &g_coef[i];
                float *z = g_z[i][ch];
                float y = k->b0 * x + z[0];
                z[0] = k->b1 * x - k->a1 * y + z[1];
                z[1] = k->b2 * x - k->a2 * y;
                x = y;
            }
            pcm[2 * f + ch] = (int16_t)(x > 32767.f ? 32767 : x < -32768.f ? -32768 : (int)x);
        }
    }
}
