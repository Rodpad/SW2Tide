#include "ambient.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "harness.h"
int playerSamples(float *out, int n);  // player.c: the samples playing now, mono

// ---------------------------------------------------------------- shared

typedef struct {
    float bass, mid, high, energy;  // 0..1, smoothed
    float pulse;                    // the bass relative to this track's loudest (0..1); jumps up, eases down
    float kick;                     // jumps to 1 on a beat, then decays
    float t;                        // seconds of animation (runs a bit faster when the music is busy)
    float glow;                     // 0..~1.3: beats and bass, risen quickly and eased off slowly, for glows
    // The rest is relative to the track itself, so a quiet piece still "beats". These are not:
    float loud;                     // how loud it really is, 0 (soft piano) .. 1 (a loud mix), eased
    float hit;                      // how hard the last beat really was, 0..1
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
        f->hit = fminf(1, fmaxf(0, (kick_rms - 0.03f) / 0.09f));
        refractory = 7;
    }
    f->loud += (fminf(1, fmaxf(0, (rms - 0.04f) / 0.14f)) - f->loud) * 0.02f;
    {  // (for setting those levels: what this music measures)
        static float top_rms, top_kick;
        static int frames;
        top_rms = fmaxf(top_rms, rms), top_kick = fmaxf(top_kick, kick_rms);
        if (++frames >= 600) {
            LOG("vis: level %.3f, bass %.3f at most; loud %.2f, last hit %.2f", top_rms, top_kick, f->loud, f->hit);
            frames = 0, top_rms = top_kick = 0;
        }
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

// ---------------------------------------------------------------- gommage
// Petals on the wind (Luke: the gommage and chroma of Clair Obscur, petals only; all our own
// drawing). Colours take turns: one streams in for a while and stops, and after a short gap,
// always the same, the next follows it across. Each beat is a puff of wind somewhere among the
// petals, and the level sets how many come; nothing changes brightness with the music.
// On its way over, a petal breaks down as the gommaged do: ash grey spreads from its tip, and
// what has turned flakes off and blows away, until nothing is left.
typedef struct {
    float x, y, vx, vy, spin, rate, flip, flip_rate, depth, size, age;
    float until;   // how far across it starts to break down
    float gone;    // how much of it has: 0 whole .. 1 nothing left
    float pace, owed;  // how fast, and the flakes due
    float twist, whirl;  // the turning a puff gave it, and how fast it is turning from that now
    float torn[7];  // how ragged its edge is, across it
    float wide, cup, lean;  // its own width, how far it cups and how it bends to one side, so no two are quite alike
    uint8_t kind, shade, form;
    bool on;
} Petal;
typedef struct { float x, y, vx, vy, spin, rate, flip, flip_rate, size, age, life; uint32_t from, ash; uint8_t form; bool on; } Flake;
// Petals come in several outlines (Luke: the game's vary more), each with its own width and cup.
#define FORMS 6
#define PETALS 420
#define FLAKES 2400
#define CHROMAS 4
#define CHROMA_SECS 14.f   // how long a colour keeps coming
#define CHROMA_GAP 1.f     // from its last petal to the next colour's first
#define PUFFS 4
#define PUFF_SECS 0.22f
static Petal g_petals[PETALS];
static Flake g_flakes[FLAKES];
static int g_petal_next, g_flake_next;
// The colours dissolving figures and chroma have in the game: red, white, gold, black.
// Three shades each, where it faces the light and where it turns away.
static const uint32_t CHROMA[CHROMAS][3][2] = {
    // Matched by tone and hue to the petals in the game's key art (Luke, 18 Dec; measured from the
    // soundtrack cover): a warm blood red, cream white with warm grey shadows, pale champagne gold.
    {{RGB(204, 58, 46), RGB(84, 12, 9)}, {RGB(175, 34, 28), RGB(66, 8, 6)}, {RGB(222, 84, 68), RGB(104, 18, 14)}},
    {{RGB(250, 248, 236), RGB(150, 148, 140)}, {RGB(232, 230, 218), RGB(128, 126, 120)}, {RGB(253, 253, 249), RGB(168, 165, 154)}},
    {{RGB(244, 214, 160), RGB(112, 90, 66)}, {RGB(226, 192, 140), RGB(90, 72, 54)}, {RGB(250, 227, 175), RGB(134, 110, 82)}},
    {{RGB(120, 118, 116), RGB(34, 33, 32)}, {RGB(96, 94, 92), RGB(24, 23, 23)}, {RGB(150, 148, 144), RGB(50, 48, 47)}},
};
static const uint32_t ASH[2] = {RGB(158, 156, 154), RGB(64, 63, 66)};

// What is drawn this frame, handed over in one go.
#define GOM_POLYS 12000
#define GOM_POINTS 140000
static GfxPoint *g_gp;
static GfxPoly *g_gq;
static int g_gpn, g_gqn;

static uint32_t tone(uint32_t a, uint32_t b, float k)  // k 0: a .. 1: b
{
    int t = (int)(fminf(1, fmaxf(0, k)) * 256);
    uint32_t rb = ((a & 0xff00ff) * (256 - t) + (b & 0xff00ff) * t) >> 8, g = ((a & 0xff00) * (256 - t) + (b & 0xff00) * t) >> 8;
    return 0xff000000u | (rb & 0xff00ff) | (g & 0xff00);
}

static void petalAdd(int kind, float x, float y, float vx)
{
    Petal *p = &g_petals[g_petal_next];
    g_petal_next = (g_petal_next + 1) % PETALS;
    float z = frand();
    z = 0.45f + 0.5f * z + 0.75f * z * z * z * z;  // mostly far and small, a few close by
    *p = (Petal){.x = x, .y = y, .vx = vx * z, .vy = 40 * (frand() - 0.5f), .spin = frand(), .rate = 0.5f * (frand() - 0.5f),
                 .flip = frand(), .flip_rate = 0.2f + 0.45f * frand(), .depth = z, .size = z * (7.7f + 4.2f * frand()),
                 .until = fmaxf(x + 60, SCREEN_W * (0.22f + 0.85f * frand())), .pace = 0.45f + 0.35f * frand(),
                 .wide = 0.86f + 0.3f * frand(), .cup = 0.16f + 0.26f * frand(), .lean = 0.3f * (frand() - 0.5f),
                 .kind = (uint8_t)kind, .shade = (uint8_t)(rand() % 3), .form = (uint8_t)(rand() % FORMS), .on = true};
    for (int i = 0; i < 7; i++) p->torn[i] = 0.34f * frand();
}

// A petal is a cupped sheet seen as it turns over: bands side by side from one edge to the
// other, each curved along the petal and lit by the way it faces.
#define ALONG 16
#define ALONG_SMALL 10
#define ASHES 5  // steps from its colour to ash
#define BUMP 46.f  // how deep its surface looks, in steps of light for a slope of 1
static float g_petal_w[FORMS][2][65];  // half its width, foot to tip, on either side of its middle

static float petalWidth(int form, int side, float u)  // u -1 foot .. 1 tip
{
    float at = (fminf(1, fmaxf(-1, u)) + 1) * 32;
    int i = at >= 64 ? 63 : (int)at;
    const float *w = g_petal_w[form][side];
    return w[i] + (w[i + 1] - w[i]) * (at - i);
}

// What a petal's surface is like (Luke: as the game's petals look; worked out here, nothing of
// theirs): soft and velvety, in a few broad folds that fan out from its foot, with a lip that
// rolls over at the end and only faint veins, which fork on the way there. (Veins cut deep and
// dark made them look like striped seeds.) Kept as slopes at three sizes.
#define SKINS 3
static const int SKIN_SIZE[SKINS] = {32, 64, 128};
static GfxSlope g_skin[32 * 32 + 64 * 64 + 128 * 128];
static const GfxSlope *const g_skins[SKINS] = {g_skin, g_skin + 32 * 32, g_skin + 32 * 32 + 64 * 64};
static float g_petal_iw[FORMS][2][65];  // 1 / petalWidth
static uint32_t g_petal_ramp[CHROMAS][3][ASHES][GFX_RAMP];
#define PETAL_BUMPS 3200
static GfxBump *g_gb;
static int g_gbn;

static float skinNoise(float x, float y)
{
    int i = (int)floorf(x), j = (int)floorf(y);
    float fx = x - i, fy = y - j, c[4];
    for (int k = 0; k < 4; k++) {
        uint32_t h = (uint32_t)(i + (k & 1)) * 374761393u + (uint32_t)(j + (k >> 1)) * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        c[k] = ((h ^ (h >> 16)) & 0xffff) / 32767.5f - 1;
    }
    fx = fx * fx * (3 - 2 * fx), fy = fy * fy * (3 - 2 * fy);
    return (c[0] + (c[1] - c[0]) * fx) * (1 - fy) + (c[2] + (c[3] - c[2]) * fx) * fy;
}

static float skinVein(float at)  // 1 on a vein, every whole number, falling away fast
{
    float d = fabsf(at - floorf(at + 0.5f)) * 2;
    return (1 - d) * (1 - d) * (1 - d);
}

static float skinHeight(float u, float v, float *vein)  // u 0 foot .. 1 tip, v -1 .. 1
{
    float bend = v + 0.16f * skinNoise(u * 2.2f, v * 1.5f + 9) * u;
    float fork = fminf(1, fmaxf(0, (u - 0.3f) * 2.5f));
    *vein = skinVein(bend * 4.5f) * (1 - 0.6f * u) + 0.6f * fork * skinVein(bend * 4.5f + 0.5f) * (1 - 0.4f * u);
    float fold = 0.125f * sinf(bend * 4.6f + 0.7f + 1.6f * skinNoise(u * 1.6f + 5, v * 0.8f)) * (0.25f + 0.9f * u);
    float dent = 0.15f * skinNoise(u * 2.6f + 31, v * 1.7f + 3) * u;
    float grain = 0.007f * skinNoise(u * 11, bend * 10);
    float rim = fmaxf(fmaxf(0, u - 0.74f) / 0.26f, fmaxf(0, fabsf(v) - 0.74f) / 0.26f);
    float lip = -0.085f * rim * rim * (1 + 0.8f * sinf(v * 5 + 3 * u + 2 * skinNoise(u * 2, v * 2)));
    return fold + dent + grain + lip - 0.010f * *vein - 0.10f * expf(-12 * v * v) * (1 - u) * (1 - u);
}

// Its shade from place to place (Luke: shades of the one colour, as a real petal): deep at the
// foot, where it is thick, and paler to the tip and the thin rim, where light comes through.
static float skinShade(float u, float v)
{
    float streak = skinNoise(u * 1.4f + 3, v * 4 + 11), blotch = skinNoise(u * 2.6f + 20, v * 2 + 7);
    float rim = fmaxf(fmaxf(0, u - 0.66f) / 0.34f, fmaxf(0, fabsf(v) - 0.62f) / 0.38f);
    return -58 * (1 - u) * (1 - u) + 12 * u * u + 22 * rim * rim * rim - 6 * expf(-9 * v * v) * (1 - u) + 6 * streak + 7 * blotch;
}

// The same colour, richer: what light does on its way through a petal.
static uint32_t richer(uint32_t c, float k)
{
    float r = c & 255, g = c >> 8 & 255, b = c >> 16 & 255, grey = 0.3f * r + 0.59f * g + 0.11f * b;
    #define RICH(x) ((uint32_t)fminf(255, fmaxf(0, x + (x - grey) * k)))
    return RGB(RICH(r), RICH(g), RICH(b));
    #undef RICH
}

static void petalSkins(void)
{
    GfxSlope *out = g_skin;
    float *h = malloc(sizeof *h * 130 * 130), *vein = malloc(sizeof *vein * 130 * 130);
    for (int s = 0; s < SKINS && h && vein; s++) {
        int n = SKIN_SIZE[s], w = n + 2;
        for (int i = 0; i < w; i++)
            for (int j = 0; j < w; j++) {  // the middle of 4 x 4 places, so fine lines fade on small petals
                float sum = 0, veins = 0, one;
                for (int k = 0; k < 16; k++) {
                    sum += skinHeight((i - 1 + (k / 4 + 0.5f) / 4) / n, 2 * (j - 1 + (k % 4 + 0.5f) / 4) / n - 1, &one);
                    veins += one;
                }
                h[i * w + j] = sum / 16, vein[i * w + j] = veins / 16;
            }
        for (int i = 1; i <= n; i++)
            for (int j = 1; j <= n; j++) {
                float du = (h[(i + 1) * w + j] - h[(i - 1) * w + j]) * n / 4, dv = (h[i * w + j + 1] - h[i * w + j - 1]) * n / 4;
                *out++ = (GfxSlope){(int8_t)(127 * fmaxf(-1, fminf(1, du / 2))), (int8_t)(127 * fmaxf(-1, fminf(1, dv / 2))),
                                    (int8_t)fmaxf(-60, fminf(60, skinShade((i - 0.5f) / n, 2 * (j - 0.5f) / n - 1) - 8 * vein[i * w + j])), 0};
            }
    }
    free(h);
    free(vein);
    for (int f = 0; f < FORMS; f++)
        for (int i = 0; i <= 64; i++)
            for (int e = 0; e < 2; e++) g_petal_iw[f][e][i] = 1 / fmaxf(0.02f, petalWidth(f, e, (i + 0.5f) / 32 - 1));
    // From in shadow, through a rich glow (light coming through) to its light colour, and a velvet sheen.
    for (int k = 0; k < CHROMAS; k++)
        for (int s = 0; s < 3; s++)
            for (int a = 0; a < ASHES; a++)
                for (int i = 0; i < GFX_RAMP; i++) {
                    float ash = a / (ASHES - 1.f);
                    uint32_t dark = tone(CHROMA[k][s][1], ASH[1], ash), light = tone(CHROMA[k][s][0], ASH[0], ash);
                    uint32_t glow = richer(tone(dark, light, 0.52f), 0.35f * (1 - ash));
                    g_petal_ramp[k][s][a][i] = i < 20 ? tone(tone(dark, RGB(0, 0, 0), 0.45f), dark, i / 20.f)
                                             : i < 56 ? tone(dark, glow, (i - 20) / 36.f)
                                             : i < 98 ? tone(glow, light, (i - 56) / 42.f)
                                                      : tone(light, RGB(255, 250, 244), (i - 98) / 30.f * 0.34f);
                }
}

// The points along an unbroken petal, worked out once: u, half its width and how far it curls.
typedef struct { float u, w[2], c; } Along;
static Along g_along[FORMS][2][ALONG + 1];  // small and big petals

typedef struct { float x, y, len, ca, sa, ct, st, curl, wid; int form; } PetalPose;
static PetalPose petalPose(const Petal *p)
{
    float ct = fsin(p->flip + 0.25f), st = fsin(p->flip);
    return (PetalPose){p->x, p->y, p->size, fsin(p->spin + 0.25f), fsin(p->spin), ct, st, p->size * (p->cup * st + p->lean * ct),
                       0.66f * p->size * p->wide, p->form};
}

// (u runs slower near both ends, so evenly spaced points make them round)
static GfxPoint petalAt(const PetalPose *o, float u, float v)
{
    u = fsin(0.25f * fminf(1, fmaxf(-1, u)));
    float a = u * o->len, b = o->wid * petalWidth(o->form, v > 0, u) * (v * o->ct + 0.5f * (v * v - 0.3f) * o->st) + o->curl * (u * u - 0.3f);
    return (GfxPoint){o->x + a * o->ca - b * o->sa, o->y + a * o->sa + b * o->ca};
}

static void petalDraw(const Petal *p)
{
    float r = p->size * 1.4f;
    if (p->x < -r || p->y < -r || p->x > SCREEN_W + r || p->y > SCREEN_H + r) return;
    PetalPose o = petalPose(p);
    int bands = p->size > 8 ? 4 : 3, along = p->size > 8 ? ALONG : ALONG_SMALL;
    float across = 2 * p->size * gfxScale();  // its length in real pixels
    int skin = across > 80 ? 2 : across > 36 ? 1 : 0;
    // The light comes from the upper left; seen from behind, what was raised is sunk.
    float la = -0.55f * o.ca - 0.83f * o.sa, lb = 0.55f * o.sa - 0.83f * o.ca;
    // Broken down from the tip to here; ash reaches further, a step at a time.
    float front = 1.34f - 2.4f * p->gone;
    bool whole = p->gone <= 0;
    if (g_gqn + bands * ASHES + 1 > GOM_POLYS || g_gpn + (bands * ASHES + 1) * 2 * (ALONG + 2) > GOM_POINTS || g_gbn + bands > PETAL_BUMPS) return;
    {  // Its thickness (Luke: not paper-flat): the same outline a little way behind, as the edge
       // you see when it turns side on. Drawn first, so the petal covers the rest of it.
        // Only the sliver that shows is drawn: from the edge behind to just inside the petal's own.
        float thick = (0.07f * p->size + 0.35f) * o.st;
        float side = (thick > 0) == (o.ct > 0) ? -1 : 1, e0 = 1;
        if (!whole) e0 = fmaxf(-1, fminf(1, front - p->torn[side < 0 ? 0 : 6] - 0.12f));
        if (e0 > -0.9f && fabsf(thick) * gfxScale() > 0.6f) {
            PetalPose under = o;
            under.x += thick * o.sa, under.y -= thick * o.ca;
            GfxPoint *q = g_gp + g_gpn;
            for (int i = 0; i <= along; i++) {
                float u = -1 + (e0 + 1) * i / along;
                q[i] = petalAt(&under, u, side);
                q[2 * along + 1 - i] = petalAt(&o, u, side * 0.7f);
            }
            const uint32_t *c = CHROMA[p->kind][p->shade];
            uint32_t edge = tone(tone(c[1], c[0], 0.55f), tone(ASH[1], ASH[0], 0.5f), fminf(1, 2.5f * p->gone));
            g_gq[g_gqn++] = (GfxPoly){tone(edge, RGB(0, 0, 0), 0.25f), 2 * along + 2, NULL, NULL};
            g_gpn += 2 * along + 2;
        }
    }
    for (int n = 0; n < bands; n++) {
        int k = o.st > 0 ? n : bands - 1 - n;  // the far side first
        float v0 = 2.f * k / bands - 1, v1 = v0 + 2.f / bands, mid = (v0 + v1) / 2;
        // Each reaches a little under the next, which then covers the join.
        if (n < bands - 1) *(o.st > 0 ? &v1 : &v0) += o.st > 0 ? 0.06f : -0.06f;
        float lit[2], back = 0;
        for (int e = 2; e >= 0; e--) {  // in its middle, which says which side this is, then at its edges
            float v = e == 2 ? mid : e ? v1 : v0;
            float tx = o.ct + v * o.st, tz = o.st - v * o.ct, face = (0.42f * tz + 0.9f * tx) / sqrtf(tx * tx + tz * tz + 0.0001f);
            if (e == 2) back = face > 0 ? 1 : -0.8f;  // (its back is duller)
            else {  // soft at the turn, as velvet is, and never dark: light comes through it
                face = fmaxf(0, face * back);
                lit[e] = 0.34f + 0.66f * face * (1.5f - 0.5f * face);
            }
        }
        float m0 = v0 * o.ct + 0.5f * (v0 * v0 - 0.3f) * o.st, m1 = v1 * o.ct + 0.5f * (v1 * v1 - 0.3f) * o.st, dm = m1 - m0;
        if (fabsf(dm) < 0.004f) dm = dm < 0 ? -0.004f : 0.004f;
        GfxBump *bump = &g_gb[g_gbn++];
        *bump = (GfxBump){o.x, o.y, o.ca, o.sa, 1 / o.len, o.curl, g_petal_iw[o.form][mid > 0], 1 / o.wid, m0, (v1 - v0) / dm, v0, v1,
                          18 + 70 * lit[0], 70 * (lit[1] - lit[0]) / (v1 - v0), dm > 0 ? BUMP * la : -BUMP * la, BUMP * lb,
                          g_skins[skin], SKIN_SIZE[skin]};
        m0 *= o.wid, m1 *= o.wid;
        float t0 = p->torn[k * 6 / bands], t1 = p->torn[(k + 1) * 6 / bands], e0 = 1, e1 = 1;
        if (!whole) {  // ragged where it has broken off
            e0 = fminf(1, front - t0), e1 = fminf(1, front - t1);
            if (e0 <= -0.98f && e1 <= -0.98f) continue;
            e0 = fmaxf(-1, e0), e1 = fmaxf(-1, e1);
        }
        float a0 = -1, a1 = -1;
        for (int part = whole ? ASHES - 1 : 0; part < ASHES; part++) {
            // (as ragged as the edge). The ash starts beyond the tip and creeps in over the first
            // moments: it used to cover the tip all at once as the breakdown began (Luke saw it on red).
            float to = part == ASHES - 1 ? 2 : front - 1.05f + 0.22f * part + fmaxf(0, 1.6f - 6 * p->gone);
            float b0 = fminf(to - 1.6f * t0, e0), b1 = fminf(to - 1.6f * t1, e1);
            if (part == ASHES - 1) b0 = e0, b1 = e1;
            if (b0 <= a0 && b1 <= a1) continue;
            b0 = fmaxf(a0, b0), b1 = fmaxf(a1, b1);
            int steps = whole ? along : 2 + (int)((fmaxf(b0, b1) - fminf(a0, a1)) * along / 2);
            if (steps > ALONG) steps = ALONG;
            GfxPoint *q = g_gp + g_gpn;
            if (whole) {
                const Along *l = g_along[p->form][p->size > 8];
                for (int i = 0; i <= steps; i++) {
                    float a = l[i].u * o.len, c = o.curl * l[i].c, e = m0 * l[i].w[v0 > 0] + c, f = m1 * l[i].w[v1 > 0] + c;
                    float ax = o.x + a * o.ca, ay = o.y + a * o.sa;
                    q[i] = (GfxPoint){ax - e * o.sa, ay + e * o.ca};
                    q[2 * steps + 1 - i] = (GfxPoint){ax - f * o.sa, ay + f * o.ca};
                }
            } else for (int i = 0; i <= steps; i++) {
                float t = (float)i / steps;
                q[i] = petalAt(&o, a0 + (b0 - a0) * t, v0);
                q[2 * steps + 1 - i] = petalAt(&o, a1 + (b1 - a1) * t, v1);
            }
            g_gq[g_gqn++] = (GfxPoly){0, 2 * steps + 2, bump, g_petal_ramp[p->kind][p->shade][whole ? 0 : part]};
            g_gpn += 2 * steps + 2;
            a0 = fmaxf(-1, b0 - 0.03f), a1 = fmaxf(-1, b1 - 0.03f);
        }
    }
}

// Pieces of ash come off along the broken edge: flakes that flutter, and specks of dust.
static void petalShed(Petal *p, float dt)
{
    float was = p->gone;
    p->gone += p->pace * dt;
    if (p->gone >= 1) p->on = false;
    PetalPose o = petalPose(p);
    for (p->owed += (p->gone - was) * (16 + 14 * p->depth); p->owed >= 1; p->owed--) {
        float v = 2 * frand() - 1, u = fminf(0.95f, 1.34f - 2.4f * p->gone - 0.34f * frand());
        if (u < -0.95f) continue;
        GfxPoint at = petalAt(&o, u, v);
        bool dust = frand() < 0.45f;
        float shade = frand();
        Flake *f = &g_flakes[g_flake_next];
        g_flake_next = (g_flake_next + 1) % FLAKES;
        *f = (Flake){.x = at.x, .y = at.y, .vx = p->vx * 0.8f + 50 * (frand() - 0.5f), .vy = p->vy * 0.8f + 50 * (frand() - 0.65f),
                     .spin = frand(), .rate = 1.6f * (frand() - 0.5f), .flip = frand(), .flip_rate = 0.4f + 0.9f * frand(),
                     .size = dust ? p->depth * (0.5f + 0.6f * frand()) : p->size * (0.11f + 0.17f * frand()),
                     .life = dust ? 1.2f + 1.6f * frand() : 0.9f + 1.3f * frand(),
                     .from = tone(CHROMA[p->kind][p->shade][1], CHROMA[p->kind][p->shade][0], shade),
                     .ash = tone(ASH[1], ASH[0], shade), .form = dust ? 255 : (uint8_t)(rand() % 4), .on = true};
    }
}

static void flakeDraw(const Flake *f)
{
    static const float forms[4][5][2] = {{{1, 0.1f}, {0.2f, 0.75f}, {-0.8f, 0.5f}, {-0.7f, -0.6f}, {0.35f, -0.7f}},
                                         {{1, -0.2f}, {0.3f, 0.5f}, {-0.35f, 0.9f}, {-1, -0.1f}, {-0.1f, -0.55f}},
                                         {{0.9f, 0.5f}, {-0.2f, 0.35f}, {-1, 0.6f}, {-0.6f, -0.45f}, {0.5f, -0.6f}},
                                         {{1, 0}, {0.45f, 0.4f}, {-0.55f, 0.65f}, {-0.9f, -0.3f}, {0.1f, -0.85f}}};
    float k = f->age / f->life, size = f->size * (1 - k * k);
    if (f->x < -9 || f->y < -9 || f->x > SCREEN_W + 9 || f->y > SCREEN_H + 9) return;
    int count = f->form == 255 ? 4 : 5;
    if (g_gqn >= GOM_POLYS || g_gpn + count > GOM_POINTS) return;
    GfxPoint *q = g_gp + g_gpn;
    if (count == 4) {
        q[0] = (GfxPoint){f->x - size, f->y}, q[1] = (GfxPoint){f->x, f->y - size};
        q[2] = (GfxPoint){f->x + size, f->y}, q[3] = (GfxPoint){f->x, f->y + size};
    } else {
        float ca = fsin(f->spin + 0.25f), sa = fsin(f->spin), thin = 0.2f + 0.8f * fabsf(fsin(f->flip));
        for (int i = 0; i < 5; i++) {
            float a = forms[f->form][i][0] * size, b = forms[f->form][i][1] * size * thin;
            q[i] = (GfxPoint){f->x + a * ca - b * sa, f->y + a * sa + b * ca};
        }
    }
    g_gpn += count;
    g_gq[g_gqn++] = (GfxPoly){tone(tone(f->from, f->ash, 0.45f + 3 * f->age), ASH[1], k * 0.6f), count, NULL, NULL};
}

// The wind at x, y: to the right in slow eddies.
static void windAt(float x, float y, float depth, float flow, float gust, float *wx, float *wy)
{
    float u = x / SCREEN_W, v = y / SCREEN_H;
    *wx = 135 + 60 * fsin(v * 1.1f + flow * 0.045f) + 170 * gust * (0.6f + 0.4f * fsin(v * 0.8f + depth));
    *wy = 8 + 75 * fsin(u * 1.2f - flow * 0.06f + v * 0.5f) - 70 * gust * fsin(u * 0.9f + 0.1f);
}

static void drawGommage(bool fresh, float dt)
{
    const Feel *f = &g_feel;
    static float gust, pace, flow, shed, secs;
    static int kind, puff_next;
    static struct { float x, y, age, power; } puffs[PUFFS];
    static float kick_was;
    if (fresh) {
        memset(g_petals, 0, sizeof g_petals);
        memset(g_flakes, 0, sizeof g_flakes);
        if (!g_gp) {
            g_gp = malloc(GOM_POINTS * sizeof *g_gp);
            g_gq = malloc(GOM_POLYS * sizeof *g_gq);
            g_gb = malloc(PETAL_BUMPS * sizeof *g_gb);
        }
        // Rose petals, as the game's are (looked at on its own site, drawn here from scratch): short
        // and broad, nearly as wide as long, out quickly from a small foot to a blunt end, and
        // never quite regular: each side has its own swell and its own slight lumps. A round
        // shell, a shield widest near the end, a fan with a flat end, an oval, a narrow one as if
        // half folded, and a squarish one. {how wide, how fast out of the foot, how blunt, how round}
        static const float form[FORMS][4] = {{1.34f, 0.45f, 5, 0.42f}, {1.26f, 0.62f, 3.2f, 0.5f}, {1.38f, 0.85f, 7, 0.34f},
                                             {1.12f, 0.5f, 2.4f, 0.56f}, {0.74f, 0.6f, 2.8f, 0.6f}, {1.22f, 0.36f, 8, 0.36f}};
        for (int f = 0; f < FORMS; f++) {
            for (int e = 0; e < 2; e++) {
                float top = 0, a = 1.7f * f + 2.9f * e, swell = 1 + (e ? 0.09f : -0.09f) * fsin(0.37f * f + 0.1f);
                float *w = g_petal_w[f][e];
                for (int i = 0; i <= 64; i++) {
                    float t = i / 64.f;
                    w[i] = powf(t, form[f][1]) * powf(1 - powf(t, form[f][2]), form[f][3]) *
                           (1 + 0.055f * sinf(a + 7.3f * t) + 0.04f * sinf(2.3f * a + 15.1f * t) + 0.025f * sinf(0.7f * a + 27 * t));
                    top = fmaxf(top, w[i]);
                }
                for (int i = 0; i <= 64; i++) w[i] *= form[f][0] * swell / top;
            }
            for (int big = 0; big < 2; big++)
                for (int i = 0, n = big ? ALONG : ALONG_SMALL; i <= n; i++) {
                    float u = fsin(0.25f * (2.f * i / n - 1));
                    g_along[f][big][i] = (Along){u, {petalWidth(f, 0, u), petalWidth(f, 1, u)}, u * u - 0.3f};
                }
        }
        petalSkins();
        gust = shed = secs = 0;
        kind = 0;
        for (int i = 0; i < PUFFS; i++) puffs[i].age = PUFF_SECS;
        for (int i = 0; i < 70; i++) petalAdd(kind, SCREEN_W * (frand() * 0.8f - 0.1f), SCREEN_H * frand(), 130);
    }
    // Quiet music only drifts (Luke: no gusts without a real kick or loudness): the breeze and
    // the pace go by how loud it really is, and a puff by how hard the beat really hit.
    gust += (f->pulse * 0.3f * f->loud - gust) * 0.06f;  // the bass, as a breeze under the puffs
    pace += (f->energy * (0.25f + 0.75f * f->loud) - pace) * 0.05f;
    flow += dt * (0.5f + pace);
    for (int i = 0; i < PUFFS; i++) puffs[i].age += dt;
    if (f->kick > kick_was + 0.2f && f->hit > 0.12f) {  // a beat
        puff_next = (puff_next + 1) % PUFFS;
        puffs[puff_next].x = SCREEN_W * (0.05f + 0.6f * frand());
        puffs[puff_next].y = SCREEN_H * (0.15f + 0.7f * frand());
        puffs[puff_next].age = 0;
        puffs[puff_next].power = (0.7f + 0.5f * f->pulse) * f->hit;
    }
    kick_was = f->kick;
    if (!g_gp || !g_gq || !g_gb) return gfxClear(RGB(0, 0, 0));

    secs += dt;
    if (secs >= CHROMA_SECS + CHROMA_GAP) {
        secs -= CHROMA_SECS + CHROMA_GAP;
        kind = (kind + 1) % CHROMAS;
    }
    if (secs < CHROMA_SECS) {  // in from the left, most of them in a stream that wanders up and down
        float stream = SCREEN_H * (0.45f + 0.34f * fsin(flow * 0.05f));
        for (shed += dt * (20 + 20 * pace + 10 * gust); shed >= 1; shed--) {
            float y = frand() < 0.6f ? stream + 300 * (frand() + frand() - 1) : SCREEN_H * (frand() * 1.2f - 0.15f);
            petalAdd(kind, -24 - 50 * frand(), y, 130 + 80 * gust);
        }
    }
    for (int i = 0; i < PETALS; i++) {
        Petal *p = &g_petals[i];
        if (!p->on) continue;
        p->age += dt;
        if (p->x > SCREEN_W + 30 || p->y > SCREEN_H + 60 || p->y < -70) {
            p->on = false;
            continue;
        }
        float wx, wy;
        windAt(p->x, p->y, p->depth, flow, gust, &wx, &wy);
        float ease = fminf(1, 1.6f * dt);
        p->vx += (wx * p->depth - p->vx) * ease;
        p->vy += (wy * p->depth - p->vy) * ease;
        // A puff: a quick push outwards and along the wind, strongest at its middle, that also
        // sets the petal tumbling; the wind then settles it again.
        float tumble = 0;
        for (int k = 0; k < PUFFS; k++) {
            if (puffs[k].age >= PUFF_SECS) continue;
            float dx = p->x - puffs[k].x, dy = p->y - puffs[k].y, d = sqrtf(dx * dx + dy * dy) + 1;
            float near = fmaxf(0, 1 - d / 520);
            float push = puffs[k].power * fsin(0.5f * puffs[k].age / PUFF_SECS) * p->depth;
            float local = push * near * near * (3 - 2 * near) * 2000;
            p->vx += (local * (0.55f + 0.6f * dx / d) + push * 150) * dt;
            p->vy += (local * 0.75f * dy / d - push * 40) * dt;
            tumble += push * (0.4f + 3 * near);
        }
        p->x += (p->vx + 16 * fsin(p->flip)) * dt;
        p->y += (p->vy + 12 * fsin(p->flip + 0.25f)) * dt;
        // A puff doesn't spin it up and drop it (Luke: they turned too quickly, then stopped too
        // quickly): it gives it some turning, which it picks up over a moment and loses slowly.
        p->twist += 0.8f * tumble * dt - p->twist * fminf(1, dt / 1.8f);
        p->whirl += (p->twist - p->whirl) * fminf(1, dt / 0.4f);
        p->spin += p->rate * dt * (1 + 0.6f * gust + p->whirl);
        p->flip += p->flip_rate * dt * (1 + 0.8f * gust + 1.4f * p->whirl);
        if (p->x > p->until) petalShed(p, dt);
    }
    for (int i = 0; i < FLAKES; i++) {
        Flake *a = &g_flakes[i];
        if (!a->on) continue;
        a->age += dt;
        if (a->age >= a->life || a->x > SCREEN_W + 10) {
            a->on = false;
            continue;
        }
        float wx, wy;  // light, so the wind has it at once, and it lifts
        windAt(a->x, a->y, 0.8f, flow, gust, &wx, &wy);
        float ease = fminf(1, 1.1f * dt);
        a->vx += (wx - a->vx) * ease;
        a->vy += (wy - 45 - a->vy) * ease;
        a->x += (a->vx + 14 * fsin(a->flip)) * dt;
        a->y += (a->vy + 14 * fsin(a->flip + 0.25f)) * dt;
        a->spin += a->rate * dt;
        a->flip += a->flip_rate * dt;
    }
    g_gpn = g_gqn = g_gbn = 0;
    for (int near = 0; near < 2; near++) {  // the close ones over the far ones, the ash between
        for (int i = 0; i < PETALS; i++)
            if (g_petals[i].on && (g_petals[i].depth > 0.95f) == near) petalDraw(&g_petals[i]);
        for (int i = 0; i < FLAKES && !near; i++)
            if (g_flakes[i].on) flakeDraw(&g_flakes[i]);
    }
    gfxPolys(RGB(0, 0, 0), g_gp, g_gq, g_gqn);  // pure black behind (Luke)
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
    case AMBIENT_GOMMAGE: drawGommage(fresh, dt); break;
    }
}
