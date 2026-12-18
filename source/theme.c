// Colour themes. Everything is a handful of colour values per frame, so even the
// animated Rainbow costs nothing next to drawing.
#include "theme.h"
#include <math.h>
#include <switch.h>
#include "gfx.h"

// bg 0: the standard dark greys. anim: 0 none, 1 Rainbow, 2 Aurora (drifts green to violet).
typedef struct {
    const char *name;
    uint32_t accent, accent2;
    uint32_t bg, panel, sel, dim;
    int anim;
} ThemeDef;

#define PLAIN(n, c) {n, c, c, 0, 0, 0, 0, 0}
static const ThemeDef THEMES[THEME_COUNT] = {
    [THEME_TEAL] = PLAIN("Teal", RGB(0, 212, 200)),
    [THEME_BLUE] = PLAIN("Blue", RGB(64, 156, 255)),
    [THEME_PURPLE] = PLAIN("Purple", RGB(170, 120, 255)),
    [THEME_PINK] = PLAIN("Pink", RGB(255, 100, 176)),
    [THEME_RED] = PLAIN("Red", RGB(255, 84, 84)),
    [THEME_ORANGE] = PLAIN("Orange", RGB(255, 150, 50)),
    [THEME_GOLD] = PLAIN("Gold", RGB(250, 206, 50)),
    [THEME_GREEN] = PLAIN("Green", RGB(60, 220, 110)),
    [THEME_NEON] = {"Neon", RGB(255, 46, 196), RGB(0, 238, 255), RGB(13, 8, 22), RGB(24, 14, 38), RGB(46, 28, 68),
                    RGB(160, 140, 186), 0},
    [THEME_RAINBOW] = {"Rainbow", RGB(255, 0, 0), RGB(255, 0, 0), 0, 0, 0, 0, 1},
    [THEME_SUNSET] = {"Sunset", RGB(255, 128, 60), RGB(255, 64, 140), RGB(22, 11, 16), RGB(36, 19, 26),
                      RGB(64, 34, 44), RGB(186, 150, 150), 0},
    [THEME_OCEAN] = {"Ocean", RGB(30, 200, 255), RGB(40, 110, 255), RGB(6, 14, 26), RGB(11, 24, 42), RGB(22, 44, 72),
                     RGB(130, 160, 190), 0},
    [THEME_AURORA] = {"Aurora", RGB(60, 255, 160), RGB(170, 90, 255), RGB(7, 16, 20), RGB(13, 27, 34),
                      RGB(26, 50, 60), RGB(135, 170, 170), 2},
    [THEME_FIRE] = {"Fire", RGB(255, 96, 30), RGB(255, 214, 60), RGB(20, 10, 8), RGB(34, 17, 13), RGB(62, 32, 24),
                    RGB(190, 150, 135), 0},
    [THEME_MATRIX] = {"Matrix", RGB(40, 255, 90), RGB(0, 140, 50), RGB(0, 0, 0), RGB(6, 16, 8), RGB(14, 38, 18),
                      RGB(90, 170, 105), 0},
    [THEME_GALAXY] = {"Galaxy", RGB(140, 110, 255), RGB(255, 120, 220), RGB(8, 7, 22), RGB(17, 15, 38),
                      RGB(34, 30, 70), RGB(150, 145, 190), 0},
    [THEME_MONO] = PLAIN("Mono", RGB(240, 240, 240)),
    // Its colours follow the playing track's cover (themeFrame); these are until one is known.
    [THEME_ALBUM] = {"Album art", RGB(64, 156, 255), RGB(64, 156, 255), RGB(14, 15, 19), RGB(22, 24, 30),
                     RGB(40, 44, 56), RGB(140, 146, 160), 3},
};

