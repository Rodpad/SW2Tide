#include "vis.h"

#include <math.h>
#include <string.h>

#include "player.h"

#define N 4096

static float g_level[VIS_BANDS_MAX], g_peak[VIS_BANDS_MAX], g_peak_hold[VIS_BANDS_MAX];

// In-place radix-2 FFT.
static void fft(float *re, float *im, int n)
{
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        float ang = -2.0f * (float)M_PI / len;
        float wr = cosf(ang), wi = sinf(ang);
        for (int i = 0; i < n; i += len) {
            float cr = 1, ci = 0;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = i + k + len / 2;
                float xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
                float t = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = t;
            }
        }
    }
}

void visUpdate(float *levels, float *peaks, int bands, bool playing)
{
    static float re[N], im[N], win[N];
    static bool init;
    if (!init) {
        for (int i = 0; i < N; i++) win[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (N - 1));
        init = true;
    }
    if (bands > VIS_BANDS_MAX) bands = VIS_BANDS_MAX;
    float target[VIS_BANDS_MAX] = {0};
    if (playing) {
        int rate = playerSamples(re, N);
        for (int i = 0; i < N; i++) {
            re[i] *= win[i];
            im[i] = 0;
        }
        fft(re, im, N);
        float lo = 40.0f, hi = 16000.0f;
        for (int b = 0; b < bands; b++) {
            float f0 = lo * powf(hi / lo, (float)b / bands), f1 = lo * powf(hi / lo, (float)(b + 1) / bands);
            int k0 = (int)(f0 * N / rate), k1 = (int)(f1 * N / rate);
            if (k1 <= k0) k1 = k0 + 1;
            if (k1 > N / 2) k1 = N / 2;
            float m = 0;
            if (f1 * N / rate - f0 * N / rate < 1.0f) {
                // Narrower than one bin: interpolate between the two nearest.
                float fk = (f0 + f1) * 0.5f * N / rate;
                int k = (int)fk;
                float t = fk - k;
                float p0 = re[k] * re[k] + im[k] * im[k], p1 = re[k + 1] * re[k + 1] + im[k + 1] * im[k + 1];
                m = p0 + (p1 - p0) * t;
            } else {
                for (int k = k0; k < k1; k++) {
                    float p = re[k] * re[k] + im[k] * im[k];
                    if (p > m) m = p;
                }
            }
            float db = 10.0f * log10f(m + 1e-12f);  // ~ -40..+50 for full scale
            float v = (db - 2.0f) / 58.0f;
            v += (float)b / bands * 0.12f;  // a little tilt: highs are quieter
            target[b] = v < 0 ? 0 : v > 1 ? 1 : v;
        }
    }
    for (int b = 0; b < bands; b++) {
        float t = target[b];
        g_level[b] = t > g_level[b] ? g_level[b] + (t - g_level[b]) * 0.6f : g_level[b] * 0.86f + t * 0.14f;
        if (g_level[b] >= g_peak[b]) {
            g_peak[b] = g_level[b];
            g_peak_hold[b] = 20;
        } else if (g_peak_hold[b] > 0) {
            g_peak_hold[b]--;
        } else {
            g_peak[b] -= 0.012f;
            if (g_peak[b] < 0) g_peak[b] = 0;
        }
        levels[b] = g_level[b];
        peaks[b] = g_peak[b];
    }
}
