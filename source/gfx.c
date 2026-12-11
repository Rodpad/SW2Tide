#include "gfx.h"

#include <switch.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#pragma GCC diagnostic ignored "-Wunused-function"
#include "stb_truetype.h"

static Framebuffer g_fb;
static bool g_fb_ok;
static uint32_t *g_canvas;  // g_w * g_h real pixels
static int g_w = SCREEN_W, g_h = SCREEN_H;
static float g_s = 1.f;  // real pixels per layout pixel

typedef struct {
    unsigned char *data;
    stbtt_fontinfo info;
    bool ok;
} Font;
static Font g_fonts[2];

// Glyph cache: (font, real px, codepoint) -> alpha bitmap.
typedef struct {
    uint32_t key_cp;
    uint16_t key_px;
    uint8_t key_font, used;
    int16_t w, h, xoff, yoff, advance;
    unsigned char *bitmap;
} Glyph;
#define GLYPH_SLOTS 4096
static Glyph g_glyphs[GLYPH_SLOTS];

// The canvas is the framebuffer's own linear shadow buffer when its rows are packed
// (no copy each frame), otherwise a separate buffer copied in at the end of a frame.
static bool g_direct;
static int g_full_w = SCREEN_W, g_full_h = SCREEN_H;  // the size the screen opened at
static bool g_low;                                    // drawing at 1080p for now (gfxSetLowRes)

// Frame timing, logged now and then so a slow resolution shows up in the console.
static u64 g_t_last, g_t_sum, g_t_present, g_t_wait;
static int g_t_frames;

static unsigned char *readAll(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *d = n > 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = NULL;
    }
    fclose(f);
    return d;
}

float gfxScale(void) { return g_s; }
int gfxCanvasW(void) { return g_w; }
int gfxCanvasH(void) { return g_h; }

// Layout -> real pixels.
static inline int P(float v) { return (int)lroundf(v * g_s); }
static inline int PX(int px)
{
    int p = (int)lroundf((float)px * g_s);
    return p < 1 ? 1 : p;
}

// ---------------------------------------------------------------- fast present
// libounce's framebufferEnd converts the linear shadow buffer to the display's block-linear
// layout with a function call and a memcpy for every 4 pixels: about 40 ms a frame at 4K.
// presentFast does the same conversion a whole 512-byte GOB at a time, in the order the
// destination is laid out, then flushes and presents the image as framebufferEnd does.
// It leans on libounce internals, so gfxInit checks them and falls back to framebufferEnd
// when anything doesn't match.
extern u32 cpuwinPixelOffset(u32 width, u32 x, u32 y) __attribute__((weak));
extern void *cpuwinGetDefault(void) __attribute__((weak));
extern Result cpuwinPresentImage(void *win, u32 slot) __attribute__((weak));

// Helper threads on cores 1 and 2: big copies are split between them and the UI thread.
#define GFX_HELPERS 2
typedef void (*PartFn)(int part, int parts);
static Thread g_wk[GFX_HELPERS];
static UEvent g_wk_go[GFX_HELPERS], g_wk_done[GFX_HELPERS];
static PartFn g_wk_fn;
static int g_wk_count;
static volatile bool g_wk_quit;

static void helperMain(void *arg)
{
    int i = (int)(intptr_t)arg;
    for (;;) {
        waitSingle(waiterForUEvent(&g_wk_go[i]), -1);
        if (g_wk_quit) break;
        g_wk_fn(i + 1, g_wk_count + 1);
        ueventSignal(&g_wk_done[i]);
    }
}

static void helpersStart(void)
{
    for (int i = 0; i < GFX_HELPERS; i++) {
        ueventCreate(&g_wk_go[i], true);
        ueventCreate(&g_wk_done[i], true);
        if (R_FAILED(threadCreate(&g_wk[i], helperMain, (void *)(intptr_t)i, NULL, 0x8000, 0x2C, 1 + i)) &&
            R_FAILED(threadCreate(&g_wk[i], helperMain, (void *)(intptr_t)i, NULL, 0x8000, 0x2C, -2)))
            break;
        if (R_FAILED(threadStart(&g_wk[i]))) {
            threadClose(&g_wk[i]);
            break;
        }
        g_wk_count++;
    }
    LOG("gfx: %d helper thread(s) for copies", g_wk_count);
}

static void helpersStop(void)
{
    g_wk_quit = true;
    for (int i = 0; i < g_wk_count; i++) ueventSignal(&g_wk_go[i]);
    for (int i = 0; i < g_wk_count; i++) {
        threadWaitForExit(&g_wk[i]);
        threadClose(&g_wk[i]);
    }
    g_wk_count = 0;
}

// Runs fn(part, parts) for every part, the UI thread doing part 0, and returns when all are done.
static void runParts(PartFn fn)
{
    if (!g_wk_count) {
        fn(0, 1);
        return;
    }
    g_wk_fn = fn;
    for (int i = 0; i < g_wk_count; i++) ueventSignal(&g_wk_go[i]);
    fn(0, g_wk_count + 1);
    for (int i = 0; i < g_wk_count; i++) waitSingle(waiterForUEvent(&g_wk_done[i]), -1);
}

static bool g_fast;  // presentFast is in use

// The NWindow fields libounce's framebuffer keeps: current image, width, height, pixel format.
static inline u32 *winFields(void) { return (u32 *)((u8 *)g_fb.win + 0x40); }

// Byte offset of pixel (x, y) in a Switch 2 display image (GOBs of 64 B x 8 rows, 16 GOBs a block).
static inline u32 blOffset(u32 width, u32 x, u32 y)
{
    u32 gobs_per_row = (width * 4 + 63) >> 6;
    u32 t = gobs_per_row * (y >> 7) + (x >> 4);
    t = t * 16 + ((y >> 3) & 15);
    t = t * 2 + ((x >> 3) & 1);
    t = t * 2 + ((y >> 2) & 1);
    t = t * 2 + ((x >> 2) & 1);
    t = t * 4 + (y & 3);
    return t * 16 + (x & 3) * 4;
}

