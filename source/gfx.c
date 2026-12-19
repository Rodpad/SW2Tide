#include "gfx.h"
#include "gfx_px.h"

#include <switch.h>
#include <arm_neon.h>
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
// A typeface chosen in Settings (gfxSetFont), drawn in place of the built-in one. It is scaled so
// its capitals are as tall as the built-in font's, and sits on the same baseline, so no layout
// changes; a character it lacks comes from the built-in font.
static Font g_alt[2];
static float g_alt_per_px[2];  // its scale for one pixel of text size
static bool g_alt_on;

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
static int g_t_frames, g_t_late;  // (late: frames that missed 60 fps)

// ---------------------------------------------------------------- profiling (make DEFINES=-DGFX_PROF)
// Exclusive time spent in each kind of drawing, averaged over a second, with the slowest frame,
// kept apart for frames that had a load-in animation in them.
#ifdef GFX_PROF
enum { PF_OTHER, PF_FILL, PF_ROUND, PF_AA, PF_TEXT, PF_IMAGE, PF_ANIM, PF_FADE, PF_PAGE, PF_N };
static const char *const PF_NAMES[PF_N] = {"other", "fill", "round", "aa", "text", "image", "anim", "fade", "page"};
static u64 g_pr[PF_N], g_pr_at;
static int g_pr_cur, g_pr_anims, g_pr_jobs, g_pr_k[5];
static inline int pfEnter(int id)
{
    u64 t = armGetSystemTick();
    g_pr[g_pr_cur] += t - g_pr_at, g_pr_at = t;
    int old = g_pr_cur;
    g_pr_cur = id;
    return old;
}
static inline void pfLeave(int *old) { pfEnter(*old); }
#define PROF(id) __attribute__((cleanup(pfLeave), unused)) int pf_old = pfEnter(id)
static void pfFrame(u64 frame_ticks)
{
    static struct { u64 sum[PF_N], max[PF_N], total, worst; int n, anims; } w[2];
    static u64 since;
    pfEnter(PF_OTHER);
    int k = g_pr_anims > 0;
    u64 tot = 0;
    for (int i = 0; i < PF_N; i++) w[k].sum[i] += g_pr[i], tot += g_pr[i];
    w[k].total += frame_ticks, w[k].n++, w[k].anims += g_pr_anims;
    if (tot > w[k].worst) {
        w[k].worst = tot;
        memcpy(w[k].max, g_pr, sizeof g_pr);
    }
    memset(g_pr, 0, sizeof g_pr);
    g_pr_anims = 0;
    u64 now = armGetSystemTick();
    if (!since) since = now;
    if (armTicksToNs(now - since) > 1000000000ull) {
        since = now;
        for (int j = 0; j < 2; j++) {
            if (!w[j].n) continue;
            char b[400];
            int o = 0;
            for (int i = 0; i < PF_N; i++)
                o += snprintf(b + o, sizeof b - o, " %s %.2f/%.2f", PF_NAMES[i], armTicksToNs(w[j].sum[i]) / 1e6 / w[j].n,
                              armTicksToNs(w[j].max[i]) / 1e6);
            LOG("prof %s: %d frames %.1f ms, worst draw %.1f, %d jobs, %.1f anims:%s", j ? "ANIM" : "still", w[j].n,
                armTicksToNs(w[j].total) / 1e6 / w[j].n, armTicksToNs(w[j].worst) / 1e6, g_pr_jobs / (w[0].n + w[1].n), (double)w[j].anims / w[j].n, b);
        }
        LOG("prof kept %d, taken %d, in place %d, other %d, covers over %d", g_pr_k[0], g_pr_k[1], g_pr_k[2], g_pr_k[3], g_pr_k[4]);
        memset(g_pr_k, 0, sizeof g_pr_k);
        memset(w, 0, sizeof w);
        g_pr_jobs = 0;
    }
    g_pr_at = armGetSystemTick();
}
#define PROF_N(i) g_pr_k[i]++
#else
#define PROF(id) (void)0
#define PROF_N(i) (void)0
#endif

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

// Helper threads on cores 1 to 4 (the system allows six; 2 helpers left 4K pages at about 48 fps): big copies are split between them and the UI thread.
#ifndef GFX_HELPERS
#define GFX_HELPERS 4
#endif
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

#ifdef GFX_PROF
static void nothingPart(int part, int parts) { (void)part, (void)parts; }
#endif
static void runParts(PartFn fn);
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
    u64 cores = 0;
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
#ifdef GFX_PROF
    {
        u64 t = armGetSystemTick();
        for (int i = 0; i < 200; i++) runParts(nothingPart);
        LOG("gfx: an empty job on the helpers takes %.1f us", armTicksToNs(armGetSystemTick() - t) / 1e3 / 200);
    }
#endif
    LOG("gfx: %d helper thread(s) for copies (cores allowed 0x%lx)", g_wk_count, (unsigned long)cores);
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
#ifdef GFX_PROF
    g_pr_jobs++;
#endif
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
        else if (buf) pxBlendRow(row, buf, n, g_mix.a);
        else pxBlendColor(row, n, 0xff000000u, g_mix.a);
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
    PROF(PF_PAGE);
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
    PROF(PF_PAGE);
    if (old <= 0) return;
    bool same = g_page_ok && g_page_w == g_w && g_page_h == g_h;
    g_mix = (typeof(g_mix)){same ? g_page : NULL, g_w, 0, 0, g_w, g_h, old > 255 ? 255 : old, false};
    mixRun();
}

