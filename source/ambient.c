#include "ambient.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
int playerSamples(float *out, int n);  // player.c: the samples playing now, mono

// ---------------------------------------------------------------- shared

typedef struct {
    float bass, mid, high, energy;  // 0..1, smoothed
    float pulse;                    // the bass relative to this track's loudest (0..1); jumps up, eases down
    float kick;                     // jumps to 1 on a beat, then decays
    float t;                        // seconds of animation (runs a bit faster when the music is busy)
    float glow;                     // 0..~1.3: beats and bass, risen quickly and eased off slowly, for glows
} Feel;

static Feel g_feel;


// Scale energy against recent peaks and detect upward changes in low-frequency energy.
static void listen(bool playing, float dt)
{
    // Measure PCM before the bar display's logarithmic floor and release smoothing.
    // Two low-pass stages isolate the kick's low-frequency body.
    enum { WINDOW = 2048 };
    static float samples[WINDOW], reference = 0.015f, bass_ref = 0.01f;
    static float bass_avg, previous;
    static int refractory;
    int rate = playerSamples(samples, WINDOW);
    float alpha = 1.f - expf(-2.f * (float)M_PI * 150.f / fmaxf(1.f, rate));
    float low1 = 0, low2 = 0, total = 0, low = 0, treble = 0;
    float last = 0;
    for (int i = 0; i < WINDOW; i++) {
        float x = playing ? samples[i] : 0;
        low1 += alpha * (x - low1);
        low2 += alpha * (low1 - low2);
        // Let the filter settle and weight the most recent half of the window.
        if (i >= WINDOW / 2) {
            total += x * x;
            low += low2 * low2;
            treble += (x - last) * (x - last);
        }
        last = x;
    }
    float rms = sqrtf(total / (WINDOW / 2));
    float kick_rms = sqrtf(low / (WINDOW / 2));
    reference = fmaxf(0.0015f, fmaxf(rms, reference * 0.990f));
    bass_ref = fmaxf(0.0015f, fmaxf(kick_rms, bass_ref * 0.990f));
    float bass = kick_rms / bass_ref;
    float mid = rms / reference;
    float high = fminf(1.f, sqrtf(treble / (WINDOW / 2)) / reference);
    Feel *f = &g_feel;
    f->bass += (bass - f->bass) * (bass > f->bass ? 0.5f : 0.1f);
    f->mid += (mid - f->mid) * 0.15f;
    f->high += (high - f->high) * 0.2f;
    f->energy += ((bass + mid + high) / 3 - f->energy) * 0.05f;

    f->pulse += (bass - f->pulse) * (bass > f->pulse ? 0.65f : 0.12f);
    if (refractory > 0) refractory--;
    if (playing && !refractory && kick_rms > 0.001f &&
        kick_rms > bass_avg * 1.32f && kick_rms - previous > bass_ref * 0.065f) {
        f->kick = 1;
        refractory = 7;
    }
    bass_avg += (kick_rms - bass_avg) * 0.085f;
    previous = kick_rms;
    f->kick *= 0.88f;
    // Like Warp's star glow (pulse and kick), but eased so a glow swells and settles
    // instead of flashing.
    float glow = fminf(1.3f, 0.35f * f->pulse + 0.75f * f->kick);
    f->glow += (glow - f->glow) * (glow > f->glow ? 0.3f : 0.06f);
    f->t += dt * (0.6f + f->energy * 1.6f);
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

static void drawPlasma(uint32_t tint, float dt)
{
    Feel *f = &g_feel;
    static float flow, swirl, bass_s, energy_s;
    bass_s += (f->bass - bass_s) * 0.14f;  // quick enough to follow the music, not frame to frame
    energy_s += (f->energy - energy_s) * 0.1f;
    // The music sets how fast it flows and how bright it is. The pattern's size and shape
    // stay put: a zoom or bend that follows the bass makes it stretch and squash.
    flow += 0.45f * dt * (0.13f + energy_s * 0.3f + bass_s * 0.12f);
    swirl += 0.45f * dt * 0.05f;
    // A fine palette: with slow, smooth movement, 256 steps show as bands that jump.
    static uint32_t pal[1024];
    float base = hueOf(tint) + flow * 2;
    for (int i = 0; i < 1024; i++) {
        float p = i / 1024.f;
        float v = 0.5f + 0.5f * fsin(p * 2);
        // The colours follow the music without any change in brightness (no flashing):
        // the bass slowly swings the hues round, and the overall level makes them richer.
        pal[i] = hsv(base + 70 * fsin(p) + 60 * bass_s, 0.6f + 0.12f * fsin(p * 3) + 0.18f * energy_s,
                     0.1f + v * 0.56f);
    }
    // The beats, smoothed over about half a second, send the colours flowing a little faster.
    static float shift, beat_s;
    beat_s += (f->glow - beat_s) * 0.08f;
    shift += dt * (0.012f + 0.1f * beat_s);
    int offset = (int)(shift * 1024) & 1023;
    float t = flow;
    float cx = 0.5f + 0.25f * fsin(t * 0.05f), cy = 0.5f + 0.25f * fsin(t * 0.037f + 0.25f);
    // Zoomed out: about twice as many, smaller swirls on screen.
    // Fewer, bigger, slower shapes: calm rather than busy.
    float zoom = 2.8f + 0.15f * fsin(swirl * 0.02f);
    float warp = 0.05f;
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
            row[x] = pal[((int)((s + 5) * 64) + offset) & 1023];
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
    // 256 points along the wave, joined by a Catmull-Rom curve through them (SUB short
    // segments between each pair), so the line bends smoothly instead of turning corners.
    // All segments are drawn as one batch across the helper threads.
    enum { N = 1024, PTS = 256, SUB = 3 };
    static float buf[N], peak = 0.1f;
    static float px_[PTS], py_[PTS];
    static GfxLightLine lines[2 * (PTS - 1) * SUB];
    int count = 0;
    if (fresh) gfxClear(RGB(0, 0, 0));
    gfxFade(205);
    playerSamples(buf, N);
    float m = 0;
    for (int i = 0; i < N; i++) m = fmaxf(m, fabsf(buf[i]));
    peak = fmaxf(m, peak * 0.995f);
    if (peak < 0.003f) peak = 0.003f;
    // Start where the wave crosses zero going up, so it holds still instead of jittering.
    int start = 0;
    for (int i = 1; i < N - PTS * 2; i++)
        if (buf[i - 1] < 0 && buf[i] >= 0) {
            start = i;
            break;
        }
    float hue = hueOf(tint) + f->t * 12;
    float amp = SCREEN_H * (0.28f + 0.07f * f->kick) / peak;
    float cy = SCREEN_H / 2 + 40 * fsin(f->t * 0.02f);
    for (int pass = 0; pass < 2; pass++) {
        float scale = pass ? -0.55f : 1;  // a dimmer mirror image under the main line
        uint32_t col = hsv(hue + pass * 60, 0.6f, pass ? 0.35f + 0.2f * f->pulse : 0.6f + 0.4f * f->pulse);
        int thick = pass ? 2 : 3;
        for (int i = 0; i < PTS; i++) {
            float s = buf[start + i * 2] + buf[start + i * 2 + 1];
            float edge = fminf(1, fminf(i, PTS - 1 - i) / 24.f);  // taper to the ends
            px_[i] = 40 + (SCREEN_W - 80) * (float)i / (PTS - 1);
            py_[i] = cy + s * 0.5f * amp * scale * edge;
        }
        float lx = px_[0], ly = py_[0];
        for (int i = 0; i < PTS - 1; i++) {
            float y0 = py_[i > 0 ? i - 1 : 0], y1 = py_[i], y2 = py_[i + 1], y3 = py_[i + 2 < PTS ? i + 2 : PTS - 1];
            for (int k = 1; k <= SUB; k++) {
                float t = (float)k / SUB, t2 = t * t, t3 = t2 * t;
                float y = 0.5f * (2 * y1 + (y2 - y0) * t + (2 * y0 - 5 * y1 + 4 * y2 - y3) * t2 +
                                  (3 * y1 - y0 - 3 * y2 + y3) * t3);
                float x = px_[i] + (px_[i + 1] - px_[i]) * t;
                lines[count++] = (GfxLightLine){lx, ly, x, y, thick, col};
                lx = x, ly = y;
            }
        }
    }
    gfxLightLines(lines, count);
}

// Two curtains of light on a black sky. For OLED screens nothing stays in one place: the
// curtains scroll sideways, their height wanders over most of the screen, their colours go
// all the way round the wheel and they slowly dim and brighten, so no area stays lit.
static void drawAurora(uint32_t tint)
{
    const Feel *f = &g_feel;
    float t = f->t;
    float hue = hueOf(tint) + t * 3.5f;
    float scroll = t * 0.006f, scroll_far = -t * 0.0041f;
    float lift = 0.13f * fsin(t * 0.0047f), lift_far = 0.12f * fsin(t * 0.0061f + 0.3f);
    float level = 0.72f + 0.28f * fsin(t * 0.0083f);  // overall light breathes slowly
    for (int x = 0; x < LW; x++) {
        float u = (float)x / LW;
        float fold = fsin(u * 1.7f + scroll + t * 0.047f);
        float detail = fsin(u * 3.4f - scroll * 1.6f - t * 0.029f);
        // (moved down 0.2 on 17 Dec: less of the dark ground, more of the lights)
        float edge = LH * (0.8f + lift + 0.14f * fold + 0.055f * detail);
        float back = LH * (0.58f + lift_far + 0.12f * fsin(u * 1.1f + scroll_far - t * 0.034f));
        float rays = fsin(u * 13 + scroll * 9 + 0.46f * detail + t * 0.023f);
        float height = 18 + 11 * (1 + rays) + 18 * f->pulse;
        uint32_t near = hsv(hue + 26 * fold, 0.73f, level * (0.62f + 0.2f * f->glow));
        uint32_t far = hsv(hue + 78 + 18 * detail, 0.65f, level * 0.6f);
        for (int y = 0; y < LH; y++) {
            float d = (edge - y) / (y < edge ? height : 3.5f);
            float e = (back - y) / (y < back ? 23.f : 4.f);
            float a = (0.48f + 0.45f * rays * rays) / (1 + d * d);
            float b = 0.63f / (1 + e * e);
            int r = fminf(255, (near & 255) * a + (far & 255) * b);
            int g = fminf(255, ((near >> 8) & 255) * a + ((far >> 8) & 255) * b);
            int blue = fminf(255, ((near >> 16) & 255) * a + ((far >> 16) & 255) * b);
            g_low[y * LW + x] = RGB(r, g, blue);
        }
    }
    gfxImageSmooth(0, 0, SCREEN_W, SCREEN_H, g_low, LW, LH);
}

// Three travelling wave fronts meet and form caustics where their crests cross. A beat drops
// a ring of ripples into the water: it uses the same wavelength as the rest of the surface,
// fades in and out smoothly and spreads and weakens as it goes, so it joins the water
// instead of sitting on top of it. The waves run at a steady speed (no lurching on busy parts).
static void drawRipples(uint32_t tint, float dt)
{
    const Feel *f = &g_feel;
    static float clock;
    static struct { float x, y, age; } drops[4];
    static float energy_s;
    energy_s += (f->energy - energy_s) * 0.01f;
    clock += dt * (0.9f + 0.4f * energy_s);
    float t = clock;
    if (f->kick > 0.95f) {  // a new beat: reuse the oldest drop
        int o = -1;
        for (int i = 0; i < 4; i++) if (drops[i].age <= 0) o = i;
        if (o < 0) {
            o = 0;
            for (int i = 1; i < 4; i++) if (drops[i].age > drops[o].age) o = i;
        }
        if (drops[o].age <= 0 || drops[o].age > 0.6f) {
            drops[o].x = LW * (0.15f + 0.7f * frand());
            drops[o].y = LH * (0.15f + 0.7f * frand());
            drops[o].age = 0.001f;
        }
    }
    float cx[3], cy[3];
    for (int i = 0; i < 3; i++) {
        cx[i] = LW * (0.5f + 0.36f * fsin(t * 0.018f + i / 3.f));
        cy[i] = LH * (0.5f + 0.38f * fsin(t * 0.024f + i * 0.39f));
    }
    // Each drop: its ring's radius, width and strength (rises over 0.3 s, fades over ~3 s).
    float rr[4], rw[4], ra[4];
    int live = 0;
    for (int i = 0; i < 4; i++) {
        if (drops[i].age <= 0) continue;
        drops[i].age += dt;
        float age = drops[i].age;
        if (age > 3.5f) { drops[i].age = 0; continue; }
        float rise = fminf(1, age / 0.3f), fall = fmaxf(0, 1 - age / 3.5f);
        rr[i] = 8 + age * 34;
        rw[i] = 10 + age * 8;
        ra[i] = 0.9f * rise * fall * fall;
        live++;
    }
    uint32_t palette[256];
    float hue = hueOf(tint) + t * 2;
    for (int i = 0; i < 256; i++) {
        float v = i / 255.f;
        v = v * v * (3 - 2 * v);  // smooth: no hard bright crests
        palette[i] = hsv(hue + v * 60, 0.85f - v * 0.3f, 0.04f + 0.72f * v * v);
    }
    for (int y = 0; y < LH; y++) {
        float dy2[3];
        for (int k = 0; k < 3; k++) dy2[k] = (y - cy[k]) * (y - cy[k]);
        for (int x = 0; x < LW; x++) {
            float sum = 0;
            for (int k = 0; k < 3; k++) {
                float dx = x - cx[k];
                float distance = sqrtf(dx * dx + dy2[k]);
                sum += fsin(distance * 0.039f - t * 0.47f + k * 0.21f);
            }
            float norm = 3.f;
            if (live)
                for (int i = 0; i < 4; i++) {
                    if (drops[i].age <= 0) continue;
                    float dx = x - drops[i].x, dyy = y - drops[i].y;
                    float off = (sqrtf(dx * dx + dyy * dyy) - rr[i]) / rw[i];
                    if (off < -2.5f || off > 2.5f) continue;
                    sum += ra[i] * expf(-off * off) * fsin(off * rw[i] * 0.039f - t * 0.47f);
                }
            float v = (sum + norm) / (2 * norm);
            v = fminf(1.f, fmaxf(0.f, v));
            g_low[y * LW + x] = palette[(int)(255.f * v)];
        }
    }
    gfxImageSmooth(0, 0, SCREEN_W, SCREEN_H, g_low, LW, LH);
}

// Drifting swarms form around moving centres and spread out on bass hits.
static void drawFireflies(uint32_t tint, bool fresh)
{
    const Feel *f = &g_feel;
    static struct { float angle, radius, rate, wander; } flies[4][52];
    if (fresh) {
        gfxClear(RGB(0, 0, 0));
        for (int k = 0; k < 4; k++)
            for (int i = 0; i < 52; i++) {
                flies[k][i].angle = frand();
                flies[k][i].radius = sqrtf(frand());
                flies[k][i].rate = 0.025f + 0.032f * frand();
                flies[k][i].wander = frand();
            }
    }
    gfxFade(170);
    float hue = hueOf(tint) + f->t * 2;
    for (int flock = 0; flock < 4; flock++) {
        float cx = SCREEN_W * (0.5f + 0.33f * fsin(f->t * 0.027f + flock * 0.25f));
        float cy = SCREEN_H * (0.5f + 0.31f * fsin(f->t * 0.038f + flock * 0.43f));
        for (int i = 0; i < 52; i++) {
            float phase = flies[flock][i].angle + f->t * flies[flock][i].rate;
            float bend = phase + 0.09f * fsin(phase * 2 + flock + f->t * 0.036f);
            float lobe = 1 + 0.30f * fsin(3 * bend - f->t * 0.078f + flock * 0.21f)
                           + 0.19f * fsin(5 * bend + f->t * 0.043f);
            float radius = 145 * flies[flock][i].radius * lobe * (1 + 0.25f * f->pulse);
            float wander = flies[flock][i].wander + f->t * 0.12f;
            float x = cx + radius * fsin(bend + 0.25f) + 12 * fsin(wander);
            float y = cy + radius * fsin(bend) * (0.76f + 0.19f * fsin(flock + f->t * 0.052f))
                         + 14 * fsin(wander * 1.37f);
            float light = 0.5f + 0.5f * fsin(phase + f->t * 0.25f);
            float colour = hue + 18 * flock + i % 19;
            gfxDotLight(x, y, 3 + (int)(light * 4), hsv(colour, 0.85f, 0.08f + light * 0.16f));
            gfxDotLight(x, y, 1 + (int)(2 * light), hsv(colour, 0.48f, 0.26f + 0.62f * light + 0.12f * f->kick));
        }
    }
}

// Jellyfish rise slowly and small fish swim across between them. Every creature has a
// circle of room around it and creatures that get too close are pushed apart, so nothing
// ever overlaps. Their glows swell with the music.
enum { JELLIES = 10, FISH = 7, BODIES = JELLIES + FISH };
typedef struct {
    float x, y, vx, vy;  // centre of the creature's circle of room, logical px and px/s
    float r;             // that circle's radius
    float size;          // jelly scale, or fish length
    float dir;           // fish: +1 swims right, -1 left
    float phase;
} Body;
static Body g_bodies[BODIES];

// Clearance of a point from every other creature (negative when it would overlap one).
static float bodyRoom(int self, float x, float y, float r)
{
    float best = 1e9f;
    for (int i = 0; i < BODIES; i++) {
        if (i == self || g_bodies[i].r <= 0) continue;
        float dx = x - g_bodies[i].x, dy = y - g_bodies[i].y;
        best = fminf(best, sqrtf(dx * dx + dy * dy) - r - g_bodies[i].r);
    }
    return best;
}

// Places creature i at the roomiest of a few random spots in the given box.
static void bodyPlace(int i, float x0, float y0, float x1, float y1)
{
    Body *b = &g_bodies[i];
    float bx = x0, by = y0, room = -1e9f;
    for (int k = 0; k < 12; k++) {
        float x = x0 + (x1 - x0) * frand(), y = y0 + (y1 - y0) * frand();
        float r = bodyRoom(i, x, y, b->r);
        if (r > room) room = r, bx = x, by = y;
    }
    b->x = bx, b->y = by;
}

static void fishSpawn(int i, bool anywhere)
{
    Body *b = &g_bodies[i];
    b->size = 38 + 30 * frand();
    b->r = b->size * 0.62f;
    b->dir = rand() & 1 ? 1 : -1;
    b->phase = frand();
    b->vx = b->dir * 40, b->vy = 0;
    if (anywhere) bodyPlace(i, b->r, b->r, SCREEN_W - b->r, SCREEN_H - b->r);
    else {
        float x = b->dir > 0 ? -b->r - 20 : SCREEN_W + b->r + 20;
        bodyPlace(i, x, b->r + 20, x, SCREEN_H - b->r - 20);
    }
}

static void bodiesInit(void)
{
    memset(g_bodies, 0, sizeof g_bodies);
    for (int j = 0; j < JELLIES; j++) {
        Body *b = &g_bodies[j];
        b->size = 0.46f + j * 0.082f;
        b->r = 80 * b->size;
        b->phase = j * 0.381f;
        bodyPlace(j, b->r, b->r, SCREEN_W - b->r, SCREEN_H + b->r);
    }
    for (int i = JELLIES; i < BODIES; i++) fishSpawn(i, true);
}

static void bodiesMove(float dt)
{
    const Feel *f = &g_feel;
    float pace = 0.6f + f->energy * 1.2f;
    float ease = fminf(1.f, dt * 1.5f);
    for (int i = 0; i < BODIES; i++) {
        Body *b = &g_bodies[i];
        float tx, ty;
        if (i < JELLIES) {
            tx = 14 * fsin(f->t * 0.05f + b->phase);
            ty = -(9 + i * 1.2f) * pace;
        } else {
            tx = b->dir * (34 + 30 * b->phase) * pace;
            ty = 12 * fsin(f->t * 0.06f + b->phase);
        }
        b->vx += (tx - b->vx) * ease;
        b->vy += (ty - b->vy) * ease;
        b->x += b->vx * dt;
        b->y += b->vy * dt;
        if (i < JELLIES && b->y < -b->r - 20)
            bodyPlace(i, b->r, SCREEN_H + b->r + 20, SCREEN_W - b->r, SCREEN_H + b->r + 120);
        if (i >= JELLIES && (b->x < -b->r - 40 || b->x > SCREEN_W + b->r + 40)) fishSpawn(i, false);
    }
    // Push apart anything closer than its room allows; a few passes settle crowds.
    for (int pass = 0; pass < 4; pass++)
        for (int i = 0; i < BODIES; i++)
            for (int j = i + 1; j < BODIES; j++) {
                Body *a = &g_bodies[i], *c = &g_bodies[j];
                float dx = c->x - a->x, dy = c->y - a->y, d = sqrtf(dx * dx + dy * dy);
                float need = a->r + c->r + 6;
                if (d >= need) continue;
                if (d < 0.01f) dx = 1, dy = 0, d = 1;
                float push = (need - d) / d;
                // The smaller creature gives way more.
                float wa = c->r / (a->r + c->r), wc = 1 - wa;
                a->x -= dx * push * wa, a->y -= dy * push * wa;
                c->x += dx * push * wc, c->y += dy * push * wc;
                if (pass == 0) {
                    a->vx -= dx / d * 8 * wa, a->vy -= dy / d * 8 * wa;
                    c->vx += dx / d * 8 * wc, c->vy += dy / d * 8 * wc;
                }
            }
}

static void drawJellies(uint32_t tint, bool fresh, float dt)
{
    const Feel *f = &g_feel;
    static bool ready;
    if (fresh || !ready) bodiesInit(), ready = true;
    bodiesMove(fminf(dt, 0.05f));
    float hue = hueOf(tint) + f->t * 1.8f;
    float g = f->glow;
    // All strokes go into one batch drawn across the helper threads; light is combined by
    // keeping the brighter value, so the order doesn't matter.
    enum { TENTACLE = 40, FISH_SEG = 16 };
    static GfxLightLine lines[JELLIES * (4 * 32 + 7 * TENTACLE) + FISH * (2 * FISH_SEG + 4)];
    int count = 0;
    gfxClear(RGB(0, 0, 0));
    for (int j = 0; j < JELLIES; j++) {
        const Body *b = &g_bodies[j];
        float scale = b->size;
        float phase = f->t * 0.19f + b->phase;
        float cx = b->x, cy = b->y - 37 * scale;  // the bell's rim; its circle is centred lower
        float width = scale * 44;
        float height = scale * 32;
        uint32_t bell = hsv(hue + j * 13, 0.54f - 0.12f * g, 0.5f + 0.34f * scale + 0.18f * g);
        gfxGlow(cx, cy - height * 0.35f, width * (1.3f + 0.4f * g), height * (1.6f + 0.6f * g),
                hsv(hue + j * 13, 0.78f, 0.2f + 0.26f * g));
        for (int rib = 1; rib <= 4; rib++) {
            float px = cx - width, py = cy;
            for (int i = 1; i <= 32; i++) {
                float angle = i / 64.f;
                float x = cx - width * fsin(angle + 0.25f);
                float y = cy - height * fsin(angle) * (rib / 4.f);
                lines[count++] = (GfxLightLine){px, py, x, y, rib == 4 ? 2 : 1, bell};
                px = x;
                py = y;
            }
        }
        for (int strand = -3; strand <= 3; strand++) {
            float root = cx + strand * width / 3.4f;
            float px = root, py = cy;
            for (int i = 1; i <= TENTACLE; i++) {
                float u = (float)i / TENTACLE;
                float x = root + u * scale * 28 * fsin(phase - u * 1.2f + strand * 0.09f);
                float y = cy + u * scale * (107 - 11 * abs(strand));
                lines[count++] = (GfxLightLine){px, py, x, y, 1, bell};
                px = x;
                py = y;
            }
        }
    }
    for (int k = 0; k < FISH; k++) {
        const Body *b = &g_bodies[JELLIES + k];
        float len = b->size, d = b->dir;
        float swim = f->t * 0.9f + b->phase;
        float fh = hue + 150 + k * 23;
        uint32_t col = hsv(fh, 0.6f - 0.1f * g, 0.62f + 0.2f * g);
        float hx = b->x + d * len * 0.5f, cy = b->y;  // the nose
        gfxGlow(b->x, cy, len * (0.5f + 0.12f * g), len * (0.24f + 0.08f * g), hsv(fh, 0.8f, 0.12f + 0.2f * g));
        // Body: an upper and a lower curve from nose to tail, with a wave running along it.
        for (int side = -1; side <= 1; side += 2) {
            float px = hx, py = cy;
            for (int i = 1; i <= FISH_SEG; i++) {
                float s = (float)i / FISH_SEG;
                float half = len * 0.21f * fsin(0.5f * powf(s, 0.75f));
                float sway = len * 0.06f * s * s * fsin(swim - s * 0.6f);
                float x = hx - d * s * len * 0.82f, y = cy + sway + side * half;
                lines[count++] = (GfxLightLine){px, py, x, y, 1, col};
                px = x, py = y;
            }
        }
        // Tail fin: a V from the end of the body, flicking with the swim.
        float tx = hx - d * len * 0.82f, ty = cy + len * 0.06f * fsin(swim - 0.6f);
        float flick = len * 0.08f * fsin(swim - 0.75f);
        float ex = tx - d * len * 0.2f;
        lines[count++] = (GfxLightLine){tx, ty, ex, ty - len * 0.17f + flick, 1, col};
        lines[count++] = (GfxLightLine){tx, ty, ex, ty + len * 0.17f + flick, 1, col};
        lines[count++] = (GfxLightLine){ex, ty - len * 0.17f + flick, ex + d * len * 0.05f, ty + flick, 1, col};
        lines[count++] = (GfxLightLine){ex, ty + len * 0.17f + flick, ex + d * len * 0.05f, ty + flick, 1, col};
        gfxDotLight(hx - d * len * 0.16f, cy - len * 0.04f, 1.5f, col);  // eye
    }
    gfxLightLines(lines, count);
}

// Independent cubic flight paths enter and leave beyond the screen edges.
typedef struct { float x, y; } Point;
typedef struct {
    Point start, bend1, bend2, end;
    float age, duration;
} Comet;

static Point cometEdge(int side)
{
    float u = frand();
    switch (side) {
    case 0: return (Point){-90, SCREEN_H * u};
    case 1: return (Point){SCREEN_W * u, -90};
    case 2: return (Point){SCREEN_W + 90, SCREEN_H * u};
    default: return (Point){SCREEN_W * u, SCREEN_H + 90};
    }
}

static void newFlight(Comet *c)
{
    int side = rand() % 4;
    c->start = cometEdge(side);
    c->end = cometEdge((side + 1 + rand() % 3) % 4);
    c->bend1 = (Point){SCREEN_W * frand(), SCREEN_H * frand()};
    c->bend2 = (Point){SCREEN_W * frand(), SCREEN_H * frand()};
    c->age = 0;
    c->duration = 4.f + 4.f * frand();
}

static void drawComets(uint32_t tint, bool fresh, float dt)
{
    static Comet comets[12];
    enum { SEG = 32 };
    static GfxLightLine core[12 * SEG], glow[12 * SEG];
    int n_core = 0, n_glow = 0;
    gfxClear(RGB(0, 0, 0));
    float hue = hueOf(tint) + g_feel.t * 4;
    float g = g_feel.glow;
    for (int i = 0; i < 12; i++) {
        Comet *c = &comets[i];
        const float tail = 0.85f;
        if (fresh || c->age >= c->duration + tail || !c->duration) {
            newFlight(c);
            if (fresh) c->age = c->duration * ((i + frand()) / 12.f);
        }
        c->age += dt;
        Point prev = c->start, prev2 = c->start;
        float prev_w = 0, prev2_w = 0;
        uint32_t prev_c = 0, prev2_c = 0;
        for (int j = 0; j <= SEG; j++) {
            float u = (float)j / SEG;  // 0 at the end of the tail, 1 at the head
            float t = fminf(1.f, fmaxf(0.f, (c->age - (1 - u) * tail) / c->duration));
            float v = 1.f - t;
            float a = v*v*v, b = 3*v*v*t, d = 3*v*t*t, e = t*t*t;
            Point p = {a*c->start.x + b*c->bend1.x + d*c->bend2.x + e*c->end.x,
                       a*c->start.y + b*c->bend1.y + d*c->bend2.y + e*c->end.y};
            float c_hue = hue + i * 16 + (1 - u) * 32;
            uint32_t colour = hsv(c_hue, 0.85f - u * 0.42f, 0.07f + u * u * (0.75f + 0.2f * g));
            float core_w = 0.8f + u * 3.2f;
            // Each stretch tapers from the width and colour at one point to those at the next,
            // so the body narrows and fades evenly, with no steps where the stretches meet.
            if (j) core[n_core++] = (GfxLightLine){prev.x, prev.y, p.x, p.y, prev_w, prev_c, core_w, colour};
            // One continuous glow along the body: widest and brightest at the head, thinning
            // and fading smoothly to nothing towards the tail. It swells with the music.
            // Every other point is enough for a soft glow, and halves its cost.
            float glow_w = (11 + 11 * g) * (0.3f + 0.7f * u) + 3;
            uint32_t glow_c = hsv(c_hue, 0.75f, fminf(1.f, (0.6f + 0.35f * g) * u * sqrtf(u)));
            if (!(j & 1)) {
                if (j && u > 0.3f)  // the last stretch of the tail is too faint to need a glow
                    glow[n_glow++] = (GfxLightLine){prev2.x, prev2.y, p.x, p.y, prev2_w, prev2_c, glow_w, glow_c};
                prev2 = p;
                prev2_w = glow_w;
                prev2_c = glow_c;
            }
            if (j == SEG) gfxDotLight(p.x, p.y, 4 + g, colour);
            prev = p;
            prev_w = core_w;
            prev_c = colour;
        }
    }
    gfxGlowLines(glow, n_glow);
    gfxLightLines(core, n_core);
}

// Perspective contour lines advance towards the listener. A bass hit lifts the ridges.
static void drawTerrain(uint32_t tint)
{
    const Feel *f = &g_feel;
    float hue = hueOf(tint) + f->t * 10;
    float drift = fsin(f->t * 0.029f);
    uint32_t sky = hsv(hue + 46 + 18 * drift, 0.70f, 0.15f + 0.035f * drift);
    uint32_t ground_colour = hsv(hue - 28, 0.76f, 0.08f - 0.025f * drift);
    gfxGradient(0, 0, SCREEN_W, SCREEN_H, sky, ground_colour);
    float travel = f->t * 2.2f;
    float step = floorf(travel);
    enum { ROWS = 30, SEGMENTS = 80 };
    static GfxLightLine lines[ROWS * SEGMENTS];
    int count = 0;
    for (int row = 0; row < ROWS; row++) {
        float depth = (row + travel - step) / 30.f;
        float ground = 244 + depth * depth * 550;
        float z = (row - step) * 0.062f;
        uint32_t col = hsv(hue + 65 * (1 - depth), 0.72f, 0.22f + depth * 0.73f);
        float px = 0, py = 0;
        for (int i = 0; i <= SEGMENTS; i++) {
            float x = SCREEN_W * i / 80.f;
            float world = (i / 80.f - 0.5f) / (0.18f + depth);
            float ridge = fsin(world * 0.86f + z) + 0.46f * fsin(world * 1.7f - z * 0.71f);
            float y = ground - (25 + 47 * depth + 36 * f->pulse + 14 * f->kick) * ridge;
            if (i) lines[count++] = (GfxLightLine){px, py, x, y, depth > 0.68f ? 2 : 1, col};
            px = x;
            py = y;
        }
    }
    gfxLightLines(lines, count);
}

// ----------------------------------------------------------------

void ambientDraw(int scene, bool playing, uint32_t tint, bool fresh, float dt)
{
    sinInit();
    listen(playing, dt);
    switch (scene) {
    case AMBIENT_PLASMA: drawPlasma(tint, dt); break;
    case AMBIENT_WARP: drawWarp(tint, fresh); break;
    case AMBIENT_WAVE: drawWave(tint, fresh); break;
    case AMBIENT_AURORA: drawAurora(tint); break;
    case AMBIENT_RIPPLES: drawRipples(tint, dt); break;
    case AMBIENT_FIREFLIES: drawFireflies(tint, fresh); break;
    case AMBIENT_JELLIES: drawJellies(tint, fresh, dt); break;
    case AMBIENT_COMETS: drawComets(tint, fresh, dt); break;
    case AMBIENT_TERRAIN: drawTerrain(tint); break;
    }
}