static bool fastCheck(int w, int h)
{
    if (!cpuwinPixelOffset || !cpuwinGetDefault || !cpuwinPresentImage) return false;
    if (!g_direct || !g_fb.buf || (w & 15) || (h & 7)) return false;
    u32 *f = winFields();
    if (f[0] >= g_fb.num_fbs || f[1] != (u32)w || f[2] != (u32)h || f[3] != PIXEL_FORMAT_RGBA_8888) {
        LOG("gfx: fast present off (window %u %ux%u fmt %u)", f[0], f[1], f[2], f[3]);
        return false;
    }
    for (int y = 0; y < h; y += 7)
        for (int x = 0; x < w; x += 13)
            if (blOffset(w, x, y) != cpuwinPixelOffset(w, x, y)) {
                LOG("gfx: fast present off (layout differs at %d,%d)", x, y);
                return false;
            }
    if (blOffset(w, w - 1, h - 1) + 4 > g_fb.fb_size) return false;
    return true;
}

static u8 *g_pf_dst;

// Converts the GOB columns [gx0, gx1) of every block row, then flushes what it wrote.
static void presentPart(int part, int parts)
{
    const u8 *src = (const u8 *)g_canvas;
    size_t pitch = (size_t)g_w * 4;
    int gobs_x = g_w / 16, blocks_y = (g_h + 127) / 128;
    int gx0 = gobs_x * part / parts, gx1 = gobs_x * (part + 1) / parts;
    for (int by = 0; by < blocks_y; by++) {
        u8 *start = g_pf_dst + ((size_t)by * gobs_x + gx0) * 8192, *d = start;
        for (int gx = gx0; gx < gx1; gx++) {
            for (int gy = 0; gy < 16; gy++, d += 512) {
                int y0 = by * 128 + gy * 8;
                if (y0 >= g_h) {
                    d += (size_t)(16 - gy) * 512;
                    break;
                }
                const u8 *s = src + (size_t)y0 * pitch + (size_t)gx * 64;
                // One GOB: rows 0-3 then 4-7; each 16-byte line holds 4 pixels of one row.
                for (int half = 0; half < 2; half++) {
                    const u8 *r = s + (size_t)half * 4 * pitch;
                    u8 *o = d + half * 128;
                    for (int q = 0; q < 2; q++) {  // pixels 0-7 at +0, 8-15 at +256
                        const u8 *rr = r + q * 32;
                        u8 *oo = o + q * 256;
                        memcpy(oo + 0, rr, 16);
                        memcpy(oo + 16, rr + pitch, 16);
                        memcpy(oo + 32, rr + 2 * pitch, 16);
                        memcpy(oo + 48, rr + 3 * pitch, 16);
                        memcpy(oo + 64, rr + 16, 16);
                        memcpy(oo + 80, rr + 16 + pitch, 16);
                        memcpy(oo + 96, rr + 16 + 2 * pitch, 16);
                        memcpy(oo + 112, rr + 16 + 3 * pitch, 16);
                    }
                }
            }
        }
        armDCacheFlush(start, (size_t)(d - start));
    }
}

static void presentFast(void)
{
    u32 slot = winFields()[0];
    g_pf_dst = (u8 *)g_fb.buf + (size_t)g_fb.fb_size * slot;
    runParts(presentPart);
    Result rc = cpuwinPresentImage(cpuwinGetDefault(), slot);
    if (R_FAILED(rc)) {
        LOG("gfx: present failed 0x%x; back to framebufferEnd", rc);
        g_fast = false;
    }
}

// ---------------------------------------------------------------- snapshot
// A copy of the whole canvas, for screens whose still parts are costly to redraw at 4K.
static uint32_t *g_snap;
static int g_snap_w, g_snap_h;
static uint64_t g_snap_key;
static bool g_snap_ok, g_snap_save;
static int g_snap_hits, g_snap_saves;

static void snapPart(int part, int parts)
{
    size_t rows0 = (size_t)g_h * part / parts, rows1 = (size_t)g_h * (part + 1) / parts;
    size_t o = rows0 * g_w, n = (rows1 - rows0) * g_w * 4;
    if (g_snap_save) memcpy(g_snap + o, g_canvas + o, n);
    else memcpy(g_canvas + o, g_snap + o, n);
}

bool gfxSnapshotRestore(uint64_t key)
{
    if (!g_snap_ok || key != g_snap_key || g_snap_w != g_w || g_snap_h != g_h) return false;
    g_snap_save = false;
    runParts(snapPart);
    g_snap_hits++;
    return true;
}

void gfxSnapshotSave(uint64_t key)
{
    if (!g_snap || g_snap_w != g_w || g_snap_h != g_h) {
        free(g_snap);
        g_snap = malloc((size_t)g_w * g_h * 4);
        g_snap_w = g_w;
        g_snap_h = g_h;
        g_snap_ok = false;
        if (!g_snap) {
            LOG("gfx: no memory for a %dx%d snapshot", g_w, g_h);
            return;
        }
    }
    g_snap_save = true;
    runParts(snapPart);
    g_snap_key = key;
    g_snap_ok = true;
    g_snap_saves++;
}

void gfxSnapshotDrop(void)
{
    free(g_snap);
    g_snap = NULL;
    g_snap_ok = false;
}

// ---------------------------------------------------------------- fades
// Mixing a saved copy of part of the canvas back over what is drawn now (page crossfades, popups).
static uint32_t *g_page;  // the frame shown before a page change
static int g_page_w, g_page_h;
static bool g_page_ok;
static uint32_t *g_layer;  // what was under a fading popup
static size_t g_layer_cap;
static int g_lx0, g_ly0, g_lx1, g_ly1;
static struct {
    const uint32_t *buf;  // NULL: mix towards black
    int stride, x0, y0, x1, y1, a;
    bool save;
} g_mix;