static void patchSaveReal(int X, int Y, int W, int H);
static bool g_patch_on;  // patches (below) are being kept
void gfxLayerBegin(int x, int y, int w, int h)
{
    g_lx0 = P(x), g_ly0 = P(y), g_lx1 = P(x + w), g_ly1 = P(y + h);
    if (g_lx0 < 0) g_lx0 = 0;
    if (g_ly0 < 0) g_ly0 = 0;
    if (g_lx1 > g_w) g_lx1 = g_w;
    if (g_ly1 > g_h) g_ly1 = g_h;
    if (g_lx1 <= g_lx0 || g_ly1 <= g_ly0) return;
    patchSaveReal(g_lx0, g_ly0, g_lx1 - g_lx0, g_ly1 - g_ly0);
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

// ---------------------------------------------------------------- load-in animations
static inline uint32_t lerpPx(uint32_t a, uint32_t b, uint32_t f);
typedef struct {
    int X, Y, W, H;          // the whole rectangle, real pixels
    int x0, y0, x1, y1;      // the part of it on the canvas
    uint32_t *under, *over;  // what was there, and the item as drawn
    size_t cap;
    bool flat;               // one colour was there (bg), so nothing needed keeping
    uint32_t bg;
    uint64_t key;            // what the caller calls this picture (0: nothing)
    struct AnimKept *kept;   // the picture kept from an earlier frame: nothing was drawn this time
} AnimLevel;
// Pictures of items that are zooming in, kept from the frame they were first drawn in, so the item
// isn't drawn again (then read back and scaled) every frame of its animation: at 4K a screenful of
// tiles coming in cost 4 to 5 ms a frame that way, and a frame has about 2 to spare.
typedef struct AnimKept {
    uint64_t key;
    int W, H, ox, oy, n, rows;  // the rectangle's size; the part of it kept (the part on the canvas)
    uint32_t *px;
    size_t cap;
    uint32_t used;  // frame last used
    uint32_t bg;         // the page's colour when it was kept
    int c0, c1;          // the columns that hold anything but the page's colour
    uint8_t has[2160];   // and whether each row does: the rest needn't be read or written
} AnimKept;
#define ANIM_KEPT 16
static AnimKept g_kept[ANIM_KEPT];
static uint32_t g_kept_frame;
static bool g_kept_any;
static bool keptIs(const AnimKept *k, const AnimLevel *l)
{
    return k->px && k->key == l->key && k->W == l->W && k->H == l->H && k->ox == l->x0 - l->X && k->oy == l->y0 - l->Y &&
           k->n == l->x1 - l->x0 && k->rows == l->y1 - l->y0;
}
// Once a frame: pictures not used for half a second are let go.
static void keptFrame(void)
{
    g_kept_frame++;
    if (!g_kept_any) return;
    g_kept_any = false;
    for (int i = 0; i < ANIM_KEPT; i++) {
        AnimKept *k = &g_kept[i];
        if (k->px && g_kept_frame - k->used > 30) {
            free(k->px);
            k->px = NULL, k->cap = 0, k->key = 0;
        }
        if (k->px) g_kept_any = true;
    }
}
static AnimLevel g_an[2];
static bool animKeep(AnimLevel *l);
static int g_an_depth;
static struct {
    AnimLevel *l;
    int style;
    float t, e, sx, sy, dx, dy;  // scale and shift of the item
    int a;                       // its opacity, 0..256
    int pass;                    // 0: keep what is under, 1: keep the item, 2: mix
    int block;
} g_ap;

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static void animRows(int ya, int yb)
{
    const AnimLevel *l = g_ap.l;
    const int n = l->x1 - l->x0;
    if (g_ap.pass < 2) {
        uint32_t *buf = g_ap.pass ? l->over : l->under;
        for (int y = ya; y < yb; y++)
            memcpy(buf + (size_t)(y - l->y0) * n, g_canvas + (size_t)y * g_w + l->x0, (size_t)n * 4);
        return;
    }
    const float cx = l->X + l->W / 2.f, cy = l->Y + l->H / 2.f;
    const float soft = l->W * 0.22f, R = sqrtf((float)l->W * l->W + (float)l->H * l->H) / 2, rsoft = R * 0.16f;
    const int strip = l->H / 6 > 0 ? l->H / 6 : 1;
    const int64_t step = (int64_t)(65536.f / g_ap.sx);
    for (int y = ya; y < yb; y++) {
        uint32_t *row = g_canvas + (size_t)y * g_w + l->x0;
        const uint32_t *un = l->under + (size_t)(y - l->y0) * n;
        int sy = (int)floorf((y + 0.5f - cy - g_ap.dy) / g_ap.sy + cy);
        if (g_ap.block > 1) sy = l->Y + (sy - l->Y) / g_ap.block * g_ap.block + g_ap.block / 2;
        if (g_ap.block > 1 && sy >= l->y1) sy = l->y1 - 1;
        int a = g_ap.a;
        if (g_ap.style == ANIM_BLINDS) a = (int)(256 * clamp01((g_ap.e * 1.2f - ((y - l->Y) % strip) / (float)strip) / 0.2f));
        if (sy < l->y0 || sy >= l->y1 || a <= 0) {
            memcpy(row, un, (size_t)n * 4);
            continue;
        }
        const uint32_t *ov = l->over + (size_t)(sy - l->y0) * n;
        if (g_ap.style == ANIM_WIPE || g_ap.style == ANIM_IRIS) {  // in place, the opacity differs along the row
            float edge = g_ap.style == ANIM_WIPE ? g_ap.e * (l->W + soft) : g_ap.e * (R + rsoft), dy2 = (y - cy) * (y - cy);
            for (int i = 0; i < n; i++) {
                float px = (float)(l->x0 + i);
                float f = g_ap.style == ANIM_WIPE ? (edge - (px - l->X)) / soft : (edge - sqrtf((px - cx) * (px - cx) + dy2)) / rsoft;
                row[i] = f <= 0 ? un[i] : f >= 1 ? ov[i] : 0xff000000u | lerpPx(un[i], ov[i], (uint32_t)(f * 256));
            }
            continue;
        }
        if (g_ap.block > 1) {
            for (int i = 0; i < n; i++) {
                int sx = l->X + (l->x0 + i - l->X) / g_ap.block * g_ap.block + g_ap.block / 2 - l->x0;
                if (sx < 0) sx = 0;
                if (sx >= n) sx = n - 1;
                row[i] = 0xff000000u | lerpPx(un[i], ov[sx], (uint32_t)a);
            }
            continue;
        }
        int64_t fx = (int64_t)(((l->x0 + 0.5f - cx - g_ap.dx) / g_ap.sx + cx - l->x0) * 65536.f);
        for (int i = 0; i < n; i++, fx += step) {
            int64_t sx = fx >> 16;
            row[i] = sx < 0 || sx >= n ? un[i] : a >= 256 ? ov[sx] : 0xff000000u | lerpPx(un[i], ov[sx], (uint32_t)a);
        }
    }
}
static void animPart(int part, int parts)
{
    int n = g_ap.l->y1 - g_ap.l->y0;
    animRows(g_ap.l->y0 + n * part / parts, g_ap.l->y0 + n * (part + 1) / parts);
}
static void animRun(int pass)
{
    g_ap.pass = pass;
    if ((size_t)(g_ap.l->x1 - g_ap.l->x0) * (g_ap.l->y1 - g_ap.l->y0) >= (pass < 2 ? 150000 : 20000)) runParts(animPart);
    else animRows(g_ap.l->y0, g_ap.l->y1);
}

// Zoom over a plain background, in place. Shrinking towards the middle, every pixel takes its colour
// from further out, so each quarter worked outwards from the middle never reads what it has written:
// no copies are needed (they were most of the cost at 4K).
static int g_zx[3840];  // for each column of the rectangle, the column it shows (from x0)
static int g_zc0, g_zc1, g_zmid_x, g_zmid_y;  // the columns the item reaches; the middle
static int g_zquad;
static void zoomQuad(int q)
{
    const AnimLevel *l = g_ap.l;
    const float cy = l->Y + l->H / 2.f;
    const int n = l->x1 - l->x0, a = q & 1 ? g_zmid_x : 0, b = q & 1 ? n : g_zmid_x;  // its columns
    const int c0 = a > g_zc0 ? a : g_zc0 < b ? g_zc0 : b, c1 = b < g_zc1 ? b : g_zc1 > c0 ? g_zc1 : c0;
    const int dy = q & 2 ? 1 : -1, end = q & 2 ? l->y1 : l->y0 - 1;
    uint32_t tmp[512];
    for (int y = q & 2 ? g_zmid_y : g_zmid_y - 1; q & 2 ? y < end : y > end; y += dy) {
        uint32_t *row = g_canvas + (size_t)y * g_w + l->x0;
        int sy = (int)floorf((y + 0.5f - cy) / g_ap.sy + cy);
        if (sy < l->y0 || sy >= l->y1) {
            pxBlendColor(row + a, b - a, l->bg, 255);
            continue;
        }
        const uint32_t *ov = g_canvas + (size_t)sy * g_w + l->x0;
        // Outwards along the row too, as a row near the middle can be its own source.
        for (int done = 0; done < c1 - c0;) {
            int m = c1 - c0 - done > 512 ? 512 : c1 - c0 - done;
            int i = q & 1 ? c0 + done : c1 - done - m;
            pxGather(tmp, ov, g_zx + i, m);
            pxLerpFrom(row + i, l->bg, tmp, m, g_ap.a);
            done += m;
        }
        pxBlendColor(row + a, c0 - a, l->bg, 255);
        pxBlendColor(row + c1, b - c1, l->bg, 255);
    }
}
static void zoomPart(int part, int parts)
{
    (void)part, (void)parts;
    for (int q; (q = __atomic_fetch_add(&g_zquad, 1, __ATOMIC_RELAXED)) < 4;) zoomQuad(q);
}
static void zoomColumns(const AnimLevel *l);
static void zoomInPlace(AnimLevel *l)
{
    const float cx = l->X + l->W / 2.f, cy = l->Y + l->H / 2.f;
    const int n = l->x1 - l->x0;
    zoomColumns(l);
    int mx = (int)ceilf(cx - 0.5f) - l->x0, my = (int)ceilf(cy - 0.5f);
    g_zmid_x = mx < 0 ? 0 : mx > n ? n : mx;
    g_zmid_y = my < l->y0 ? l->y0 : my > l->y1 ? l->y1 : my;
    g_zquad = 0;
    if ((size_t)n * (l->y1 - l->y0) >= 20000) runParts(zoomPart);
    else zoomPart(0, 1);
}

// The item kept in k, part way in, onto the plain page.
static const AnimKept *g_zk;
static int g_zk0, g_zk1;  // the columns of the rectangle that show the picture's c0..c1
static void keptPart(int part, int parts)
{
    const AnimLevel *l = g_ap.l;
    const AnimKept *k = g_zk;
    const float cy = l->Y + l->H / 2.f;
    int ya = (int)floorf(cy - l->H * g_ap.sy / 2) - 1, yb = (int)ceilf(cy + l->H * g_ap.sy / 2) + 1;
    if (ya < l->y0) ya = l->y0;
    if (yb > l->y1) yb = l->y1;
    if (yb <= ya) return;
    int n = yb - ya, y1 = ya + n * (part + 1) / parts;
    uint32_t tmp[512];
    for (int y = ya + n * part / parts; y < y1; y++) {
        int sy = (int)floorf((y + 0.5f - cy) / g_ap.sy + cy);
        if (sy < l->y0 || sy >= l->y1 || !k->has[sy - l->y0]) continue;
        const uint32_t *ov = k->px + (size_t)(sy - l->y0) * k->n;
        uint32_t *row = g_canvas + (size_t)y * g_w + l->x0;
        for (int i = g_zk0; i < g_zk1; i += 512) {
            int m = g_zk1 - i > 512 ? 512 : g_zk1 - i;
            pxGather(tmp, ov, g_zx + i, m);
            if (k->bg != l->bg) pxShift(tmp, m, k->bg, l->bg);
            pxLerpFrom(row + i, l->bg, tmp, m, g_ap.a);
        }
    }
}
static void zoomColumns(const AnimLevel *l)
{
    const float cx = l->X + l->W / 2.f;
    const int n = l->x1 - l->x0;
    g_zc0 = n, g_zc1 = 0;
    for (int i = 0; i < n; i++) {
        int sx = (int)floorf((l->x0 + i + 0.5f - cx) / g_ap.sx + cx) - l->x0;
        if (sx >= 0 && sx < n) {
            if (g_zc0 == n) g_zc0 = i;
            g_zc1 = i + 1;
        }
        g_zx[i] = sx;
    }
    if (g_zc1 <= g_zc0) g_zc0 = g_zc1 = 0;
}
static AnimLevel *g_kept_last;  // the level gfxAnimEndKeep last drew from its kept picture (this frame)
static void keptDraw(AnimLevel *l)
{
    g_kept_last = l;
    zoomColumns(l);
    g_zk = l->kept;
    l->kept->used = g_kept_frame;
    g_zk0 = g_zc0, g_zk1 = g_zc1;
    while (g_zk0 < g_zk1 && g_zx[g_zk0] < g_zk->c0) g_zk0++;
    while (g_zk1 > g_zk0 && g_zx[g_zk1 - 1] >= g_zk->c1) g_zk1--;
    if ((size_t)(g_zk1 - g_zk0) * (l->y1 - l->y0) >= 20000) runParts(keptPart);
    else keptPart(0, 1);
}
// Keeps the item as it stands on the canvas now, under the level's key.
static void keptTake(const AnimLevel *l)
{
    AnimKept *k = &g_kept[0];
    for (int i = 0; i < ANIM_KEPT; i++) {
        if (!g_kept[i].px) {
            k = &g_kept[i];
            break;
        }
        if (g_kept_frame - g_kept[i].used > g_kept_frame - k->used) k = &g_kept[i];
    }
    if (k->px && g_kept_frame - k->used < 2) return;  // all in use this frame
    int n = l->x1 - l->x0, rows = l->y1 - l->y0;
    size_t need = (size_t)n * rows * 4;
    if (need > k->cap) {
        free(k->px);
        k->px = malloc(need);
        k->cap = k->px ? need : 0;
        if (!k->px) {
            k->key = 0;
            return;
        }
    }
    k->c0 = n, k->c1 = 0, k->bg = l->bg;
    for (int y = 0; y < rows; y++) {
        uint32_t *row = k->px + (size_t)y * n;
        memcpy(row, g_canvas + (size_t)(l->y0 + y) * g_w + l->x0, (size_t)n * 4);
        int a = 0, b = n;
        while (a < n && row[a] == l->bg) a++;
        while (b > a && row[b - 1] == l->bg) b--;
        k->has[y] = b > a;
        if (b > a && a < k->c0) k->c0 = a;
        if (b > k->c1) k->c1 = b;
    }
    k->key = l->key, k->W = l->W, k->H = l->H, k->ox = l->x0 - l->X, k->oy = l->y0 - l->Y, k->n = n, k->rows = rows;
    k->used = g_kept_frame;
    g_kept_any = true;
}

void gfxAnimBegin(int x, int y, int w, int h) { gfxAnimBeginKeep(x, y, w, h, 0); }
void gfxAnimEnd(int style, float t) { gfxAnimEndKeep(style, t, false); }

bool gfxAnimBeginKeep(int x, int y, int w, int h, uint64_t key)
{
    PROF(PF_ANIM);
    if (g_an_depth++ >= 2) return false;
    AnimLevel *l = &g_an[g_an_depth - 1];
    l->key = g_an_depth == 1 ? key : 0, l->kept = NULL;
    l->X = P(x), l->Y = P(y), l->W = P(x + w) - l->X, l->H = P(y + h) - l->Y;
    l->x0 = l->X < 0 ? 0 : l->X, l->y0 = l->Y < 0 ? 0 : l->Y;
    l->x1 = l->X + l->W > g_w ? g_w : l->X + l->W, l->y1 = l->Y + l->H > g_h ? g_h : l->Y + l->H;
    if (l->x1 <= l->x0 || l->y1 <= l->y0) {
        l->x1 = l->x0;
        return false;
    }
    l->bg = g_canvas[(size_t)l->y0 * g_w + l->x0];
    l->flat = l->x1 - l->x0 <= 3840;
    for (int yy = l->y0; l->flat && yy < l->y1; yy += 8)  // (a look at every 8th row: the page under a tile is plain)
        l->flat = pxAll(g_canvas + (size_t)yy * g_w + l->x0, l->x1 - l->x0, l->bg);
    if (!l->flat) {
        l->key = 0;
        animKeep(l);
        return false;
    }
    for (int i = 0; l->key && i < ANIM_KEPT; i++)
        if (keptIs(&g_kept[i], l)) l->kept = &g_kept[i];
    return l->kept != NULL;
}

// Keeps what is under the item now.
static bool animKeep(AnimLevel *l)
{
    size_t need = (size_t)(l->x1 - l->x0) * (l->y1 - l->y0) * 4;
    if (need > l->cap) {
        free(l->under);
        free(l->over);
        l->under = malloc(need), l->over = malloc(need);
        l->cap = l->under && l->over ? need : 0;
        if (!l->cap) {  // no memory: it is just drawn
            free(l->under), free(l->over);
            l->under = l->over = NULL;
            l->x1 = l->x0;
            return false;
        }
    }
    if (l->flat) {
        for (size_t i = 0, n = need / 4; i < n; i++) l->under[i] = l->bg;
        return true;
    }
    g_ap.l = l;
    animRun(0);
    return true;
}

void gfxAnimEndKeep(int style, float t, bool keep)
{
    PROF(PF_ANIM);
    if (g_an_depth <= 0 || g_an_depth-- > 2) return;
    AnimLevel *l = &g_an[g_an_depth];
    if (l->kept && (t >= 1 || style != ANIM_ZOOM)) {  // (not asked for by the app: the item whole)
        g_ap.l = l, g_ap.sx = g_ap.sy = 1, g_ap.a = 256;
        keptDraw(l);
        return;
    }
#ifdef GFX_PROF
    g_pr_anims++;
#endif
    if (l->x1 <= l->x0 || t >= 1 || style <= ANIM_OFF || style >= ANIM_COUNT) return;
    t = clamp01(t);
    float u = 1 - t, e = 1 - u * u * u;
    g_ap.l = l, g_ap.style = style, g_ap.t = t, g_ap.e = e;
    g_ap.sx = g_ap.sy = 1, g_ap.dx = g_ap.dy = 0, g_ap.block = 1;
    g_ap.a = (int)(256 * e);
    if (style == ANIM_RISE) g_ap.dy = (1 - e) * 30 * g_s;
    else if (style == ANIM_SLIDE) g_ap.dx = (1 - e) * 60 * g_s;
    else if (style == ANIM_ZOOM) g_ap.sx = g_ap.sy = 0.72f + 0.28f * e;
    else if (style == ANIM_POP) {  // a little too big, then back
        g_ap.sx = g_ap.sy = 0.45f + 0.55f * (1 - u * u * (2.9f * u - 1.9f));
        g_ap.a = (int)(256 * clamp01(t * 3));
    } else if (style == ANIM_FLIP) {  // turns to face you
        g_ap.sx = sinf(e * 1.5707963f);
        if (g_ap.sx < 0.02f) g_ap.sx = 0.02f;
        g_ap.a = (int)(256 * clamp01(t * 4));
    } else if (style == ANIM_PIXELS) {
        g_ap.block = (int)(u * u * 34 * g_s) + 1;
        g_ap.a = (int)(256 * clamp01(t * 3));
    }
    if (l->kept) {
        PROF_N(0);
        keptDraw(l);
        return;
    }
    PROF_N(l->flat && style == ANIM_ZOOM ? 2 : 3);
    if (l->flat && style == ANIM_ZOOM) {
        if (keep && l->key) PROF_N(1);
        if (keep && l->key) keptTake(l);
        zoomInPlace(l);
        return;
    }
    if (l->flat && style == ANIM_FADE) {  // in place
        for (int y = l->y0; y < l->y1; y++) {
            uint32_t *row = g_canvas + (size_t)y * g_w + l->x0;
            pxLerpFrom(row, l->bg, row, l->x1 - l->x0, g_ap.a);
        }
        return;
    }
    if (l->flat && !animKeep(l)) return;
    g_ap.l = l;
    animRun(1);
    animRun(2);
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
    PROF(PF_IMAGE);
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

// The largest canvas the screen wants now: 1080p handheld, and docked whatever
// the TV is set to (4K when the system reports 4K or reports nothing useful).
static int g_cap_w = 3840;
static int displayWantW(bool log)
{
    AppletOperationMode mode = appletGetOperationMode();
    s32 dw = 0, dh = 0;
    Result rc = appletGetDefaultDisplayResolution(&dw, &dh);
    int want;
    if (mode == AppletOperationMode_Handheld) want = 1920;
    else if (R_FAILED(rc) || dw <= 0) want = 3840;
    else if (dw <= 1280) want = 1280;
    else if (dw <= 1920) want = 1920;
    else want = 3840;
    if (log)
        LOG("gfx: display mode %s, default resolution %dx%d (rc 0x%x) -> up to %d wide",
            mode == AppletOperationMode_Handheld ? "handheld" : "docked", dw, dh, rc, want);
    return want;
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
    gfxSetFont("outfit");  // the app's typeface (Luke's pick, 19 Dec); Inter stays for what Outfit lacks
    helpersStart();
    g_cap_w = displayWantW(true);
    if (fbOpenUpTo(g_cap_w)) {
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

static void fbReopen(int want)
{
    fbClose();
    if (!fbOpenUpTo(want) && !fbOpenUpTo(1280)) {  // no screen left: keep drawing somewhere
        g_w = SCREEN_W;
        g_h = SCREEN_H;
        g_s = 1.f;
        g_canvas = calloc((size_t)g_w * g_h, 4);
    }
    memset(g_canvas, 0, (size_t)g_w * g_h * 4);
}

bool gfxDisplayPoll(void)
{
    static int frames;
    if (!g_fb_ok || ++frames < 30) return false;  // about twice a second
    frames = 0;
    int want = displayWantW(false);
    if (want == g_cap_w) return false;
    displayWantW(true);
    g_cap_w = want;
    gfxSnapshotDrop();
    fbReopen(g_low && want > 1920 ? 1920 : want);
    if (!g_low) {
        g_full_w = g_w;
        g_full_h = g_h;
    } else {
        g_full_w = want;  // opened at this size when the visualiser lets go
        g_full_h = want * 9 / 16;
    }
    return true;
}

void gfxSetLowRes(bool low)
{
    if (!g_fb_ok || low == g_low) return;
    g_low = low;
    int want = low ? 1920 : g_full_w;
    if (want == g_w || (low && want > g_w)) return;
    fbReopen(want);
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

void gfxSetFont(const char *stem)
{
    for (int i = 0; i < GLYPH_SLOTS; i++) free(g_glyphs[i].bitmap);
    memset(g_glyphs, 0, sizeof g_glyphs);
    g_alt_on = false;
    for (int i = 0; i < 2; i++) {
        free(g_alt[i].data);
        memset(&g_alt[i], 0, sizeof g_alt[i]);
    }
    if (!stem || !stem[0]) return;
    for (int i = 0; i < 2; i++) {
        char path[160];
        snprintf(path, sizeof path, "romfs:/fonts/%s_%s.ttf", stem, i ? "bold" : "regular");
        g_alt[i].data = readAll(path);
        g_alt[i].ok = g_alt[i].data && stbtt_InitFont(&g_alt[i].info, g_alt[i].data, stbtt_GetFontOffsetForIndex(g_alt[i].data, 0));
        int x0, y0, x1, y1, bx0, by0, bx1, by1;
        if (!g_alt[i].ok || !g_fonts[i].ok || !stbtt_GetCodepointBox(&g_alt[i].info, 'H', &x0, &y0, &x1, &y1) || y1 <= 0 ||
            !stbtt_GetCodepointBox(&g_fonts[i].info, 'H', &bx0, &by0, &bx1, &by1)) {
            LOG("gfx: font %s did not load", path);
            g_alt[i].ok = false;
            continue;
        }
        g_alt_per_px[i] = by1 * stbtt_ScaleForPixelHeight(&g_fonts[i].info, 1.f) / y1;
        g_alt_on = true;
    }
}

void gfxBeginFrame(void) {}

void gfxEndFrame(void)
{
    g_patch_on = false;  // patches cover one frame's overlays
    keptFrame();
    g_kept_last = NULL;
    u64 t0 = armGetSystemTick(), t1 = t0;
#ifdef GFX_PROF
    pfEnter(PF_OTHER);  // what comes after this is the screen's time, not drawing
#endif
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
#ifdef GFX_PROF
    g_pr_at = t2;
    if (g_t_last) pfFrame(t2 - g_t_last);
#endif
    if (g_t_last) {
        g_t_sum += t2 - g_t_last;
        g_t_present += t1 - t0;
        g_t_wait += t2 - t1;
        if (armTicksToNs(t2 - g_t_last) > 18500000ull) g_t_late++;
        if (++g_t_frames == 300) {
            float ms = armTicksToNs(g_t_sum) / 1e6f / g_t_frames;
            LOG("gfx: %dx%d, %.1f ms a frame (%.0f fps): drawing %.1f, to screen %.1f, waiting %.1f, %d late", g_w, g_h, ms,
                1000.f / ms, ms - armTicksToNs(g_t_present + g_t_wait) / 1e6f / g_t_frames,
                armTicksToNs(g_t_present) / 1e6f / g_t_frames, armTicksToNs(g_t_wait) / 1e6f / g_t_frames, g_t_late);
            g_t_late = 0;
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
    PROF(PF_FILL);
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

// Panel grain: fills in g_noise_col (the theme's panel colour) copy a precomputed 128x128 tile of
// that colour with a little noise, fixed to the screen, so panels don't look flat. Copying the tile
// costs about what a plain fill does.
#define NOISE_N 256
#define NOISE_SLOTS 3
static uint32_t g_noise_col[NOISE_SLOTS], g_noise_made_for[NOISE_SLOTS];
static int g_noise_made_amt[NOISE_SLOTS];
static uint32_t g_noise_tiles[NOISE_SLOTS][NOISE_N * NOISE_N];
static float *g_grain;  // the grain itself, made once: unit spread, wraps at the edges

// OS-style panel noise (like macOS/Windows material grain): plain per-pixel white noise, evenly
// spread with no clumps, softening or specks, every channel moving together (no colour speckle),
// scaled to a spread of 1. Fine and quiet; it only stops big flat areas looking flat.
static void makeGrain(void)
{
    const int n = NOISE_N;
    g_grain = malloc(sizeof(float) * n * n);
    if (!g_grain) return;
    uint32_t seed = 0x2545f491u;
    for (int i = 0; i < n * n; i++) {
        seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
        g_grain[i] = ((seed & 0xffff) / 65535.f * 2.f - 1.f) * 1.7320508f;  // uniform, spread 1
    }
}

void gfxSetPanelNoise(int slot, uint32_t color, int amount)
{
    if (slot < 0 || slot >= NOISE_SLOTS) return;
    if (!g_grain) makeGrain();
    g_noise_col[slot] = amount > 0 && g_grain ? color : 0;
    if (!g_noise_col[slot] || (color == g_noise_made_for[slot] && amount == g_noise_made_amt[slot])) return;
    g_noise_made_for[slot] = color, g_noise_made_amt[slot] = amount;
    uint32_t *tile = g_noise_tiles[slot];
    // amount (tenths of a level) is the old triangular noise's reach; the same spread is 0.41 of it.
    float spread = amount * 0.041f;
    int r = color & 255, g = (color >> 8) & 255, b = (color >> 16) & 255;
    for (int i = 0; i < NOISE_N * NOISE_N; i++) {
        int d = (int)lroundf(g_grain[i] * spread);
        int rr = r + d, gg = g + d, bb = b + d;
        rr = rr < 0 ? 0 : rr > 255 ? 255 : rr;
        gg = gg < 0 ? 0 : gg > 255 ? 255 : gg;
        bb = bb < 0 ? 0 : bb > 255 ? 255 : bb;
        tile[i] = RGB(rr, gg, bb);
    }
}

static void fillRows(int x0, int y0, int x1, int y1, uint32_t color, int alpha)
{
    int ns = -1;
    if (alpha >= 255)
        for (int i = 0; i < NOISE_SLOTS; i++)
            if (g_noise_col[i] && color == g_noise_col[i]) ns = i;
    if (ns >= 0) {
        for (int y = y0; y < y1; y++) {
            uint32_t *row = g_canvas + (size_t)y * g_w;
            const uint32_t *t = g_noise_tiles[ns] + (y & (NOISE_N - 1)) * NOISE_N;
            for (int x = x0; x < x1;) {
                int tx = x & (NOISE_N - 1), n = NOISE_N - tx;
                if (n > x1 - x) n = x1 - x;
                memcpy(row + x, t + tx, (size_t)n * 4);
                x += n;
            }
        }
        return;
    }
    for (int y = y0; y < y1; y++) {
        uint32_t *row = g_canvas + (size_t)y * g_w;
        if (alpha >= 255) {
            int x = x0;
            uint32x4_t pixels = vdupq_n_u32(color);
            for (; x + 16 <= x1; x += 16) {
                vst1q_u32(row + x, pixels);
                vst1q_u32(row + x + 4, pixels);
                vst1q_u32(row + x + 8, pixels);
                vst1q_u32(row + x + 12, pixels);
            }
            for (; x < x1; x++) row[x] = color;
        } else
            pxBlendColor(row + x0, x1 - x0, color, alpha);
    }
}

#define AA_SUB 4
static struct {
    bool on, erase;
    int x0, y0, x1, y1, w;
    uint8_t *cov;
    size_t cap;
} g_aa;
static void rectAA(float x0, float y0, float x1, float y1, uint32_t color);
void gfxRect(int x, int y, int w, int h, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    if (g_aa.on) return rectAA(x * g_s, y * g_s, (x + w) * g_s, (y + h) * g_s, color);
    fillReal(P(x), P(y), P(x + w), P(y + h), color, 255);
}

void gfxRectF(float x, float y, float w, float h, uint32_t color)
{
    if (w <= 0 || h <= 0) return;
    if (g_aa.on) return rectAA(x * g_s, y * g_s, (x + w) * g_s, (y + h) * g_s, color);
    fillReal(P(x), P(y), P(x + w), P(y + h), color, 255);
}

void gfxRectAlpha(int x, int y, int w, int h, uint32_t color, int alpha)
{
    if (w <= 0 || h <= 0) return;
    fillReal(P(x), P(y), P(x + w), P(y + h), color, alpha);
}

// A fade of one colour from opacity a0 (0..255) at the top to a1 at the bottom, worked out on
// every real pixel row (not on logical rows, which come out 1 or 2 pixels tall when scaled) and
// with a 4x4 ordered dither between neighbouring levels, so a soft fade shows no bands.
static struct { int x0, y0, x1, y1, c0, c1, rows; float a0, a1; uint32_t color; const uint8_t *m; } g_fr;
static void fadeRectPart(int part, int parts)
{
    static const uint8_t bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    uint8_t m[512];
    const int x0 = g_fr.x0, x1 = g_fr.x1, n = g_fr.c1 - g_fr.c0;
    for (int yy = g_fr.c0 + n * part / parts; yy < g_fr.c0 + n * (part + 1) / parts; yy++) {
        uint32_t *row = g_canvas + (size_t)yy * g_w + x0;
        if (g_fr.m) {
            pxMask(row, g_fr.m, x1 - x0, g_fr.color);
            continue;
        }
        float a = g_fr.a0 + (g_fr.a1 - g_fr.a0) * ((yy - g_fr.y0 + 0.5f) / g_fr.rows);
        if (a < 0) a = 0;
        if (a > 255) a = 255;
        int base = (int)a, frac = (int)((a - base) * 16);
        if (base <= 0 && frac == 0) continue;
        const uint8_t *d = bayer[yy & 3];
        uint8_t pat[4];
        for (int k = 0; k < 4; k++) pat[k] = (uint8_t)(base + (frac > d[(x0 + k) & 3]) > 255 ? 255 : base + (frac > d[(x0 + k) & 3]));
        for (int i = 0; i < 512; i += 4) memcpy(m + i, pat, 4);
        for (int i = 0; i < x1 - x0; i += 512) pxMask(row + i, m, x1 - x0 - i > 512 ? 512 : x1 - x0 - i, g_fr.color);
    }
}
static void fadeRectRun(void)
{
    if (g_fr.c1 <= g_fr.c0 || g_fr.x1 <= g_fr.x0) return;
    if ((size_t)(g_fr.x1 - g_fr.x0) * (g_fr.c1 - g_fr.c0) >= 60000) runParts(fadeRectPart);
    else fadeRectPart(0, 1);
}

void gfxFadeRect(int x, int y, int w, int h, uint32_t color, float a0, float a1)
{
    PROF(PF_FADE);
    int x0 = P(x), y0 = P(y), x1 = P(x + w), y1 = P(y + h);
    if (y1 <= y0) return;
    g_fr = (typeof(g_fr)){x0 < 0 ? 0 : x0, y0, x1 > g_w ? g_w : x1, y1, y0 < 0 ? 0 : y0, y1 > g_h ? g_h : y1, y1 - y0, a0, a1, color, NULL};
    fadeRectRun();
}

// The same across: clear at the left, the colour (strength 0..1 of it) at the right, eased.
void gfxFadeRectX(int x, int y, int w, int h, uint32_t color, float strength)
{
    PROF(PF_FADE);
    static uint8_t m[3840];
    int x0 = P(x), y0 = P(y), x1 = P(x + w), y1 = P(y + h), cols = x1 - x0;
    if (cols <= 0 || cols > 3840) return;
    for (int i = 0; i < cols; i++) {
        float f = (i + 1) / (float)cols;
        m[i] = (uint8_t)(255 * strength * f * f * (3 - 2 * f) + 0.5f);
    }
    int i0 = x0 < 0 ? -x0 : 0, i1 = x1 > g_w ? g_w - x0 : cols;
    g_fr = (typeof(g_fr)){x0 + i0, y0, x0 + i1, y1, y0 < 0 ? 0 : y0, y1 > g_h ? g_h : y1, y1 - y0, 0, 0, color, m + i0};
    fadeRectRun();
}

// A shape's mask kept to draw again: gfxAAEndKeep instead of gfxAAEnd paints it and keeps it in m,
// placed from the real pixel (ax, ay); false (nothing kept) when it was cut by the canvas edge.
bool gfxAAEndKeep(uint32_t color, GfxMask *m, int ax, int ay)
{
    if (!g_aa.on) return false;
    int w = g_aa.w, h = g_aa.y1 - g_aa.y0;
    bool whole = g_aa.x0 > 0 && g_aa.y0 > 0 && g_aa.x1 < g_w && g_aa.y1 < g_h;
    uint8_t *cov = whole ? malloc((size_t)w * h) : NULL;
    if (cov) {
        memcpy(cov, g_aa.cov, (size_t)w * h);
        free(m->cov);
        *m = (GfxMask){w, h, g_aa.x0 - ax, g_aa.y0 - ay, cov};
    }
    gfxAAEnd(color);
    return cov != NULL;
}

void gfxMaskDraw(const GfxMask *m, int ax, int ay, uint32_t color)
{
    PROF(PF_AA);
    int x0 = ax + m->ox, y0 = ay + m->oy, i0 = x0 < 0 ? -x0 : 0, i1 = x0 + m->w > g_w ? g_w - x0 : m->w;
    if (!m->cov || i1 <= i0) return;
    for (int j = 0; j < m->h; j++)
        if (y0 + j >= 0 && y0 + j < g_h) pxMask(g_canvas + (size_t)(y0 + j) * g_w + x0 + i0, m->cov + (size_t)j * m->w + i0, i1 - i0, color);
}

// ---- smooth edges: shapes are worked out on AA_SUB sub-rows of each pixel row, and the
// share of each edge pixel they cover sets its opacity. Between gfxAABegin and gfxAAEnd they
// build a coverage mask instead (adding to it, or cutting it), so shapes that touch, like a
// fan of triangles, blend as one without seams; gfxAAEnd paints it in one colour.

// One real pixel row of a shape, from its span on each sub-row (xa >= xb: none there).
static void rowAA(int y, const float *xa, const float *xb, uint32_t color)
{
    if (y < 0 || y >= g_h) return;
    float lo = 1e9f, hi = -1e9f, in0 = -1e9f, in1 = 1e9f;
    bool all = true;
    for (int k = 0; k < AA_SUB; k++) {
        if (xb[k] <= xa[k]) {
            all = false;
            continue;
        }
        lo = fminf(lo, xa[k]), hi = fmaxf(hi, xb[k]), in0 = fmaxf(in0, xa[k]), in1 = fminf(in1, xb[k]);
    }
    if (hi <= lo) return;
    int p0 = (int)floorf(lo), p1 = (int)ceilf(hi), f0 = p1, f1 = p1;  // [f0, f1): fully covered
    if (all && ceilf(in0) < floorf(in1)) f0 = (int)ceilf(in0), f1 = (int)floorf(in1);
    int cx0 = g_aa.on ? g_aa.x0 : 0, cx1 = g_aa.on ? g_aa.x1 : g_w;
    if (g_aa.on && (y < g_aa.y0 || y >= g_aa.y1)) return;
    uint32_t *row = g_canvas + (size_t)y * g_w;
    uint8_t *m = g_aa.on ? g_aa.cov + (size_t)(y - g_aa.y0) * g_aa.w - g_aa.x0 : NULL;
    for (int px = p0 < cx0 ? cx0 : p0; px < p1 && px < cx1; px++) {
        int a;
        if (px >= f0 && px < f1) {
            if (!g_aa.on) {  // the covered middle in one go
                int e = f1 < cx1 ? f1 : cx1;
                fillReal(px, y, e, y + 1, color, 255);
                px = e - 1;
                continue;
            }
            a = 255;
        } else {
            float c = 0;
            for (int k = 0; k < AA_SUB; k++) {
                float l = fmaxf(xa[k], (float)px), r = fminf(xb[k], px + 1.f);
                if (r > l) c += r - l;
            }
            a = (int)(c * (255.f / AA_SUB) + 0.5f);
            if (a <= 0) continue;
        }
        if (!g_aa.on) row[px] = blend(row[px], color, a);
        else if (g_aa.erase) m[px] = m[px] > a ? (uint8_t)(m[px] - a) : 0;
        else m[px] = m[px] + a > 255 ? 255 : (uint8_t)(m[px] + a);
    }
}

void gfxAABegin(int x, int y, int w, int h)
{
    int x0 = P(x) - 1, y0 = P(y) - 1, x1 = P(x + w) + 1, y1 = P(y + h) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > g_w) x1 = g_w;
    if (y1 > g_h) y1 = g_h;
    if (x1 <= x0 || y1 <= y0) return;
    size_t need = (size_t)(x1 - x0) * (y1 - y0);
    if (need > g_aa.cap) {
        free(g_aa.cov);
        g_aa.cov = malloc(need);
        g_aa.cap = g_aa.cov ? need : 0;
    }
    if (!g_aa.cov) return;
    memset(g_aa.cov, 0, need);
    g_aa = (typeof(g_aa)){true, false, x0, y0, x1, y1, x1 - x0, g_aa.cov, g_aa.cap};
}

void gfxAAErase(bool on) { g_aa.erase = on; }

void gfxAAEnd(uint32_t color)
{
    PROF(PF_AA);
    if (!g_aa.on) return;
    g_aa.on = g_aa.erase = false;
    for (int y = g_aa.y0; y < g_aa.y1; y++) {
        const uint8_t *m = g_aa.cov + (size_t)(y - g_aa.y0) * g_aa.w;
        uint32_t *row = g_canvas + (size_t)y * g_w + g_aa.x0;
        pxMask(row, m, g_aa.w, color);
    }
}

// A rectangle with float real edges, for the mask.
static void rectAA(float x0, float y0, float x1, float y1, uint32_t color)
{
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = (int)floorf(y0); y < (int)ceilf(y1); y++) {
        float xa[AA_SUB], xb[AA_SUB];
        for (int k = 0; k < AA_SUB; k++) {
            float yc = y + (k + 0.5f) / AA_SUB;
            bool in = yc >= y0 && yc < y1;
            xa[k] = x0, xb[k] = in ? x1 : x0;
        }
        rowAA(y, xa, xb, color);
    }
}

// Rounded rectangle in real pixels, with smooth edges all round.
static void roundReal(int x0, int y0, int x1, int y1, float r, uint32_t color)
{
    int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) return;
    if (r * 2 > h) r = h / 2.f;
    if (r * 2 > w) r = w / 2.f;
    for (int j = 0; j < h; j++) {
        int y = y0 + j;
        if (y < 0 || y >= g_h) continue;
        float xa[AA_SUB], xb[AA_SUB];
        bool straight = true;
        for (int k = 0; k < AA_SUB; k++) {
            float cy = j + (k + 0.5f) / AA_SUB;  // sub-row centre, from the top
            float dy = cy < r ? r - cy : (cy > h - r ? cy - (h - r) : 0);
            float in = 0;
            if (dy > 0) {
                float half = r * r - dy * dy;
                in = r - (half > 0 ? sqrtf(half) : 0);
                straight = false;
            }
            xa[k] = x0 + in, xb[k] = x1 - in;
        }
        if (straight && !g_aa.on) fillReal(x0, y, x1, y + 1, color, 255);
        else rowAA(y, xa, xb, color);
    }
}

void gfxRoundRect(int x, int y, int w, int h, int r, uint32_t color)
{
    PROF(PF_ROUND);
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
            int index = 0;
            if (g_alt_on && g_alt[font].ok && (index = stbtt_FindGlyphIndex(&g_alt[font].info, (int)cp)) != 0) {
                fi = &g_alt[font].info;
                scale = g_alt_per_px[font] * px;
            } else index = stbtt_FindGlyphIndex(fi, (int)cp);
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
    PROF(PF_TEXT);
    int x0 = x;
    while (s && *s && (!stop || s < stop)) {
        Glyph *g = glyph(font, rpx, utf8Next(&s));
        if (!g) continue;
        int gx = x + g->xoff, i0 = gx < 0 ? -gx : 0, i1 = gx + g->w > g_w ? g_w - gx : g->w;
        for (int j = 0; j < g->h && i0 < i1; j++) {
            int yy = base + g->yoff + j;
            if (yy < 0 || yy >= g_h) continue;
            pxMask(g_canvas + (size_t)yy * g_w + gx + i0, g->bitmap + (size_t)j * g->w + i0, i1 - i0, color);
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

// Same as gfxTextFit, with y in fractions of a logical pixel (to the real pixel): smooth scrolling.
int gfxTextFitF(int x, float y, int px, int font, uint32_t color, const char *s, int max_w)
{
    int rpx = PX(px);
    return (int)lroundf(drawFitReal(P(x), (int)lroundf(y * g_s) + ascentReal(font, rpx), rpx, font, color, s, P(max_w)) / g_s);
}

// gfxTextFit centred like gfxTextV: capitals in the middle of y..y+h (headers line up with buttons)
int gfxTextFitV(int x, int y, int h, int px, int font, uint32_t color, const char *s, int max_w)
{
    int rpx = PX(px);
    int base = (int)lroundf((y + h / 2.f) * g_s + capReal(font, rpx) / 2.f);
    return (int)lroundf(drawFitReal(P(x), base, rpx, font, color, s, P(max_w)) / g_s);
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
    PROF(PF_IMAGE);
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

// A picture part way in by the Zoom load-in animation (t 0..1), straight onto what is there: the same
// picture as gfxAnimBegin, gfxImage, gfxAnimEnd(ANIM_ZOOM, t), in one pass.
static struct { float cy, s; int c0, c1, a; } g_iz;
static void imageZoomPart(int part, int parts)
{
    const int iw = g_img.iw, ih = g_img.ih, dh = g_img.dh, c0 = g_iz.c0;
    const float half = dh * g_iz.s / 2;
    int y0 = (int)floorf(g_iz.cy - half), y1 = (int)ceilf(g_iz.cy + half), rows = y1 - y0;
    if (y0 + rows * (part + 1) / parts < y1) y1 = y0 + rows * (part + 1) / parts;
    uint32_t tmp[512];
    for (int y = y0 + rows * part / parts; y < y1; y++) {
        int j = (int)floorf((y + 0.5f - g_iz.cy) / g_iz.s + g_iz.cy) - g_img.y0;
        if (y < 0 || y >= g_h || j < 0 || j >= dh) continue;
        int sy = (j * ih + ih / 2) / dh;
        if (sy >= ih) sy = ih - 1;
        const uint32_t *s0 = (const uint32_t *)(g_img.rgba + (size_t)sy * iw * 4), *s1 = sy + 1 < ih ? s0 + iw : s0;
        uint32_t *row = g_canvas + (size_t)y * g_w + g_img.x0;
        for (int i = c0; i < g_iz.c1; i += 512) {
            int m = g_iz.c1 - i > 512 ? 512 : g_iz.c1 - i;
            if (g_img.avg)
                for (int k = 0; k < m; k++) {
                    int sx = g_img_sx[i + k], sx2 = sx + 1 < iw ? sx + 1 : sx;
                    uint32_t a = s0[sx], b = s0[sx2], c = s1[sx], d = s1[sx2];
                    uint32_t rb = ((a & 0x00ff00ffu) + (b & 0x00ff00ffu) + (c & 0x00ff00ffu) + (d & 0x00ff00ffu) + 0x00020002u) >> 2;
                    uint32_t g = ((a & 0x0000ff00u) + (b & 0x0000ff00u) + (c & 0x0000ff00u) + (d & 0x0000ff00u) + 0x00000200u) >> 2;
                    tmp[k] = (rb & 0x00ff00ffu) | (g & 0x0000ff00u);
                }
            else pxGather(tmp, s0, g_img_sx + i, m);
            pxLerpRow(row + i, row + i, tmp, m, g_iz.a);
        }
    }
}
void gfxImageZoom(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih, float t)
{
    PROF(PF_ANIM);
    if (!rgba || iw <= 0 || ih <= 0) return;
    int x0 = P(x), y0 = P(y), dw = P(x + w) - x0, dh = P(y + h) - y0;
    if (dw <= 0 || dh <= 0 || dw > 3840) return;
    float u = 1 - clamp01(t), e = 1 - u * u * u, cx = x0 + dw / 2.f;
    g_iz = (typeof(g_iz)){y0 + dh / 2.f, 0.72f + 0.28f * e, dw, 0, (int)(256 * e)};
    for (int i = 0; i < dw; i++) {
        int k = (int)floorf((x0 + i + 0.5f - cx) / g_iz.s + cx) - x0, sx = (k * iw + iw / 2) / dw;
        if (k < 0 || k >= dw || x0 + i < 0 || x0 + i >= g_w) continue;
        if (g_iz.c0 == dw) g_iz.c0 = i;
        g_iz.c1 = i + 1;
        g_img_sx[i] = sx < iw ? sx : iw - 1;
    }
    if (g_iz.c1 <= g_iz.c0) return;
    g_img.rgba = rgba, g_img.iw = iw, g_img.ih = ih, g_img.x0 = x0, g_img.y0 = y0, g_img.dw = dw, g_img.dh = dh;
    g_img.avg = iw >= 2 * dw && ih >= 2 * dh;
    if (dw * dh >= 20000) runParts(imageZoomPart);
    else imageZoomPart(0, 1);
}

// A cover part way in (t) on an item that gfxAnimEndKeep has just drawn from its kept picture, itself
// part way in: what drawing the cover into the item with gfxImageZoom and zooming the lot would give.
static struct { int y0, dh, a; float cy, s; const AnimLevel *l; float s2; int a2; } g_io;
static int g_io_col[3840];
static void imageOverPart(int part, int parts)
{
    const AnimLevel *l = g_io.l;
    const int iw = g_img.iw, ih = g_img.ih, dh = g_img.dh;
    const float cy2 = l->Y + l->H / 2.f;
    int rows = l->y1 - l->y0, y1 = l->y0 + rows * (part + 1) / parts;
    uint32_t tmp[512], mid[512];
    for (int y = l->y0 + rows * part / parts; y < y1; y++) {
        int py = (int)floorf((y + 0.5f - cy2) / g_io.s2 + cy2);                  // the item's row shown here
        int j = (int)floorf((py + 0.5f - g_io.cy) / g_io.s + g_io.cy) - g_img.y0;  // the cover's row shown there
        if (py < l->y0 || py >= l->y1 || j < 0 || j >= dh) continue;
        int sy = (j * ih + ih / 2) / dh;
        if (sy >= ih) sy = ih - 1;
        const uint32_t *s0 = (const uint32_t *)(g_img.rgba + (size_t)sy * iw * 4), *s1 = sy + 1 < ih ? s0 + iw : s0;
        uint32_t *row = g_canvas + (size_t)y * g_w + l->x0;
        for (int i = g_iz.c0; i < g_iz.c1; i += 512) {
            int m = g_iz.c1 - i > 512 ? 512 : g_iz.c1 - i;
            if (g_img.avg)
                for (int k = 0; k < m; k++) {
                    int sx = g_io_col[i + k], sx2 = sx + 1 < iw ? sx + 1 : sx;
                    uint32_t a = s0[sx], b = s0[sx2], c = s1[sx], d = s1[sx2];
                    uint32_t rb = ((a & 0x00ff00ffu) + (b & 0x00ff00ffu) + (c & 0x00ff00ffu) + (d & 0x00ff00ffu) + 0x00020002u) >> 2;
                    uint32_t g = ((a & 0x0000ff00u) + (b & 0x0000ff00u) + (c & 0x0000ff00u) + (d & 0x0000ff00u) + 0x00000200u) >> 2;
                    tmp[k] = (rb & 0x00ff00ffu) | (g & 0x0000ff00u);
                }
            else pxGather(tmp, s0, g_io_col + i, m);
            pxLerpFrom(mid, l->bg, tmp, m, g_io.a2);
            pxLerpRow(row + i, row + i, mid, m, g_io.a);
        }
    }
}
void gfxImageZoomOver(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih, float t)
{
    PROF(PF_ANIM);
    const AnimLevel *l = g_kept_last;
    if (!l || !rgba || iw <= 0 || ih <= 0) return;
    int x0 = P(x), y0 = P(y), dw = P(x + w) - x0, dh = P(y + h) - y0;
    if (dw <= 0 || dh <= 0) return;
    float u = 1 - clamp01(t), e = 1 - u * u * u, s = 0.72f + 0.28f * e, cx = x0 + dw / 2.f;
    g_io = (typeof(g_io)){y0, dh, (int)(256 * e), y0 + dh / 2.f, s, l, g_ap.sy, g_ap.a};
    int n = l->x1 - l->x0;
    g_iz.c0 = n, g_iz.c1 = 0;
    for (int i = 0; i < n; i++) {  // (g_zx: the item's column shown at each of its columns, from keptDraw)
        int px = l->x0 + g_zx[i], k = (int)floorf((px + 0.5f - cx) / s + cx) - x0, sx = (k * iw + iw / 2) / dw;
        if (g_zx[i] < 0 || g_zx[i] >= n || k < 0 || k >= dw) continue;
        if (g_iz.c0 == n) g_iz.c0 = i;
        g_iz.c1 = i + 1;
        g_io_col[i] = sx < iw ? sx : iw - 1;
    }
    if (g_iz.c1 <= g_iz.c0) return;
    PROF_N(4);
    g_img.rgba = rgba, g_img.iw = iw, g_img.ih = ih, g_img.x0 = x0, g_img.y0 = y0, g_img.dw = dw, g_img.dh = dh;
    g_img.avg = iw >= 2 * dw && ih >= 2 * dh;
    if (dw * dh >= 20000) runParts(imageOverPart);
    else imageOverPart(0, 1);
}

// Scanline fill in real pixels: a pixel is filled when its centre is inside.
static void triReal(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t color, int top, int bottom)
{
    if (y1 < y0) { float t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    if (y2 < y0) { float t = x0; x0 = x2; x2 = t; t = y0; y0 = y2; y2 = t; }
    if (y2 < y1) { float t = x1; x1 = x2; x2 = t; t = y1; y1 = y2; y2 = t; }
    if (y2 <= y0) return;
    if (g_aa.on) {  // into the mask: sub-row spans
        float ls = (x2 - x0) / (y2 - y0), us = y1 > y0 ? (x1 - x0) / (y1 - y0) : 0, ds = y2 > y1 ? (x2 - x1) / (y2 - y1) : 0;
        int ra = (int)floorf(y0), rb = (int)ceilf(y2);
        if (ra < top) ra = top;
        if (rb > bottom) rb = bottom;
        for (int y = ra; y < rb; y++) {
            float xa[AA_SUB], xb[AA_SUB];
            for (int k = 0; k < AA_SUB; k++) {
                float yc = y + (k + 0.5f) / AA_SUB;
                if (yc < y0 || yc >= y2) {
                    xa[k] = xb[k] = 0;
                    continue;
                }
                float a = x0 + ls * (yc - y0), b = yc < y1 ? x0 + us * (yc - y0) : x1 + ds * (yc - y1);
                xa[k] = a < b ? a : b, xb[k] = a < b ? b : a;
            }
            rowAA(y, xa, xb, color);
        }
        return;
    }
    int ya = (int)ceilf(y0 - 0.5f), yb = (int)ceilf(y2 - 0.5f);
    if (ya < top) ya = top;
    if (yb > bottom) yb = bottom;
    if (ya >= yb) return;
    float long_slope = (x2 - x0) / (y2 - y0);
    float upper_slope = y1 > y0 ? (x1 - x0) / (y1 - y0) : 0;
    float lower_slope = y2 > y1 ? (x2 - x1) / (y2 - y1) : 0;
    for (int y = ya; y < yb; y++) {
        float yc = y + 0.5f;
        float xa = x0 + long_slope * (yc - y0), xb;
        if (yc < y1) xb = x0 + upper_slope * (yc - y0);
        else xb = x1 + lower_slope * (yc - y1);
        if (xa > xb) { float t = xa; xa = xb; xb = t; }
        fillReal((int)ceilf(xa - 0.5f), y, (int)ceilf(xb - 0.5f), y + 1, color, 255);
    }
}

void gfxTri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color)
{
    triReal(x0 * g_s, y0 * g_s, x1 * g_s, y1 * g_s, x2 * g_s, y2 * g_s, color, 0, g_h);
}

void gfxTriF(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t color)
{
    triReal(x0 * g_s, y0 * g_s, x1 * g_s, y1 * g_s, x2 * g_s, y2 * g_s, color, 0, g_h);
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
    uint8x8_t brighter = vmax_u8(vcreate_u8(*p), vcreate_u8(c));
    *p = vget_lane_u32(vreinterpret_u32_u8(brighter), 0);
}

// Optical coverage is measured at physical pixel centres, including fractional endpoints.
static void lightDisc(float cx, float cy, float radius, uint32_t color)
{
    float outer = radius + 0.5f, inner = fmaxf(0, radius - 0.5f);
    int top = fmaxf(0, ceilf(cy - outer)), bottom = fminf(g_h - 1, floorf(cy + outer));
    for (int y = top; y <= bottom; y++) {
        float dy = y - cy, span = sqrtf(fmaxf(0, outer * outer - dy * dy));
        int left = fmaxf(0, ceilf(cx - span)), right = fminf(g_w - 1, floorf(cx + span));
        for (int x = left; x <= right; x++) {
            float dx = x - cx, d2 = dx * dx + dy * dy;
            int alpha = d2 <= inner * inner ? 255 : (int)((outer - sqrtf(d2)) * 255);
            addPixel(x, y, blend(0, color, alpha));
        }
    }
}

void gfxDotLight(float cx, float cy, float r, uint32_t color)
{
    lightDisc(cx * g_s - 0.5f, cy * g_s - 0.5f, r * g_s, color);
}

// Draws only the part inside the clip rows top..bottom-1 and columns left..right-1, so several
// threads can each draw one band of the screen.
static bool g_stroke_soft;  // strokeLight draws a soft glow (bright on the line, fading to nothing at the edge)

static inline uint32_t mixColour(uint32_t c0, uint32_t c1, int k)  // k 0..256
{
    uint32_t rb0 = c0 & 0xFF00FF, g0 = c0 & 0x00FF00, rb1 = c1 & 0xFF00FF, g1 = c1 & 0x00FF00;
    uint32_t rb = (rb0 * (256 - k) + rb1 * k) >> 8 & 0xFF00FF, g = (g0 * (256 - k) + g1 * k) >> 8 & 0x00FF00;
    return (c0 & 0xFF000000) | rb | g;
}

static void strokeLight(float x0, float y0, float x1, float y1, float thick, uint32_t color, float thick1,
                        uint32_t color1, int top, int bottom, int left, int right)
{
    bool taper = thick1 > 0;
    float r0 = thick * g_s * 0.5f, r1 = taper ? thick1 * g_s * 0.5f : r0;
    float radius = fmaxf(r0, r1), outer = radius + 0.5f, inner = fmaxf(0, radius - 0.5f);
    if (g_stroke_soft) inner = 0;
    x0 = x0 * g_s - 0.5f;
    y0 = y0 * g_s - 0.5f;
    x1 = x1 * g_s - 0.5f;
    y1 = y1 * g_s - 0.5f;
    if (fmaxf(y0, y1) + outer < top || fminf(y0, y1) - outer >= bottom) return;
    if (fmaxf(x0, x1) + outer < left || fminf(x0, x1) - outer >= right) return;
    bool steep = fabsf(y1 - y0) > fabsf(x1 - x0);
    float a = steep ? y0 : x0, b = steep ? x0 : y0;
    float end = steep ? y1 : x1, last = steep ? x1 : y1;
    uint32_t ca = color, cb = taper ? color1 : color;
    float ra = r0, rb = r1;
    if (end < a) {
        float tmp = end; end = a; a = tmp;
        tmp = last; last = b; b = tmp;
        tmp = ra; ra = rb; rb = tmp;
        uint32_t ct = ca; ca = cb; cb = ct;
    }
    float dx = end - a, dy = last - b;
    float slope = dx > 0 ? dy / dx : 0;
    float normal = 1.f / sqrtf(1.f + slope * slope), span = outer / normal;
    float length2 = dx + dy * slope;  // the segment's length along "along" below
    int start = fmaxf(steep ? top : left, ceilf(a - outer));
    int stop = fminf((steep ? bottom : right) - 1, floorf(end + outer));
    for (int i = start; i <= stop; i++) {
        float centre = b + (i - a) * slope;
        int lo = fmaxf(steep ? left : top, ceilf(centre - span));
        int hi = fminf((steep ? right : bottom) - 1, floorf(centre + span));
        bool near_cap = i < a + outer || i > end - outer;
        // A tapered line's width and colour, taken once per column at the line's centre:
        // they change slowly along it, so that is close enough and keeps the inner loop cheap.
        float o = outer, in = inner, inv_o = 1.f / outer;
        uint32_t c0 = ca;
        if (taper) {
            float t = length2 > 0 ? fminf(1.f, fmaxf(0.f, (i - a) * (1 + slope * slope) / length2)) : 0;
            float r = ra + (rb - ra) * t;
            o = r + 0.5f;
            in = g_stroke_soft ? 0 : fmaxf(0, r - 0.5f);
            inv_o = 1.f / o;
            c0 = mixColour(ca, cb, (int)(t * 256));
            if (!near_cap) {  // only the rows the narrower stroke covers
                float sp = o / normal;
                lo = fmaxf(lo, ceilf(centre - sp));
                hi = fminf(hi, floorf(centre + sp));
            }
        }
        for (int j = lo; j <= hi; j++) {
            float offset = j - centre;
            float distance = fabsf(offset) * normal;
            if (near_cap) {
                float along = (i - a) + (j - b) * slope;
                bool first = along <= 0;
                if (first || along >= length2) {
                    float du = i - (first ? a : end), dv = j - (first ? b : last);
                    float d2 = du * du + dv * dv;
                    float ro = taper ? (first ? ra : rb) + 0.5f : o;  // each end's own cap
                    if (d2 >= ro * ro) continue;
                    distance = d2 <= in * in ? 0 : sqrtf(d2);
                    if (taper) {
                        uint32_t ce = first ? ca : cb;
                        float k = 1 - distance / ro;
                        float coverage = g_stroke_soft ? k * k * (3 - 2 * k) : ro - distance;
                        if (coverage <= 0) continue;
                        addPixel(steep ? j : i, steep ? i : j, coverage >= 1 ? ce : blend(0, ce, (int)(255 * coverage)));
                        continue;
                    }
                } else if (distance >= o) {
                    continue;
                }
            }
            float coverage = o - distance;
            if (g_stroke_soft) {  // smoothstep: full near the line, easing out to nothing at the edge
                float k = 1 - distance * inv_o;
                coverage = k * k * (3 - 2 * k);
            }
            if (coverage <= 0) continue;
            uint32_t c = coverage >= 1 ? c0 : blend(0, c0, (int)(255 * coverage));
            addPixel(steep ? j : i, steep ? i : j, c);
        }
    }
}

void gfxLineLight(float x0, float y0, float x1, float y1, int thick, uint32_t color)
{
    strokeLight(x0, y0, x1, y1, thick, color, 0, 0, 0, g_h, 0, g_w);
}

static const GfxLightLine *g_lines;
static int g_line_count;
static bool g_lines_by_column;

static void lightLinesPart(int part, int parts)
{
    int top = 0, bottom = g_h, left = 0, right = g_w;
    if (g_lines_by_column) left = g_w * part / parts, right = g_w * (part + 1) / parts;
    else top = g_h * part / parts, bottom = g_h * (part + 1) / parts;
    for (int i = 0; i < g_line_count; i++) {
        const GfxLightLine *l = &g_lines[i];
        strokeLight(l->x0, l->y0, l->x1, l->y1, l->width, l->color, l->width1, l->color1, top, bottom, left, right);
    }
}

// The screen is split into bands along whichever side the lines spread across more, so a
// wide, flat drawing (a waveform) still shares the work out evenly between the threads.
void gfxLightLines(const GfxLightLine *lines, int count)
{
    if (count <= 0) return;
    float x_min = 1e9f, x_max = -1e9f, y_min = 1e9f, y_max = -1e9f;
    for (int i = 0; i < count; i++) {
        x_min = fminf(x_min, fminf(lines[i].x0, lines[i].x1));
        x_max = fmaxf(x_max, fmaxf(lines[i].x0, lines[i].x1));
        y_min = fminf(y_min, fminf(lines[i].y0, lines[i].y1));
        y_max = fmaxf(y_max, fmaxf(lines[i].y0, lines[i].y1));
    }
    g_lines = lines;
    g_line_count = count;
    g_lines_by_column = x_max - x_min > y_max - y_min;
    runParts(lightLinesPart);
}

void gfxGlowLines(const GfxLightLine *lines, int count)
{
    g_stroke_soft = true;
    gfxLightLines(lines, count);
    g_stroke_soft = false;
}

// ---- many polygons. The screen is cut into strips that the threads take in turn; each paints
// its strip's background, then every polygon's rows in it (so the strip is still in the cache).
// A polygon's edges add their signed area to a row of cells, and the running total across the
// row is the share of each pixel it covers: exact smooth edges, at a cost near its own area.
#define STRIP_ROWS 48
#define POLY_W 1024  // the widest polygon, in real pixels
static struct {
    const GfxPoint *pts;
    const GfxPoly *polys;
    struct PolyBox { float x0, y0, x1, y1; int first; } *box;
    int count, cap, next;
    uint32_t back;
} g_poly;
static float g_cells[GFX_HELPERS + 1][STRIP_ROWS][POLY_W + 4];

static void polyEdge(float cells[][POLY_W + 4], int *lo, int *hi, float x0, float y0, float x1, float y1, int rows, float w)
{
    if (y0 == y1) return;
    float dir = 1;
    if (y1 < y0) {
        float t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
        dir = -1;
    }
    if (y1 <= 0 || y0 >= rows) return;
    float slope = (x1 - x0) / (y1 - y0), x = x0;
    if (y0 < 0) x -= y0 * slope, y0 = 0;
    if (y1 > rows) y1 = rows;
    for (int y = (int)y0; y < rows && y < y1; y++) {
        float dy = fminf(y + 1, y1) - fmaxf(y, y0), xn = x + slope * dy, d = dy * dir;
        float a = fminf(w, fmaxf(0, fminf(x, xn))), b = fminf(w, fmaxf(0, fmaxf(x, xn)));
        x = xn;
        float *c = cells[y];
        int i = (int)a, e = (int)ceilf(b);
        if (i < lo[y]) lo[y] = i;
        if (e <= i + 1) {
            float m = d * (0.5f * (a + b) - i);
            c[i] += d - m, c[i + 1] += m;
            if (i + 1 > hi[y]) hi[y] = i + 1;
            continue;
        }
        float s = 1 / (b - a), af = a - i, bf = b - e + 1, first = 0.5f * s * (1 - af) * (1 - af), last = 0.5f * s * bf * bf;
        c[i] += d * first;
        if (e == i + 2) c[i + 1] += d * (1 - first - last);
        else {
            float second = s * (1.5f - af);
            c[i + 1] += d * (second - first);
            for (int k = i + 2; k < e - 1; k++) c[k] += d * s;
            c[e - 1] += d * (1 - (second + (e - i - 3) * s) - last);
        }
        c[e] += d * last;
        if (e > hi[y]) hi[y] = e;
    }
}

// Where a pixel is on a bump-mapped sheet, and the light there.
static inline void bumpAt(const GfxBump *b, float x, float y, float *u, float *v)
{
    float dx = x - b->x, dy = y - b->y, s = (dx * b->ca + dy * b->sa) * b->ilen;
    s = s < -1 ? -1 : s > 1 ? 1 : s;
    float m = (dy * b->ca - dx * b->sa - b->curl * (s * s - 0.3f)) * b->iw * b->iwidth[(int)((s + 1) * 32)];
    float w = b->v0 + (m - b->m0) * b->k;
    *u = s, *v = w < b->v0 ? b->v0 : w > b->v1 ? b->v1 : w;
}

// One row of one, over the pixels lo..hi. Worked out every 16 pixels and even in between.
static void bumpRow(uint32_t *row, float *c, int lo, int hi, int end, int left, float y, const GfxBump *b, const uint32_t *ramp)
{
    const float px = 1 / g_s, half = b->size * 32768.f;
    const int top = b->size - 1, size = b->size;
    const int su = (int)(b->su * 256), sv = (int)(b->sv * 256);
    float sum = 0, u0, v0, u1, v1;
    int a = 0;
    y *= px;
    bumpAt(b, (left + lo + 0.5f) * px, y, &u0, &v0);
    for (int x = lo; x <= hi; u0 = u1, v0 = v1) {
        int n = hi - x + 1 < 16 ? hi - x + 1 : 16;
        bumpAt(b, (left + x + n + 0.5f) * px, y, &u1, &v1);
        float each = 1.f / n;
        int u = (int)((u0 + 1) * half), v = (int)((v0 + 1) * half), l = (int)((b->l0 + b->l1 * (v0 - b->v0)) * 65536);
        int du = (int)((u1 - u0) * half * each), dv = (int)((v1 - v0) * half * each), dl = (int)(b->l1 * (v1 - v0) * 65536 * each);
        for (int e = x + n; x < e; x++, u += du, v += dv, l += dl) {
            if (c[x] != 0) {
                sum += c[x];
                c[x] = 0;
                a = (int)(fabsf(sum) * 255.f + 0.5f);
            }
            if (x >= end || a <= 0) continue;
            int i = u >> 16, j = v >> 16;
            const GfxSlope *t = &b->map[(i > top ? top : i) * size + (j > top ? top : j)];
            int k = (l + (t->su * su + t->sv * sv) * 4 + t->tint * 65536) >> 16;  // (a slope of 64 is one)
            uint32_t color = ramp[k < 0 ? 0 : k >= GFX_RAMP ? GFX_RAMP - 1 : k];
            row[x] = a >= 255 ? color : blend(row[x], color, a);
        }
    }
}

static void polysPart(int part, int parts)
{
    (void)parts;
    float (*cells)[POLY_W + 4] = g_cells[part];
    int strips = (g_h + STRIP_ROWS - 1) / STRIP_ROWS, strip;
    while ((strip = __atomic_fetch_add(&g_poly.next, 1, __ATOMIC_RELAXED)) < strips) {
        int top = strip * STRIP_ROWS, rows = g_h - top < STRIP_ROWS ? g_h - top : STRIP_ROWS;
        fillRows(0, top, g_w, top + rows, g_poly.back, 255);
        for (int n = 0; n < g_poly.count; n++) {
            const struct PolyBox *b = &g_poly.box[n];
            if (b->y1 <= top || b->y0 >= top + rows) continue;
            int left = b->x0 < 0 ? 0 : (int)b->x0, right = b->x1 > g_w ? g_w : (int)ceilf(b->x1);
            if (right - left > POLY_W) right = left + POLY_W;
            if (right <= left) continue;
            int ra = b->y0 > top ? (int)b->y0 - top : 0, rb = b->y1 < top + rows ? (int)ceilf(b->y1) - top : rows;
            int lo[STRIP_ROWS], hi[STRIP_ROWS];
            for (int y = ra; y < rb; y++) lo[y] = POLY_W, hi[y] = -1;
            const GfxPoint *p = g_poly.pts + b->first;
            int count = g_poly.polys[n].count;
            const GfxPoint *q = &p[count - 1];
            for (int k = 0; k < count; q = &p[k++])
                polyEdge(cells, lo, hi, q->x * g_s - left, q->y * g_s - top, p[k].x * g_s - left, p[k].y * g_s - top, rows,
                         right - left);
            uint32_t color = g_poly.polys[n].color;
            for (int y = ra; y < rb; y++) {
                uint32_t *row = g_canvas + (size_t)(top + y) * g_w + left;
                float sum = 0, *c = cells[y];
                int a = 0, end = right - left;
                if (g_poly.polys[n].bump) {
                    if (hi[y] >= lo[y])
                        bumpRow(row, c, lo[y], hi[y], end, left, top + y + 0.5f, g_poly.polys[n].bump, g_poly.polys[n].ramp);
                    continue;
                }
                for (int x = lo[y]; x <= hi[y]; x++) {
                    if (c[x] != 0) {  // (it only changes at the edges)
                        sum += c[x];
                        c[x] = 0;
                        a = (int)(fabsf(sum) * 255.f + 0.5f);
                    }
                    if (x >= end || a <= 0) continue;
                    row[x] = a >= 255 ? color : blend(row[x], color, a);
                }
            }
        }
    }
}

void gfxPolys(uint32_t back, const GfxPoint *points, const GfxPoly *polys, int count)
{
    if (count > g_poly.cap) {
        void *bigger = realloc(g_poly.box, (size_t)count * 2 * sizeof *g_poly.box);
        if (bigger) g_poly.box = bigger, g_poly.cap = count * 2;
        else count = g_poly.cap;
    }
    int first = 0;
    for (int n = 0; n < count; n++) {
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (int k = first; k < first + polys[n].count; k++) {
            x0 = fminf(x0, points[k].x), x1 = fmaxf(x1, points[k].x);
            y0 = fminf(y0, points[k].y), y1 = fmaxf(y1, points[k].y);
        }
        g_poly.box[n] = (struct PolyBox){x0 * g_s, y0 * g_s, x1 * g_s, y1 * g_s, first};
        first += polys[n].count;
    }
    g_poly.pts = points, g_poly.polys = polys, g_poly.count = count, g_poly.back = back, g_poly.next = 0;
    runParts(polysPart);
}

static struct {
    float cx, cy, rx, ry;
    int left, right, top, bottom;
    uint32_t ramp[256];
} g_glow;

static void glowRows(int y0, int y1)
{
    float inv_rx = 1.f / g_glow.rx;
    for (int y = y0; y < y1; y++) {
        float dy = (y - g_glow.cy) / g_glow.ry, base = 1.f - dy * dy;
        if (base <= 0) continue;
        // Only the columns inside the ellipse on this row.
        float half = sqrtf(base) * g_glow.rx;
        int left = fmaxf(g_glow.left, ceilf(g_glow.cx - half)), right = fminf(g_glow.right, floorf(g_glow.cx + half));
        for (int x = left; x <= right; x++) {
            float dx = (x - g_glow.cx) * inv_rx;
            int intensity = (int)(255.f * (base - dx * dx));
            if (intensity > 0) addPixel(x, y, g_glow.ramp[intensity > 255 ? 255 : intensity]);
        }
    }
}

static void glowPart(int part, int parts)
{
    int rows = g_glow.bottom - g_glow.top + 1;
    glowRows(g_glow.top + rows * part / parts, g_glow.top + rows * (part + 1) / parts);
}

void gfxGlow(float cx, float cy, float rx, float ry, uint32_t color)
{
    g_glow.cx = cx * g_s - 0.5f;
    g_glow.cy = cy * g_s - 0.5f;
    g_glow.rx = rx * g_s;
    g_glow.ry = ry * g_s;
    if (g_glow.rx < 1 || g_glow.ry < 1) return;
    for (int i = 0; i < 256; i++) g_glow.ramp[i] = blend(0, color, i * i / 255);
    g_glow.left = fmaxf(0, ceilf(g_glow.cx - g_glow.rx));
    g_glow.right = fminf(g_w - 1, floorf(g_glow.cx + g_glow.rx));
    g_glow.top = fmaxf(0, ceilf(g_glow.cy - g_glow.ry));
    g_glow.bottom = fminf(g_h - 1, floorf(g_glow.cy + g_glow.ry));
    if (g_glow.left > g_glow.right || g_glow.top > g_glow.bottom) return;
    // Big glows are shared out between the helper threads.
    if ((float)(g_glow.right - g_glow.left) * (g_glow.bottom - g_glow.top) >= 40000) runParts(glowPart);
    else glowRows(g_glow.top, g_glow.bottom + 1);
}

static int g_fade_keep;
static void fadePart(int part, int parts)
{
    int keep = g_fade_keep;
    size_t n = (size_t)g_w * g_h;
    size_t i = n * part / parts, end = n * (part + 1) / parts;
    uint8x16_t multiplier = vdupq_n_u8((uint8_t)keep);
    uint8x16_t alpha = vreinterpretq_u8_u32(vdupq_n_u32(0xff000000u));
    for (; i + 4 <= end; i += 4) {
        uint8x16_t pixels = vreinterpretq_u8_u32(vld1q_u32(g_canvas + i));
        uint16x8_t lo = vmull_u8(vget_low_u8(pixels), vget_low_u8(multiplier));
        uint16x8_t hi = vmull_high_u8(pixels, multiplier);
        uint8x16_t dimmed = vcombine_u8(vshrn_n_u16(lo, 8), vshrn_n_u16(hi, 8));
        vst1q_u32(g_canvas + i, vreinterpretq_u32_u8(vorrq_u8(dimmed, alpha)));
    }
    for (; i < end; i++) {
        uint32_t p = g_canvas[i];
        uint32_t rb = ((p & 0x00ff00ffu) * (uint32_t)keep >> 8) & 0x00ff00ffu;
        uint32_t g = ((p & 0x0000ff00u) * (uint32_t)keep >> 8) & 0x0000ff00u;
        g_canvas[i] = 0xff000000u | rb | g;
    }
}

void gfxFade(int keep)
{
    if (keep >= 256) return;
    g_fade_keep = keep;
    runParts(fadePart);
}

// ---------------------------------------------------------------- text sprites

// One pass of a box blur, radius r, along rows (step 1) or columns (step w).
static void boxBlur(const uint8_t *src, uint8_t *dst, int w, int h, int r, bool rows)
{
    int n = rows ? h : w, len = rows ? w : h, step = rows ? 1 : w, line = rows ? w : 1;
    int div = 2 * r + 1;
    for (int k = 0; k < n; k++) {
        const uint8_t *s = src + (size_t)k * line;
        uint8_t *d = dst + (size_t)k * line;
        int sum = 0;
        for (int i = -r; i <= r; i++) sum += (i >= 0 && i < len) ? s[(size_t)i * step] : 0;
        for (int i = 0; i < len; i++) {
            d[(size_t)i * step] = (uint8_t)(sum / div);
            int out = i - r, in = i + r + 1;
            if (out >= 0) sum -= s[(size_t)out * step];
            if (in < len) sum += s[(size_t)in * step];
        }
    }
}

// A shadow from coverage a: moved down dy, blurred twice (close to a gaussian), then thickened.
static void spriteShadow(const uint8_t *a, uint8_t *sh, uint8_t *tmp, int w, int h, int r, int dy)
{
    memcpy(tmp + (size_t)dy * w, a, (size_t)w * (h - dy));
    memset(tmp, 0, (size_t)w * dy);
    boxBlur(tmp, sh, w, h, r, true);
    boxBlur(sh, tmp, w, h, r, false);
    boxBlur(tmp, sh, w, h, r, true);
    boxBlur(sh, tmp, w, h, r, false);
    for (size_t i = 0; i < (size_t)w * h; i++) sh[i] = tmp[i] * 2 > 255 ? 255 : tmp[i] * 2;
}

void gfxTextSpriteFree(GfxTextSprite *t)
{
    free(t->a);
    free(t->sh);
    memset(t, 0, sizeof *t);
}

bool gfxTextSpriteMake(GfxTextSprite *t, int px, int font, const char *s)
{
    gfxTextSpriteFree(t);
    if (!s) return false;
    int rpx = PX(px), r = rpx / 9 > 2 ? rpx / 9 : 2, pad = 3 * r;
    int w = widthReal(rpx, font, s, NULL) + 2 * pad, h = rpx * 4 / 3 + 2 * pad;
    uint8_t *a = calloc((size_t)w * h, 1), *sh = calloc((size_t)w * h, 1), *tmp = malloc((size_t)w * h);
    if (!a || !sh || !tmp) {
        free(a), free(sh), free(tmp);
        return false;
    }
    int x = pad, base = pad + ascentReal(font, rpx);
    while (*s) {
        Glyph *g = glyph(font, rpx, utf8Next(&s));
        if (!g) continue;
        for (int j = 0; j < g->h; j++) {
            int yy = base + g->yoff + j;
            if (yy < 0 || yy >= h) continue;
            for (int i = 0; i < g->w; i++) {
                int xx = x + g->xoff + i;
                uint8_t c = g->bitmap[(size_t)j * g->w + i];
                if (xx >= 0 && xx < w && c > a[(size_t)yy * w + xx]) a[(size_t)yy * w + xx] = c;
            }
        }
        x += g->advance;
    }
    spriteShadow(a, sh, tmp, w, h, r, r / 2);
    free(tmp);
    *t = (GfxTextSprite){w, h, pad, g_s, a, sh};
    return true;
}

bool gfxPolySpriteMake(GfxTextSprite *t, const float *px, const float *py, int n, float bw, float bh)
{
    gfxTextSpriteFree(t);
    int bwr = P(bw), bhr = P(bh), r = (bwr > bhr ? bwr : bhr) / 6 > 2 ? (bwr > bhr ? bwr : bhr) / 6 : 2, pad = 3 * r;
    int w = bwr + 2 * pad, h = bhr + 2 * pad;
    uint8_t *a = calloc((size_t)w * h, 1), *sh = calloc((size_t)w * h, 1), *tmp = malloc((size_t)w * h);
    if (!a || !sh || !tmp || n < 3) {
        free(a), free(sh), free(tmp);
        return false;
    }
    // Coverage from 4 x 4 samples in each pixel, inside by the even-odd rule.
    for (int j = 0; j < bhr; j++)
        for (int i = 0; i < bwr; i++) {
            int in = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float x = (i + (sx + 0.5f) / 4) / g_s, y = (j + (sy + 0.5f) / 4) / g_s;
                    bool odd = false;
                    for (int k = 0, l = n - 1; k < n; l = k++)
                        if ((py[k] > y) != (py[l] > y) && x < (px[l] - px[k]) * (y - py[k]) / (py[l] - py[k]) + px[k]) odd = !odd;
                    in += odd;
                }
            a[(size_t)(j + pad) * w + i + pad] = (uint8_t)(in * 255 / 16);
        }
    spriteShadow(a, sh, tmp, w, h, r, 0);
    free(tmp);
    *t = (GfxTextSprite){w, h, pad, g_s, a, sh};
    return true;
}

// ---------------------------------------------------------------- patches

typedef struct { int x, y, w, h, cw, ch; size_t off; } Patch;
#define PATCH_MAX 64
static Patch g_patch[PATCH_MAX];
static int g_patch_n;
static uint32_t *g_patch_buf;
static size_t g_patch_cap, g_patch_used;

void gfxPatchBegin(void) { g_patch_on = true; }
void gfxPatchEnd(void) { g_patch_on = false; }
void gfxPatchDrop(void) { g_patch_n = 0, g_patch_used = 0; }

// Canvas rows y0..y1 of patch p, into it.
static void patchCopyRows(const Patch *p, int y0, int y1)
{
    if (y0 < p->y) y0 = p->y;
    if (y1 > p->y + p->h) y1 = p->y + p->h;
    for (int y = y0; y < y1; y++)
        memcpy(g_patch_buf + p->off + (size_t)(y - p->y) * p->w, g_canvas + (size_t)y * g_w + p->x, (size_t)p->w * 4);
}

// Room for real pixels X..X+W, Y..Y+H (clipped to the canvas), not yet copied.
static Patch *patchReserve(int X, int Y, int W, int H)
{
    if (!g_patch_on || g_patch_n >= PATCH_MAX) return NULL;
    if (X < 0) W += X, X = 0;
    if (Y < 0) H += Y, Y = 0;
    if (X + W > g_w) W = g_w - X;
    if (Y + H > g_h) H = g_h - Y;
    if (W <= 0 || H <= 0) return NULL;
    size_t need = g_patch_used + (size_t)W * H;
    if (need > g_patch_cap) {
        size_t cap = need + need / 2;
        uint32_t *nb = realloc(g_patch_buf, cap * 4);
        if (!nb) return NULL;
        g_patch_buf = nb, g_patch_cap = cap;
    }
    Patch *p = &g_patch[g_patch_n++];
    *p = (Patch){X, Y, W, H, g_w, g_h, g_patch_used};
    g_patch_used = need;
    return p;
}

static void patchSaveReal(int X, int Y, int W, int H)
{
    Patch *p = patchReserve(X, Y, W, H);
    if (p) patchCopyRows(p, p->y, p->y + p->h);
}

void gfxPatchSave(int x, int y, int w, int h) { patchSaveReal(P(x), P(y), PX(w) + 2, PX(h) + 2); }

// Each helper puts back its own band of canvas rows, newest patch first (overlaps come out right).
static void patchRestorePart(int part, int parts)
{
    int y0 = g_h * part / parts, y1 = g_h * (part + 1) / parts;
    for (int i = g_patch_n - 1; i >= 0; i--) {
        const Patch *p = &g_patch[i];
        if (p->cw != g_w || p->ch != g_h) continue;  // the canvas changed size
        int a = y0 > p->y ? y0 : p->y, b = y1 < p->y + p->h ? y1 : p->y + p->h;
        for (int y = a; y < b; y++)
            memcpy(g_canvas + (size_t)y * g_w + p->x, g_patch_buf + p->off + (size_t)(y - p->y) * p->w, (size_t)p->w * 4);
    }
}

void gfxPatchRestore(void)
{
    if (g_patch_n) runParts(patchRestorePart);
    gfxPatchDrop();
}

// ---------------------------------------------------------------- text sprite drawing

// A sprite's rows j0..j1; big sprites are shared between the helper threads (lyrics at 4K
// were costing about 10 ms a frame on one core).
static struct {
    const GfxTextSprite *t;
    int X, Y, alpha, sa;
    uint32_t color;
    const Patch *patch;  // where to keep what the sprite covers, or NULL
} g_spr;

static void sprRows(int j0, int j1)
{
    const GfxTextSprite *t = g_spr.t;
    int X = g_spr.X, Y = g_spr.Y, alpha = g_spr.alpha, sa = g_spr.sa;
    uint32_t color = g_spr.color;
    if (g_spr.patch) patchCopyRows(g_spr.patch, Y + j0, Y + j1);
    int i0 = X < 0 ? -X : 0, i1 = X + t->w > g_w ? g_w - X : t->w;
    for (int j = j0; j < j1; j++) {
        int yy = Y + j;
        if (yy < 0 || yy >= g_h) continue;
        uint32_t *row = g_canvas + (size_t)yy * g_w + X;
        const uint8_t *ca = t->a + (size_t)j * t->w, *cs = t->sh + (size_t)j * t->w;
        int i = i0;
        // Eight pixels at a time: darken by the shadow, then mix in the text colour.
        uint16x8_t va = vdupq_n_u16((uint16_t)alpha), vs = vdupq_n_u16((uint16_t)sa);
        uint8x8_t cb = vdup_n_u8(color & 255), cg = vdup_n_u8((color >> 8) & 255), cr = vdup_n_u8((color >> 16) & 255);
        uint8x8_t full = vdup_n_u8(255);
        for (; i + 8 <= i1; i += 8) {
            uint8x8_t c8 = vld1_u8(ca + i), s8 = vld1_u8(cs + i);
            if (!vmaxv_u8(vorr_u8(c8, s8))) continue;
            uint8x8_t sk = vshrn_n_u16(vmulq_u16(vmovl_u8(s8), vs), 8);  // shadow strength
            uint8x8_t ck = vshrn_n_u16(vmulq_u16(vmovl_u8(c8), va), 8);  // text coverage
            uint8x8_t keep = vsub_u8(full, sk), back = vsub_u8(full, ck);
            uint8x8x4_t px = vld4_u8((const uint8_t *)(row + i));
            for (int ch = 0; ch < 3; ch++) {
                uint8x8_t d = vrshrn_n_u16(vmull_u8(px.val[ch], keep), 8);
                uint8x8_t col = ch == 0 ? cb : ch == 1 ? cg : cr;
                px.val[ch] = vrshrn_n_u16(vmlal_u8(vmull_u8(col, ck), d, back), 8);
            }
            px.val[3] = full;
            vst4_u8((uint8_t *)(row + i), px);
        }
        for (; i < i1; i++) {
            int c = ca[i], s = cs[i];
            if (!(c | s)) continue;
            uint32_t d = row[i];
            if (s) d = blend(d, 0xff000000u, (s * sa + 127) >> 8);
            if (c) d = blend(d, color, (c * alpha + 127) >> 8);
            row[i] = d;
        }
    }
}

static void sprPart(int part, int parts) { sprRows(g_spr.t->h * part / parts, g_spr.t->h * (part + 1) / parts); }

void gfxTextSpriteDraw(const GfxTextSprite *t, int x, int y, uint32_t color, int alpha, int shadow)
{
    if (!t->a || alpha <= 0) return;
    if (alpha > 255) alpha = 255;
    int X = P(x) - t->pad, Y = P(y) - t->pad;
    // (+1: 255 * 256 >> 8 stays 255)
    g_spr = (typeof(g_spr)){t, X, Y, alpha + (alpha >> 7), shadow * alpha / 255 + (shadow * alpha / 255 >> 7), color,
                            patchReserve(X, Y, t->w, t->h)};
    if ((size_t)t->w * t->h >= 40000) runParts(sprPart);
    else sprRows(0, t->h);
}
