#include "ambient.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
int playerSamples(float *out, int n);  // player.c: the samples playing now, mono
#include "vis.h"

// ---------------------------------------------------------------- shared

enum { BANDS = 32 };

typedef struct {
    float bass, mid, high, energy;  // 0..1, smoothed
    float pulse;                    // the bass relative to this track's loudest (0..1); jumps up, eases down
    float kick;                     // jumps to 1 on a beat, then decays
    float t;                        // seconds of animation (runs a bit faster when the music is busy)
} Feel;

static Feel g_feel;
static float g_levels[VIS_BANDS_MAX];  // this frame's spectrum, BANDS of it

// Beats are found relative to the track itself: the bass is divided by its recent peak
// (which eases down over a few seconds), so quiet masters and loud ones trigger alike.
static void listen(bool playing)
{
    static float peaks[VIS_BANDS_MAX], bass_peak = 0.2f, bn_avg, bn_prev;
    static int refractory;
    visUpdate(g_levels, peaks, BANDS, playing);
    float bass = 0, mid = 0, high = 0;
    for (int b = 0; b < 7; b++) bass += g_levels[b];  // ~40-150 Hz: kick drums and bass lines
    for (int b = 7; b < 20; b++) mid += g_levels[b];
    for (int b = 20; b < BANDS; b++) high += g_levels[b];
    bass /= 7, mid /= 13, high /= BANDS - 20;
    Feel *f = &g_feel;
    f->bass += (bass - f->bass) * (bass > f->bass ? 0.5f : 0.1f);
    f->mid += (mid - f->mid) * 0.15f;
    f->high += (high - f->high) * 0.2f;
    f->energy += ((bass + mid + high) / 3 - f->energy) * 0.05f;

    bass_peak = fmaxf(bass, bass_peak * 0.997f);
    if (bass_peak < 0.15f) bass_peak = 0.15f;
    float bn = bass / bass_peak;
    f->pulse += (bn - f->pulse) * (bn > f->pulse ? 0.6f : 0.12f);
    if (refractory > 0) refractory--;
    if (playing && !refractory && bn - bn_avg > 0.16f && bn > 0.55f && bn >= bn_prev) {
        f->kick = 1;
        refractory = 9;  // at most ~6 beats a second
    }
    bn_avg += (bn - bn_avg) * 0.08f;
    bn_prev = bn;
    f->kick *= 0.88f;
    f->t += (1.f / 60) * (0.6f + f->energy * 1.6f);
}

static uint32_t hsv(float h, float s, float v)
{
    h = fmodf(h, 360.f);
    if (h < 0) h += 360.f;
    if (v > 1) v = 1;
    if (s > 1) s = 1;
    float c = v * s, x = c * (1 - fabsf(fmodf(h / 60.f, 2) - 1)), m = v - c;
    float r = 0, g = 0, b = 0;
    if (h < 60) r = c, g = x;
    else if (h < 120) r = x, g = c;
    else if (h < 180) g = c, b = x;
    else if (h < 240) g = x, b = c;
    else if (h < 300) r = x, b = c;
    else r = c, b = x;
    return RGB((int)((r + m) * 255), (int)((g + m) * 255), (int)((b + m) * 255));
}

static float hueOf(uint32_t c)
{
    float r = (c & 255) / 255.f, g = ((c >> 8) & 255) / 255.f, b = ((c >> 16) & 255) / 255.f;
    float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b)), d = mx - mn;
    if (d < 0.02f) return 200;  // grey covers: a cool blue
    float h = mx == r ? fmodf((g - b) / d, 6) : mx == g ? (b - r) / d + 2 : (r - g) / d + 4;
    return h * 60;
}

// Sine table: 1024 steps a turn, values -1..1.
static float g_sin[1024];
static void sinInit(void)
{
    if (g_sin[256] != 0) return;
    for (int i = 0; i < 1024; i++) g_sin[i] = sinf(i * 2 * (float)M_PI / 1024);
}
static inline float fsin(float turns) { return g_sin[(int)(turns * 1024) & 1023]; }