static inline uint32_t blend(uint32_t dst, uint32_t src, int a);
static void mixRows(int y0, int y1)
{
    int n = g_mix.x1 - g_mix.x0;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = g_canvas + (size_t)y * g_w + g_mix.x0;
        uint32_t *buf = g_mix.buf ? (uint32_t *)g_mix.buf + (size_t)(y - g_mix.y0) * g_mix.stride : NULL;
        if (g_mix.save) memcpy(buf, row, (size_t)n * 4);
        else if (buf)
            for (int x = 0; x < n; x++) row[x] = blend(row[x], buf[x], g_mix.a);
        else
            for (int x = 0; x < n; x++) row[x] = blend(row[x], 0xff000000u, g_mix.a);
    }
}
static void mixPart(int part, int parts)
{
    int n = g_mix.y1 - g_mix.y0;
    mixRows(g_mix.y0 + n * part / parts, g_mix.y0 + n * (part + 1) / parts);
}
static void mixRun(void)
{
    if ((size_t)(g_mix.x1 - g_mix.x0) * (g_mix.y1 - g_mix.y0) >= 150000) runParts(mixPart);
    else mixRows(g_mix.y0, g_mix.y1);
}

void gfxPageCapture(void)
{
    if (!g_page || g_page_w != g_w || g_page_h != g_h) {
        free(g_page);
        g_page = malloc((size_t)g_w * g_h * 4);
        g_page_w = g_w;
        g_page_h = g_h;
    }
    g_page_ok = g_page != NULL;
    if (!g_page_ok) return;
    g_mix = (typeof(g_mix)){g_page, g_w, 0, 0, g_w, g_h, 0, true};
    mixRun();
}

void gfxPageBlend(int old)
{
    if (old <= 0) return;
    bool same = g_page_ok && g_page_w == g_w && g_page_h == g_h;
    g_mix = (typeof(g_mix)){same ? g_page : NULL, g_w, 0, 0, g_w, g_h, old > 255 ? 255 : old, false};
    mixRun();
}

void gfxLayerBegin(int x, int y, int w, int h)
{
    g_lx0 = P(x), g_ly0 = P(y), g_lx1 = P(x + w), g_ly1 = P(y + h);
    if (g_lx0 < 0) g_lx0 = 0;
    if (g_ly0 < 0) g_ly0 = 0;
    if (g_lx1 > g_w) g_lx1 = g_w;
    if (g_ly1 > g_h) g_ly1 = g_h;
    if (g_lx1 <= g_lx0 || g_ly1 <= g_ly0) return;
    size_t need = (size_t)(g_lx1 - g_lx0) * (g_ly1 - g_ly0) * 4;
    if (need > g_layer_cap) {
        free(g_layer);
        g_layer = malloc(need);
        g_layer_cap = g_layer ? need : 0;
    }
    if (!g_layer) {
        g_lx1 = g_lx0;
        return;
    }
    g_mix = (typeof(g_mix)){g_layer, g_lx1 - g_lx0, g_lx0, g_ly0, g_lx1, g_ly1, 0, true};
    mixRun();
}

void gfxLayerEnd(int alpha)
{
    if (g_lx1 <= g_lx0 || g_ly1 <= g_ly0 || alpha >= 255) return;
    g_mix = (typeof(g_mix)){g_layer, g_lx1 - g_lx0, g_lx0, g_ly0, g_lx1, g_ly1, 255 - (alpha < 0 ? 0 : alpha), false};
    mixRun();
}

// ---------------------------------------------------------------- smooth scaling
// Bilinear scaling of a small picture to a screen rectangle, split between the helpers.
static struct {
    const uint32_t *src;
    int iw, ih, x0, y0, dw, dh;
} g_sm;
static int g_sm_xi[3840];
static uint16_t g_sm_xf[3840];