ThemeColours g_theme;
static int g_cur = -1;
static float g_hue;  // Rainbow's current hue, degrees
static float g_art_h = 212.f, g_art_s = 0.75f;       // Album art: where it is now (hue, saturation)
static float g_art_th = 212.f, g_art_ts = 0.75f;     // and where it is going
static u64 g_art_ms;                                 // its last step
static void albumArtStep(u64 ms);
// Relative luminance (0..1) of an RGB() colour, as WCAG measures contrast.
static float lumaOf(uint32_t c)
{
    float ch[3] = {(c & 255) / 255.f, ((c >> 8) & 255) / 255.f, ((c >> 16) & 255) / 255.f};
    for (int i = 0; i < 3; i++) ch[i] = ch[i] <= 0.04045f ? ch[i] / 12.92f : powf((ch[i] + 0.055f) / 1.055f, 2.4f);
    return 0.2126f * ch[0] + 0.7152f * ch[1] + 0.0722f * ch[2];
}

uint32_t themeMix(uint32_t a, uint32_t b, int t)
{
    int ar = a & 255, ag = (a >> 8) & 255, ab = (a >> 16) & 255;
    int br = b & 255, bg = (b >> 8) & 255, bb = (b >> 16) & 255;
    return RGB(ar + (br - ar) * t / 255, ag + (bg - ag) * t / 255, ab + (bb - ab) * t / 255);
}

static uint32_t hsv(float h, float s, float v)
{
    h = fmodf(h, 360.f);
    if (h < 0) h += 360.f;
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

static void derive(uint32_t accent, uint32_t accent2)
{
    const uint32_t black = RGB(0, 0, 0), white = RGB(255, 255, 255);
    g_theme.accent = accent;
    g_theme.accent2 = accent2;
    g_theme.accent_dark = themeMix(black, accent, 115);
    g_theme.accent_mid = themeMix(black, accent2, 145);
    g_theme.on_accent = themeMix(black, accent, 38);
    g_theme.chosen_dim_bg = themeMix(g_theme.sel, accent, 60);
    g_theme.chosen_dim_fg = themeMix(accent, white, 150);
}

const char *themeName(int t) { return THEMES[t >= 0 && t < THEME_COUNT ? t : 0].name; }
int themeGet(void) { return g_cur; }

void themeSet(int t)
{
    if (t < 0 || t >= THEME_COUNT) t = THEME_BLUE;  // the default (Luke, 13 Dec)
    g_cur = t;
    const ThemeDef *d = &THEMES[t];
    if (d->bg) {  // the special themes bring their own backgrounds
        g_theme.bg = d->bg;
        g_theme.panel = d->panel;
        g_theme.sel = d->sel;
        g_theme.dim = d->dim;
    } else {
        g_theme.bg = RGB(14, 15, 19);
        g_theme.panel = RGB(22, 24, 30);
        g_theme.sel = RGB(40, 44, 56);
        g_theme.dim = RGB(140, 146, 160);
    }
    g_theme.text = RGB(236, 238, 242);
    g_theme.err = RGB(255, 110, 110);
    derive(d->accent, d->accent2);
    themeFrame();
}

void themeFrame(void)
{
    if (g_cur < 0) themeSet(THEME_TEAL);
    // One trip round the colour wheel every 12 seconds (also turns the Rainbow swatch).
    u64 ms = armTicksToNs(armGetSystemTick()) / 1000000ull;
    g_hue = (float)(ms % 12000) * (360.f / 12000.f);
    if (THEMES[g_cur].anim == 1) {
        derive(hsv(g_hue, 0.78f, 1.f), hsv(g_hue + 60.f, 0.78f, 1.f));
    } else if (THEMES[g_cur].anim == 2) {
        // Aurora: sways between green and violet, once every 20 seconds.
        float k = 0.5f - 0.5f * cosf((float)(ms % 20000) * (6.2831853f / 20000.f));
        derive(hsv(150.f + 120.f * k, 0.72f, 1.f), hsv(270.f - 120.f * k, 0.65f, 1.f));
    } else if (THEMES[g_cur].anim == 3) {
        albumArtStep(ms);
    }
}

void themeSetArt(uint32_t rgb)
{
    if (!rgb) return;
    float r = (rgb & 255) / 255.f, g = ((rgb >> 8) & 255) / 255.f, b = ((rgb >> 16) & 255) / 255.f;
    float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b)), d = mx - mn, h = 0;
    if (d > 1e-4f) {
        if (mx == r) h = 60.f * fmodf((g - b) / d, 6.f);
        else if (mx == g) h = 60.f * ((b - r) / d + 2.f);
        else h = 60.f * ((r - g) / d + 4.f);
        if (h < 0) h += 360.f;
    }
    float sat = mx > 0 ? d / mx : 0;
    if (sat < 0.12f) {  // a black-and-white cover: a quiet silver, keeping the hue it had
        g_art_ts = 0.08f;
        return;
    }
    g_art_th = h;
    g_art_ts = fminf(0.85f, fmaxf(0.55f, sat));  // always vivid enough to read as the accent
}