// Low-resolution scenes are drawn here and smoothly scaled up to the screen.
#define LW 320
#define LH 180
static uint32_t g_low[LW * LH];

// ---------------------------------------------------------------- plasma
// Interfering waves of colour that flow and swirl. The music drives the motion, not the
// brightness: busier music makes the waves flow faster, the bass (smoothed, so it never
// flashes) bends the field and draws it in. The palette follows the cover.

static void drawPlasma(uint32_t tint)
{
    Feel *f = &g_feel;
    static float flow, swirl, bass_s, energy_s;
    bass_s += (f->bass - bass_s) * 0.05f;
    energy_s += (f->energy - energy_s) * 0.04f;
    flow += (1.f / 60) * (0.25f + energy_s * 2.4f + bass_s * 1.6f);
    swirl += (1.f / 60) * (0.05f + bass_s * 0.8f);
    static uint32_t pal[256];
    float base = hueOf(tint) + flow * 4;
    for (int i = 0; i < 256; i++) {
        float p = i / 256.f;
        float v = 0.5f + 0.5f * fsin(p * 2);
        pal[i] = hsv(base + 140 * fsin(p), 0.75f + 0.2f * fsin(p * 3), 0.14f + v * 0.7f);
    }
    float t = flow;
    float cx = 0.5f + 0.25f * fsin(t * 0.05f), cy = 0.5f + 0.25f * fsin(t * 0.037f + 0.25f);
    float zoom = 1.5f + 0.4f * fsin(swirl * 0.05f) + bass_s * 0.9f;
    float warp = 0.08f + bass_s * 0.4f;
    float ox = cx * LW / LH;
    static float bend_v[LW];  // the vertical bend depends on the column only
    for (int x = 0; x < LW; x++) bend_v[x] = warp * fsin((float)x / LH * 0.5f - t * 0.07f + swirl * 0.1f);
    for (int y = 0; y < LH; y++) {
        float v = (float)y / LH;
        uint32_t *row = g_low + y * LW;
        float bend_u = warp * fsin(v * 0.6f + t * 0.09f);
        for (int x = 0; x < LW; x++) {
            float u = (float)x / LH;
            float wu = u + bend_u, wv = v + bend_v[x];
            float dx = wu - ox, dy = wv - cy;
            float d = sqrtf(dx * dx + dy * dy);
            float s = fsin(wu * zoom * 0.9f + t * 0.11f) + fsin(wv * zoom * 1.1f - t * 0.13f) +
                      fsin((wu + wv) * zoom * 0.7f + t * 0.07f) + fsin(d * zoom * 1.6f - t * 0.2f - swirl * 0.3f);
            row[x] = pal[(int)((s + 5) * 40) & 255];
        }
    }
    gfxImageSmooth(0, 0, SCREEN_W, SCREEN_H, g_low, LW, LH);
}

// ---------------------------------------------------------------- warp
// Flying through a field of stars. The music sets the speed, bass hits give a burst,
// and the stars' colours drift round the wheel. Old frames fade, which draws streaks.

#define STARS 700
static struct {
    float x, y, z;
} g_stars[STARS];

static float frand(void) { return (float)rand() / (float)RAND_MAX; }

static void starReset(int i, bool anywhere)
{
    float a = frand() * 2 * (float)M_PI, r = 0.15f + frand() * 1.6f;
    g_stars[i].x = cosf(a) * r;
    g_stars[i].y = sinf(a) * r;
    g_stars[i].z = anywhere ? 0.05f + frand() * 1.95f : 2.0f;
}