static inline uint32_t lerpPx(uint32_t a, uint32_t b, uint32_t f)  // f 0..256
{
    uint32_t rb = (((a & 0x00ff00ffu) * (256 - f) + (b & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
    uint32_t g = (((a & 0x0000ff00u) * (256 - f) + (b & 0x0000ff00u) * f) >> 8) & 0x0000ff00u;
    return rb | g;
}

static void smoothPart(int part, int parts)
{
    int j0 = g_sm.dh * part / parts, j1 = g_sm.dh * (part + 1) / parts;
    for (int j = j0; j < j1; j++) {
        int yy = g_sm.y0 + j;
        if (yy < 0 || yy >= g_h) continue;
        int fy = (int)(((2LL * j + 1) * g_sm.ih * 128) / g_sm.dh) - 128;  // source y in 1/256 px
        if (fy < 0) fy = 0;
        int sy = fy >> 8;
        uint32_t wy = fy & 255;
        if (sy >= g_sm.ih - 1) sy = g_sm.ih - 1, wy = 0;
        const uint32_t *r0 = g_sm.src + (size_t)sy * g_sm.iw, *r1 = sy + 1 < g_sm.ih ? r0 + g_sm.iw : r0;
        uint32_t *row = g_canvas + (size_t)yy * g_w;
        for (int i = 0; i < g_sm.dw; i++) {
            int xx = g_sm.x0 + i;
            if ((unsigned)xx >= (unsigned)g_w) continue;
            int sx = g_sm_xi[i];
            uint32_t wx = g_sm_xf[i];
            int sx1 = sx + 1 < g_sm.iw ? sx + 1 : sx;
            uint32_t top = lerpPx(r0[sx], r0[sx1], wx), bot = lerpPx(r1[sx], r1[sx1], wx);
            row[xx] = 0xff000000u | lerpPx(top, bot, wy);
        }
    }
}

void gfxImageSmooth(int x, int y, int w, int h, const uint32_t *px, int iw, int ih)
{
    if (!px || iw <= 0 || ih <= 0) return;
    int x0 = P(x), y0 = P(y), dw = P(x + w) - x0, dh = P(y + h) - y0;
    if (dw <= 0 || dh <= 0 || dw > 3840) return;
    for (int i = 0; i < dw; i++) {
        int fx = (int)(((2LL * i + 1) * iw * 128) / dw) - 128;
        if (fx < 0) fx = 0;
        g_sm_xi[i] = fx >> 8;
        g_sm_xf[i] = (uint16_t)(fx & 255);
        if (g_sm_xi[i] >= iw - 1) g_sm_xi[i] = iw - 1, g_sm_xf[i] = 0;
    }
    g_sm.src = px;
    g_sm.iw = iw;
    g_sm.ih = ih;
    g_sm.x0 = x0;
    g_sm.y0 = y0;
    g_sm.dw = dw;
    g_sm.dh = dh;
    runParts(smoothPart);
}

// Opens the framebuffer at w x h with a canvas to draw into; false (and nothing open) if it can't.
static bool fbOpen(int w, int h)
{
    // Three images, so a frame that runs a little over 16.7 ms costs one late frame
    // instead of halving the frame rate while the display holds the other two.
    Result rc = framebufferCreate(&g_fb, nwindowGetDefault(), w, h, PIXEL_FORMAT_RGBA_8888, 3);
    if (R_FAILED(rc)) {
        LOG("gfx: triple buffering refused (0x%x); using two images", rc);
        rc = framebufferCreate(&g_fb, nwindowGetDefault(), w, h, PIXEL_FORMAT_RGBA_8888, 2);
    }
    if (R_SUCCEEDED(rc)) {
        rc = framebufferMakeLinear(&g_fb);
        if (R_FAILED(rc)) framebufferClose(&g_fb);
    }
    if (R_FAILED(rc)) {
        LOG("gfx: %dx%d framebuffer failed: 0x%x", w, h, rc);
        return false;
    }
    u32 stride = 0;
    uint32_t *px = framebufferBegin(&g_fb, &stride);
    if (px && stride == (u32)w * 4) {
        g_canvas = px;
        g_direct = true;
    } else {
        if (px) framebufferEnd(&g_fb);
        g_direct = false;
        g_canvas = calloc((size_t)w * h, 4);
        if (!g_canvas) {
            LOG("gfx: no memory for a %dx%d canvas", w, h);
            framebufferClose(&g_fb);
            return false;
        }
    }
    g_fb_ok = true;
    g_w = w;
    g_h = h;
    g_s = (float)w / SCREEN_W;
    g_t_last = 0;
    g_t_sum = g_t_present = g_t_wait = 0;
    g_t_frames = 0;
    g_fast = fastCheck(w, h);
    LOG("gfx: drawing at %dx%d (x%.2f)%s%s", w, h, g_s, g_direct ? " straight into the framebuffer" : "",
        g_fast ? ", fast present" : "");
    return true;
}

static void fbClose(void)
{
    if (!g_fb_ok) return;
    if (g_direct) framebufferEnd(&g_fb);  // the frame begun after the last present
    else free(g_canvas);
    framebufferClose(&g_fb);
    g_canvas = NULL;
    g_fb_ok = false;
    g_direct = false;
}

// Opens the biggest size from w x h down that works: 4K, then 1080p, then 720p.
static bool fbOpenUpTo(int w)
{
    static const int sizes[][2] = {{3840, 2160}, {1920, 1080}, {1280, 720}};
    for (int i = 0; i < 3; i++)
        if (sizes[i][0] <= w && fbOpen(sizes[i][0], sizes[i][1])) return true;
    return false;
}

bool gfxInit(void)
{
    const char *files[2] = {"romfs:/font_regular.ttf", "romfs:/font_bold.ttf"};
    for (int i = 0; i < 2; i++) {
        g_fonts[i].data = readAll(files[i]);
        g_fonts[i].ok = g_fonts[i].data &&
                        stbtt_InitFont(&g_fonts[i].info, g_fonts[i].data,
                                       stbtt_GetFontOffsetForIndex(g_fonts[i].data, 0));
        if (!g_fonts[i].ok) LOG("gfx: font %s did not load", files[i]);
    }
    helpersStart();
    if (fbOpenUpTo(3840)) {
        g_full_w = g_w;
        g_full_h = g_h;
    } else {  // no screen at all: keep a 720p canvas for the harness
        g_w = SCREEN_W;
        g_h = SCREEN_H;
        g_s = 1.f;
        g_canvas = calloc((size_t)g_w * g_h, 4);
    }
    return g_fb_ok && g_canvas;
}

void gfxSetLowRes(bool low)
{
    if (!g_fb_ok || low == g_low) return;
    g_low = low;
    int want = low ? 1920 : g_full_w;
    if (want == g_w || (low && want > g_w)) return;
    fbClose();
    if (!fbOpenUpTo(want) && !fbOpenUpTo(1280)) {  // no screen left: keep drawing somewhere
        g_w = SCREEN_W;
        g_h = SCREEN_H;
        g_s = 1.f;
        g_canvas = calloc((size_t)g_w * g_h, 4);
    }
    memset(g_canvas, 0, (size_t)g_w * g_h * 4);
}

void gfxExit(void)
{
    helpersStop();
    gfxSnapshotDrop();
    free(g_page);
    free(g_layer);
    if (g_fb_ok) fbClose();
    else free(g_canvas);
    for (int i = 0; i < GLYPH_SLOTS; i++) free(g_glyphs[i].bitmap);
    for (int i = 0; i < 2; i++) free(g_fonts[i].data);
}

void gfxBeginFrame(void) {}

void gfxEndFrame(void)
{
    u64 t0 = armGetSystemTick(), t1 = t0;
    if (g_fb_ok && g_direct) {
        if (g_fast) presentFast();
        else framebufferEnd(&g_fb);
        harnessFrame(g_canvas, g_w, g_h, g_w);  // the shadow buffer still holds this frame
        t1 = armGetSystemTick();
        u32 stride = 0;
        uint32_t *px = framebufferBegin(&g_fb, &stride);  // waits for the display to free an image
        if (px && px != g_canvas) {
            LOG("gfx: the framebuffer moved; drawing into the new one");
            g_canvas = px;
        }
    } else if (g_fb_ok) {
        u32 stride = 0;
        uint32_t *px = framebufferBegin(&g_fb, &stride);
        if (px) {
            stride /= 4;
            if (stride == (u32)g_w) memcpy(px, g_canvas, (size_t)g_w * g_h * 4);
            else
                for (int y = 0; y < g_h; y++) memcpy(px + (size_t)y * stride, g_canvas + (size_t)y * g_w, (size_t)g_w * 4);
            framebufferEnd(&g_fb);
        }
        harnessFrame(g_canvas, g_w, g_h, g_w);
        t1 = armGetSystemTick();
    } else {
        svcSleepThread(16000000ull);  // no screen: don't spin
        harnessFrame(g_canvas, g_w, g_h, g_w);
        t1 = armGetSystemTick();
    }
    u64 t2 = armGetSystemTick();
    if (g_t_last) {
        g_t_sum += t2 - g_t_last;
        g_t_present += t1 - t0;
        g_t_wait += t2 - t1;
        if (++g_t_frames == 300) {
            float ms = armTicksToNs(g_t_sum) / 1e6f / g_t_frames;
            LOG("gfx: %dx%d, %.1f ms a frame (%.0f fps): drawing %.1f, to screen %.1f, waiting %.1f", g_w, g_h, ms,
                1000.f / ms, ms - armTicksToNs(g_t_present + g_t_wait) / 1e6f / g_t_frames,
                armTicksToNs(g_t_present) / 1e6f / g_t_frames, armTicksToNs(g_t_wait) / 1e6f / g_t_frames);
            if (g_snap_hits || g_snap_saves) LOG("gfx: snapshot reused %d, saved %d", g_snap_hits, g_snap_saves);
            g_snap_hits = g_snap_saves = 0;
            g_t_sum = g_t_present = g_t_wait = 0;
            g_t_frames = 0;
        }
    }
    g_t_last = t2;
}

static void fillReal(int x0, int y0, int x1, int y1, uint32_t color, int alpha);

void gfxClear(uint32_t color) { fillReal(0, 0, g_w, g_h, color, 255); }

static inline uint32_t blend(uint32_t dst, uint32_t src, int a)
{
    if (a >= 255) return src;
    if (a <= 0) return dst;
    uint32_t rb = ((src & 0x00ff00ff) * a + (dst & 0x00ff00ff) * (255 - a)) >> 8;
    uint32_t g = ((src & 0x0000ff00) * a + (dst & 0x0000ff00) * (255 - a)) >> 8;
    return 0xff000000u | (rb & 0x00ff00ff) | (g & 0x0000ff00);
}

static struct {
    int x0, y0, x1, y1, alpha;
    uint32_t color;
} g_fill;

static void fillRows(int x0, int y0, int x1, int y1, uint32_t color, int alpha);
static void fillPart(int part, int parts)
{
    int n = g_fill.y1 - g_fill.y0;
    fillRows(g_fill.x0, g_fill.y0 + n * part / parts, g_fill.x1, g_fill.y0 + n * (part + 1) / parts, g_fill.color,
             g_fill.alpha);
}

// Real-pixel span [x0, x1) x [y0, y1), clipped. Big areas are split between the helper threads.
static void fillReal(int x0, int y0, int x1, int y1, uint32_t color, int alpha)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_w) x1 = g_w;
    if (y1 > g_h) y1 = g_h;
    if (x1 <= x0 || y1 <= y0) return;
    if ((x1 - x0) * (y1 - y0) >= 150000 && y1 - y0 >= 8) {
        g_fill.x0 = x0, g_fill.y0 = y0, g_fill.x1 = x1, g_fill.y1 = y1, g_fill.color = color, g_fill.alpha = alpha;
        runParts(fillPart);
        return;
    }
    fillRows(x0, y0, x1, y1, color, alpha);
}

static void fillRows(int x0, int y0, int x1, int y1, uint32_t color, int alpha)
{
    for (int y = y0; y < y1; y++) {
        uint32_t *row = g_canvas + (size_t)y * g_w;
        if (alpha >= 255)
            for (int x = x0; x < x1; x++) row[x] = color;
        else
            for (int x = x0; x < x1; x++) row[x] = blend(row[x], color, alpha);
    }
}

void gfxRect(int x, int y, int w, int h, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    fillReal(P(x), P(y), P(x + w), P(y + h), color, 255);
}

void gfxRectF(float x, float y, float w, float h, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    fillReal(P(x), P(y), P(x + w), P(y + h), color, 255);
}

void gfxRectAlpha(int x, int y, int w, int h, uint32_t color, int alpha)
{
    if (w <= 0 || h <= 0) return;
    fillReal(P(x), P(y), P(x + w), P(y + h), color, alpha);
}

// Rounded rectangle in real pixels; corners are anti-aliased.
static void roundReal(int x0, int y0, int x1, int y1, float r, uint32_t color)
{
    int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) return;
    if (r * 2 > h) r = h / 2.f;
    if (r * 2 > w) r = w / 2.f;
    int ri = (int)ceilf(r);
    for (int j = 0; j < h; j++) {
        int y = y0 + j;
        if (y < 0 || y >= g_h) continue;
        float cy = j + 0.5f;  // pixel centre, from the top
        float dy = cy < r ? r - cy : (cy > h - r ? cy - (h - r) : 0);
        if (dy <= 0) {
            fillReal(x0, y, x1, y + 1, color, 255);
            continue;
        }
        // Horizontal distance from the corner circle's centre to its edge on this row.
        float half = r * r - dy * dy;
        float ex = half > 0 ? sqrtf(half) : 0;  // edge, measured inward from r
        float inner = r - ex;                   // where full coverage starts
        int full0 = (int)ceilf(inner);
        fillReal(x0 + full0, y, x1 - full0, y + 1, color, 255);
        // Partial pixels at both ends of the row.
        uint32_t *row = g_canvas + (size_t)y * g_w;
        for (int k = 0; k < full0 && k < ri; k++) {
            float cov = (float)(k + 1) - inner;  // covered part of this pixel
            if (cov <= 0) continue;
            if (cov > 1) cov = 1;
            int a = (int)(cov * 255);
            int xl = x0 + k, xr = x1 - 1 - k;
            if (xl >= 0 && xl < g_w) row[xl] = blend(row[xl], color, a);
            if (xr >= 0 && xr < g_w && xr != xl) row[xr] = blend(row[xr], color, a);
        }
    }
}