// Album art: eases the colours to the cover's over about a second (the short way round the wheel).
static void albumArtStep(u64 ms)
{
    float dt = g_art_ms ? (float)(ms - g_art_ms) / 1000.f : 1.f;
    g_art_ms = ms;
    float k = 1.f - expf(-dt * 3.f);
    float dh = fmodf(g_art_th - g_art_h + 540.f, 360.f) - 180.f;
    g_art_h = fmodf(g_art_h + dh * k + 360.f, 360.f);
    g_art_s += (g_art_ts - g_art_s) * k;
    // Backgrounds: the standard greys with a little of the cover's hue in them.
    float tint = g_art_s * 0.9f;
    g_theme.bg = themeMix(RGB(14, 15, 19), hsv(g_art_h, 0.6f, 0.13f), (int)(255 * tint * 0.55f));
    g_theme.panel = themeMix(RGB(22, 24, 30), hsv(g_art_h, 0.5f, 0.19f), (int)(255 * tint * 0.55f));
    g_theme.sel = themeMix(RGB(40, 44, 56), hsv(g_art_h, 0.45f, 0.32f), (int)(255 * tint * 0.5f));
    g_theme.dim = themeMix(RGB(140, 146, 160), hsv(g_art_h, 0.2f, 0.68f), (int)(255 * tint * 0.5f));
    // Readable: the accent must stand out from the dark backgrounds and keep dark text on it
    // legible, so deep hues (blue, violet, red) are lifted towards white until bright enough.
    float sat = g_art_s;
    uint32_t a = hsv(g_art_h, sat, 1.f);
    while (sat > 0.2f && lumaOf(a) < 0.42f) sat -= 0.04f, a = hsv(g_art_h, sat, 1.f);
    derive(a, a);
}

uint32_t themeBarColour(uint32_t tint, int b, int bands)
{
    if (bands < 1) bands = 1;
    if (g_cur == THEME_RAINBOW) return hsv(g_hue + b * 300.f / bands, 0.8f, 1.f);
    if (g_theme.accent2 != g_theme.accent) return themeMix(g_theme.accent, g_theme.accent2, b * 255 / bands);
    return themeMix(tint, g_theme.accent, b * 255 / bands);
}

void themeDrawSwatch(int t, int cx, int cy, int r)
{
    if (t == THEME_ALBUM) {  // a record: the cover's colour now, round a dark centre
        gfxCircle(cx, cy, r, hsv(g_art_h, g_art_s, 1.f));
        gfxCircle(cx, cy, r * 9 / 20, RGB(20, 20, 24));
        gfxCircle(cx, cy, r * 3 / 20, hsv(g_art_h, g_art_s, 1.f));
    } else if (t == THEME_RAINBOW) {
        for (int i = 0; i < 5; i++) gfxCircle(cx, cy, r - i * r / 5, hsv(g_hue + i * 60.f, 0.8f, 1.f));
    } else if (THEMES[t].accent2 != THEMES[t].accent) {  // two-tone: accent ring round the second colour
        if (THEMES[t].bg) gfxCircle(cx, cy, r, THEMES[t].bg);
        gfxCircle(cx, cy, r - 2, THEMES[t].accent);
        gfxCircle(cx, cy, r * 11 / 20, THEMES[t].accent2);
    } else {
        gfxCircle(cx, cy, r, THEMES[t].accent);
    }
}