static void drawWarp(uint32_t tint, bool fresh)
{
    Feel *f = &g_feel;
    if (fresh) {
        gfxClear(RGB(0, 0, 0));
        for (int i = 0; i < STARS; i++) starReset(i, true);
    }
    gfxFade(190);
    const float speed = 0.009f;  // steady: the beat shows in the glow, not the speed
    float glow = 0.3f * f->pulse + f->kick;
    float rot = f->t * 0.03f, cr = cosf(rot), sr = sinf(rot);
    float cx = SCREEN_W / 2 + 120 * fsin(f->t * 0.013f), cy = SCREEN_H / 2 + 60 * fsin(f->t * 0.017f + 0.25f);
    float hue = hueOf(tint) + f->t * 8;
    for (int i = 0; i < STARS; i++) {
        float z0 = g_stars[i].z, z1 = z0 - speed;
        if (z1 <= 0.04f) {
            starReset(i, false);
            continue;
        }
        g_stars[i].z = z1;
        float x = g_stars[i].x * cr - g_stars[i].y * sr, y = g_stars[i].x * sr + g_stars[i].y * cr;
        float k0 = 420 / z0, k1 = 420 / z1;
        float x0 = cx + x * k0, y0 = cy + y * k0, x1 = cx + x * k1, y1 = cy + y * k1;
        if (x1 < -50 || x1 > SCREEN_W + 50 || y1 < -50 || y1 > SCREEN_H + 50) {
            starReset(i, false);
            continue;
        }
        float near = 1 - z1 / 2;
        float v = (0.15f + near * near * 0.75f) * (0.55f + 0.75f * glow);
        uint32_t col = hsv(hue + i % 60 + f->high * 90, 0.35f + 0.4f * glow - near * 0.2f, v);
        int thick = (near > 0.8f ? 3 : near > 0.5f ? 2 : 1) + (glow > 0.6f && near > 0.3f);
        gfxLineLight(x0, y0, x1, y1, thick, col);
    }
}

// ---------------------------------------------------------------- wave
// The music's waveform itself, a glowing line across the screen that leaves trails.
// Its height adapts to the track, and its colour drifts with the cover's.

static void drawWave(uint32_t tint, bool fresh)
{
    Feel *f = &g_feel;
    enum { N = 1024, PTS = 256 };
    static float buf[N], peak = 0.1f;
    if (fresh) gfxClear(RGB(0, 0, 0));
    gfxFade(205);
    playerSamples(buf, N);
    float m = 0;
    for (int i = 0; i < N; i++) m = fmaxf(m, fabsf(buf[i]));
    peak = fmaxf(m, peak * 0.995f);
    if (peak < 0.05f) peak = 0.05f;
    // Start where the wave crosses zero going up, so it holds still instead of jittering.
    int start = 0;
    for (int i = 1; i < N - PTS * 2; i++)
        if (buf[i - 1] < 0 && buf[i] >= 0) {
            start = i;
            break;
        }
    float hue = hueOf(tint) + f->t * 12;
    float amp = SCREEN_H * 0.32f / peak;
    float cy = SCREEN_H / 2 + 40 * fsin(f->t * 0.02f);
    for (int pass = 0; pass < 2; pass++) {
        float scale = pass ? -0.55f : 1;  // a dimmer mirror image under the main line
        uint32_t col = hsv(hue + pass * 60, 0.6f, pass ? 0.35f + 0.2f * f->pulse : 0.6f + 0.4f * f->pulse);
        float px = 0, py = 0;
        for (int i = 0; i < PTS; i++) {
            float s = 0;
            for (int k = 0; k < 2; k++) s += buf[start + i * 2 + k];
            float x = 40 + (SCREEN_W - 80) * (float)i / (PTS - 1);
            float edge = fminf(1, fminf(i, PTS - 1 - i) / 24.f);  // taper to the ends
            float y = cy + s * 0.5f * amp * scale * edge;
            if (i) gfxLineLight(px, py, x, y, pass ? 2 : 3, col);
            px = x, py = y;
        }
    }
}

// ----------------------------------------------------------------

void ambientDraw(int scene, bool playing, uint32_t tint, bool fresh)
{
    sinInit();
    listen(playing);
    switch (scene) {
    case AMBIENT_PLASMA: drawPlasma(tint); break;
    case AMBIENT_WARP: drawWarp(tint, fresh); break;
    default: drawWave(tint, fresh); break;
    }
}