void gfxRoundRect(int x, int y, int w, int h, int r, uint32_t color)
{
    roundReal(P(x), P(y), P(x + w), P(y + h), r * g_s, color);
}

// ---------------------------------------------------------------- text

static uint32_t utf8Next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    if (c >= 0xf0 && p[0] && p[1] && p[2]) {
        c = ((c & 7) << 18) | ((p[0] & 63u) << 12) | ((p[1] & 63u) << 6) | (p[2] & 63u);
        p += 3;
    } else if (c >= 0xe0 && p[0] && p[1]) {
        c = ((c & 15) << 12) | ((p[0] & 63u) << 6) | (p[1] & 63u);
        p += 2;
    } else if (c >= 0xc0 && p[0]) {
        c = ((c & 31) << 6) | (p[0] & 63u);
        p += 1;
    }
    *s = (const char *)p;
    return c;
}

static Glyph *glyph(int font, int px, uint32_t cp)
{
    if (!g_fonts[font].ok) return NULL;
    uint32_t h = (cp * 2654435761u) ^ ((uint32_t)px << 20) ^ ((uint32_t)font << 30);
    for (int probe = 0; probe < 16; probe++) {
        Glyph *g = &g_glyphs[(h + probe) % GLYPH_SLOTS];
        if (g->used && g->key_cp == cp && g->key_px == px && g->key_font == font) return g;
        if (!g->used) {
            stbtt_fontinfo *fi = &g_fonts[font].info;
            float scale = stbtt_ScaleForPixelHeight(fi, (float)px);
            int index = stbtt_FindGlyphIndex(fi, (int)cp);
            if (!index && cp > 127) index = stbtt_FindGlyphIndex(fi, '?');
            int adv, lsb, w = 0, hh = 0, xo = 0, yo = 0;
            stbtt_GetGlyphHMetrics(fi, index, &adv, &lsb);
            g->bitmap = stbtt_GetGlyphBitmap(fi, scale, scale, index, &w, &hh, &xo, &yo);
            g->w = (int16_t)w;
            g->h = (int16_t)hh;
            g->xoff = (int16_t)xo;
            g->yoff = (int16_t)yo;
            g->advance = (int16_t)(adv * scale + 0.5f);
            g->key_cp = cp;
            g->key_px = (uint16_t)px;
            g->key_font = (uint8_t)font;
            g->used = 1;
            return g;
        }
    }
    // Cache full around here: evict the first probe slot.
    Glyph *g = &g_glyphs[h % GLYPH_SLOTS];
    free(g->bitmap);
    memset(g, 0, sizeof *g);
    return glyph(font, px, cp);
}

// Both in real pixels, for a real pixel size.
static int ascentReal(int font, int rpx)
{
    if (!g_fonts[font].ok) return rpx;
    int asc, desc, gap;
    stbtt_GetFontVMetrics(&g_fonts[font].info, &asc, &desc, &gap);
    return (int)(asc * stbtt_ScaleForPixelHeight(&g_fonts[font].info, (float)rpx) + 0.5f);
}

static float capReal(int font, int rpx)
{
    if (!g_fonts[font].ok) return rpx * 0.7f;
    int x0, y0, x1, y1;
    if (!stbtt_GetCodepointBox(&g_fonts[font].info, 'H', &x0, &y0, &x1, &y1)) return rpx * 0.7f;
    return y1 * stbtt_ScaleForPixelHeight(&g_fonts[font].info, (float)rpx);
}

static int widthReal(int rpx, int font, const char *s, const char *stop)
{
    int w = 0;
    while (s && *s && (!stop || s < stop)) {
        Glyph *g = glyph(font, rpx, utf8Next(&s));
        if (g) w += g->advance;
    }
    return w;
}

int gfxTextWidth(int px, int font, const char *s)
{
    return (int)lroundf(widthReal(PX(px), font, s, NULL) / g_s);
}

// Draws from real x along real baseline; returns the real width.
static int drawRunReal(int x, int base, int rpx, int font, uint32_t color, const char *s, const char *stop)
{
    int x0 = x;
    while (s && *s && (!stop || s < stop)) {
        Glyph *g = glyph(font, rpx, utf8Next(&s));
        if (!g) continue;
        for (int j = 0; j < g->h; j++) {
            int yy = base + g->yoff + j;
            if (yy < 0 || yy >= g_h) continue;
            const unsigned char *src = g->bitmap + (size_t)j * g->w;
            uint32_t *row = g_canvas + (size_t)yy * g_w;
            for (int i = 0; i < g->w; i++) {
                int xx = x + g->xoff + i;
                if (xx < 0 || xx >= g_w || !src[i]) continue;
                row[xx] = blend(row[xx], color, src[i]);
            }
        }
        x += g->advance;
    }
    return x - x0;
}

// Draws s cut with "..." to fit max_real (0: no limit); returns the real width.
static int drawFitReal(int x, int base, int rpx, int font, uint32_t color, const char *s, int max_real)
{
    if (!s) return 0;
    if (max_real <= 0 || widthReal(rpx, font, s, NULL) <= max_real) return drawRunReal(x, base, rpx, font, color, s, NULL);
    int ell = widthReal(rpx, font, "...", NULL);
    int w = 0;
    const char *p = s, *cut = s;
    while (*p) {
        const char *before = p;
        Glyph *g = glyph(font, rpx, utf8Next(&p));
        int adv = g ? g->advance : 0;
        if (w + adv + ell > max_real) {
            cut = before;
            break;
        }
        w += adv;
        cut = p;
    }
    int drawn = drawRunReal(x, base, rpx, font, color, s, cut);
    return drawn + drawRunReal(x + drawn, base, rpx, font, color, "...", NULL);
}

int gfxText(int x, int y, int px, int font, uint32_t color, const char *s)
{
    int rpx = PX(px);
    return (int)lroundf(drawRunReal(P(x), P(y) + ascentReal(font, rpx), rpx, font, color, s, NULL) / g_s);
}

int gfxTextFit(int x, int y, int px, int font, uint32_t color, const char *s, int max_w)
{
    int rpx = PX(px);
    return (int)lroundf(drawFitReal(P(x), P(y) + ascentReal(font, rpx), rpx, font, color, s, P(max_w)) / g_s);
}

int gfxTextV(int x, int y, int h, int px, int font, uint32_t color, const char *s)
{
    int rpx = PX(px);
    int base = (int)lroundf((y + h / 2.f) * g_s + capReal(font, rpx) / 2.f);
    return (int)lroundf(drawRunReal(P(x), base, rpx, font, color, s, NULL) / g_s);
}

int gfxTextC(int x, int y, int w, int h, int px, int font, uint32_t color, const char *s)
{
    int rpx = PX(px);
    int tw = widthReal(rpx, font, s, NULL);
    int base = (int)lroundf((y + h / 2.f) * g_s + capReal(font, rpx) / 2.f);
    int rx = (int)lroundf((x + w / 2.f) * g_s - tw / 2.f);
    return (int)lroundf(drawRunReal(rx, base, rpx, font, color, s, NULL) / g_s);
}

// Scaled image drawing: source columns are worked out once per image, rows are split
// between the helper threads, and a picture already at the right size is copied straight.
static struct {
    const uint8_t *rgba;
    int iw, ih, x0, y0, dw, dh;
    bool avg;
} g_img;
static int g_img_sx[3840];

static void imagePart(int part, int parts)
{
    const int iw = g_img.iw, ih = g_img.ih, dw = g_img.dw, dh = g_img.dh;
    int j0 = dh * part / parts, j1 = dh * (part + 1) / parts;
    int i0 = g_img.x0 < 0 ? -g_img.x0 : 0, i1 = g_img.x0 + dw > g_w ? g_w - g_img.x0 : dw;
    for (int j = j0; j < j1; j++) {
        int yy = g_img.y0 + j;
        if (yy < 0 || yy >= g_h) continue;
        int sy = (j * ih + ih / 2) / dh;
        if (sy >= ih) sy = ih - 1;
        const uint32_t *srow = (const uint32_t *)(g_img.rgba + (size_t)sy * iw * 4);
        uint32_t *row = g_canvas + (size_t)yy * g_w + g_img.x0;
        if (iw == dw) {
            for (int i = i0; i < i1; i++) row[i] = srow[i] | 0xff000000u;
        } else if (g_img.avg) {
            const uint32_t *srow2 = sy + 1 < ih ? srow + iw : srow;
            for (int i = i0; i < i1; i++) {
                int sx = g_img_sx[i], sx2 = sx + 1 < iw ? sx + 1 : sx;
                uint32_t a = srow[sx], b = srow[sx2], c = srow2[sx], d = srow2[sx2];
                uint32_t rb = ((a & 0x00ff00ffu) + (b & 0x00ff00ffu) + (c & 0x00ff00ffu) + (d & 0x00ff00ffu) + 0x00020002u) >> 2;
                uint32_t g = ((a & 0x0000ff00u) + (b & 0x0000ff00u) + (c & 0x0000ff00u) + (d & 0x0000ff00u) + 0x00000200u) >> 2;
                row[i] = 0xff000000u | (rb & 0x00ff00ffu) | (g & 0x0000ff00u);
            }
        } else {
            for (int i = i0; i < i1; i++) row[i] = srow[g_img_sx[i]] | 0xff000000u;
        }
    }
}

void gfxImage(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih)
{
    if (!rgba || iw <= 0 || ih <= 0) return;
    int x0 = P(x), y0 = P(y), x1 = P(x + w), y1 = P(y + h);
    int dw = x1 - x0, dh = y1 - y0;
    if (dw <= 0 || dh <= 0 || dw > 3840) return;
    for (int i = 0; i < dw; i++) {
        int sx = (i * iw + iw / 2) / dw;
        g_img_sx[i] = sx < iw ? sx : iw - 1;
    }
    g_img.rgba = rgba, g_img.iw = iw, g_img.ih = ih, g_img.x0 = x0, g_img.y0 = y0, g_img.dw = dw, g_img.dh = dh;
    g_img.avg = iw >= 2 * dw && ih >= 2 * dh;  // shrinking by 2 or more: average 2x2 so covers don't sparkle
    if (dw * dh >= 60000) runParts(imagePart);
    else imagePart(0, 1);
}

// Scanline fill in real pixels: a pixel is filled when its centre is inside.
static void triReal(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t color)
{
    if (y1 < y0) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    if (y2 < y0) { float t = x0; x0 = x2; x2 = t; t = y0; y0 = y2; y2 = t; }
    if (y2 < y1) { float t = x1; x1 = x2; x2 = t; t = y1; y1 = y2; y2 = t; }
    if (y2 <= y0) return;
    int ya = (int)ceilf(y0 - 0.5f), yb = (int)ceilf(y2 - 0.5f);
    for (int y = ya; y < yb; y++) {
        float yc = y + 0.5f;
        float xa = x0 + (x2 - x0) * (yc - y0) / (y2 - y0), xb;
        if (yc < y1) xb = y1 > y0 ? x0 + (x1 - x0) * (yc - y0) / (y1 - y0) : x1;
        else xb = y2 > y1 ? x1 + (x2 - x1) * (yc - y1) / (y2 - y1) : x1;
        if (xa > xb) { float t = xa; xa = xb; xb = t; }
        fillReal((int)ceilf(xa - 0.5f), y, (int)ceilf(xb - 0.5f), y + 1, color, 255);
    }
}

void gfxTri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color)
{
    triReal(x0 * g_s, y0 * g_s, x1 * g_s, y1 * g_s, x2 * g_s, y2 * g_s, color);
}

void gfxTriF(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t color)
{
    triReal(x0 * g_s, y0 * g_s, x1 * g_s, y1 * g_s, x2 * g_s, y2 * g_s, color);
}

void gfxLine(float x0, float y0, float x1, float y1, float thick, uint32_t color)
{
    // Filled as a quad: the segment widened by half the thickness on each side, plus end caps.
    float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
    if (len < 0.001f) return;
    float nx = -dy / len * thick / 2, ny = dx / len * thick / 2;
    gfxTriF(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, color);
    gfxTriF(x0 + nx, y0 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny, color);
    float r = thick / 2;
    roundReal(P(x0 - r), P(y0 - r), P(x0 + r), P(y0 + r), r * g_s, color);
    roundReal(P(x1 - r), P(y1 - r), P(x1 + r), P(y1 + r), r * g_s, color);
}

void gfxCircle(int cx, int cy, int r, uint32_t color)
{
    gfxRoundRect(cx - r, cy - r, 2 * r, 2 * r, r, color);
}

static struct {
    int x0, y0, x1, rows;
    uint32_t top, bottom;
} g_grad;

static void gradientPart(int part, int parts)
{
    int rows = g_grad.rows;
    for (int j = rows * part / parts; j < rows * (part + 1) / parts; j++) {
        int a = rows > 1 ? j * 255 / (rows - 1) : 0;
        int y = g_grad.y0 + j;
        if (y >= 0 && y < g_h) fillRows(g_grad.x0, y, g_grad.x1, y + 1, blend(g_grad.top, g_grad.bottom, a), 255);
    }
}

void gfxGradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom)
{
    int x0 = P(x), y0 = P(y), x1 = P(x + w), y1 = P(y + h);
    if (x0 < 0) x0 = 0;
    if (x1 > g_w) x1 = g_w;
    if (x1 <= x0 || y1 <= y0) return;
    g_grad.x0 = x0, g_grad.y0 = y0, g_grad.x1 = x1, g_grad.rows = y1 - y0, g_grad.top = top, g_grad.bottom = bottom;
    if ((x1 - x0) * (y1 - y0) >= 150000) runParts(gradientPart);
    else gradientPart(0, 1);
}

// Keeps the brighter of each channel, so light drawn over trails never piles up to white.
static inline void addPixel(int x, int y, uint32_t c)
{
    if ((unsigned)x >= (unsigned)g_w || (unsigned)y >= (unsigned)g_h) return;
    uint32_t *p = g_canvas + (size_t)y * g_w + x;
    uint32_t d = *p;
    uint32_t r = d & 0xff, g = d & 0xff00, b = d & 0xff0000;
    if ((c & 0xff) > r) r = c & 0xff;
    if ((c & 0xff00) > g) g = c & 0xff00;
    if ((c & 0xff0000) > b) b = c & 0xff0000;
    *p = 0xff000000u | r | g | b;
}

void gfxLineLight(float x0, float y0, float x1, float y1, int thick, uint32_t color)
{
    x0 *= g_s;
    y0 *= g_s;
    x1 *= g_s;
    y1 *= g_s;
    thick = PX(thick);
    float dx = x1 - x0, dy = y1 - y0;
    float len = fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy);
    int steps = (int)len + 1;
    float sx = dx / steps, sy = dy / steps;
    int h = thick / 2;
    // Stamps overlap along the line, so step by the thickness to keep the colour even.
    int stride = thick > 1 ? thick - 1 : 1;
    float x = x0, y = y0;
    for (int i = 0; i <= steps; i += stride) {
        int ix = (int)(x + 0.5f) - h, iy = (int)(y + 0.5f) - h;
        for (int j = 0; j < thick; j++)
            for (int k = 0; k < thick; k++) addPixel(ix + k, iy + j, color);
        x += sx * stride;
        y += sy * stride;
    }
}

void gfxDotLight(int cx, int cy, int r, uint32_t color)
{
    int x = P(cx), y = P(cy);
    float rr = r * g_s;
    int ri = (int)ceilf(rr);
    for (int j = -ri; j <= ri; j++)
        for (int i = -ri; i <= ri; i++)
            if (i * i + j * j <= rr * rr) addPixel(x + i, y + j, color);
}

void gfxFade(int keep)  // keep: 0..256 of each channel stays
{
    size_t n = (size_t)g_w * g_h;
    for (size_t i = 0; i < n; i++) {
        uint32_t p = g_canvas[i];
        uint32_t rb = ((p & 0x00ff00ffu) * (uint32_t)keep >> 8) & 0x00ff00ffu;
        uint32_t g = ((p & 0x0000ff00u) * (uint32_t)keep >> 8) & 0x0000ff00u;
        g_canvas[i] = 0xff000000u | rb | g;
    }
}
