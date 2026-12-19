// CPU drawing shown through libnx's framebuffer.
// Layout coordinates are always 1280x720 ("layout pixels"). Underneath, the canvas is
// the largest size the console accepts (3840x2160, else 1920x1080, else 1280x720), and
// every shape, glyph and image is drawn at that real resolution, not scaled up.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SCREEN_W 1280
#define SCREEN_H 720

// Framebuffer pixels are RGBA8888 in memory: R in the low byte.
#define RGB(r, g, b) (0xff000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

enum { FONT_REGULAR = 0, FONT_BOLD = 1 };

bool gfxInit(void);
// The typeface of all text: romfs:/fonts/<stem>_regular.ttf and _bold.ttf, or NULL for the built-in one.
void gfxSetFont(const char *stem);
void gfxExit(void);
void gfxBeginFrame(void);
// true: draw at 1920x1080 for now (much faster at 4K; the screen scales it up), false: back to
// full size. Reopens the framebuffer, so the canvas starts black; call between frames.
void gfxSetLowRes(bool low);
bool gfxDisplayPoll(void);  // reopens the screen after dock/undock or a TV resolution change; true if it did

// A saved copy of the whole canvas, for screens whose still parts cost a lot to draw at 4K.
// Restore returns false (and does nothing) unless a copy saved with this key and size exists.
bool gfxSnapshotRestore(uint64_t key);
void gfxSnapshotSave(uint64_t key);
void gfxSnapshotDrop(void);  // frees it (about 33 MB at 4K)
// Fades. PageCapture keeps the canvas as it is (the frame shown last); PageBlend mixes that copy
// back over the new frame with weight old 0..255 (towards black if the canvas size changed since).
void gfxPageCapture(void);
void gfxPageBlend(int old);
// A fading overlay: LayerBegin saves what is under the rectangle, draw the overlay inside it,
// then LayerEnd mixes the overlay in at alpha 0..255.
void gfxLayerBegin(int x, int y, int w, int h);
void gfxLayerEnd(int alpha);
// Load-in animations: AnimBegin keeps what is under the rectangle, draw the item inside it, then
// AnimEnd shows it part way in (t 0..1) in one of the styles. One may sit inside another.
enum { ANIM_OFF, ANIM_FADE, ANIM_RISE, ANIM_SLIDE, ANIM_ZOOM, ANIM_POP, ANIM_FLIP, ANIM_WIPE, ANIM_IRIS, ANIM_PIXELS,
       ANIM_BLINDS, ANIM_COUNT };
void gfxFadeRectX(int x, int y, int w, int h, uint32_t color, float strength);
typedef struct { int w, h, ox, oy; uint8_t *cov; } GfxMask;
bool gfxAAEndKeep(uint32_t color, GfxMask *m, int ax, int ay);
void gfxMaskDraw(const GfxMask *m, int ax, int ay, uint32_t color);
void gfxAnimBegin(int x, int y, int w, int h);
void gfxAnimEnd(int style, float t);
// The same for an item that looks the same from frame to frame while it comes in: key (not 0) stands
// for all that it shows. gfxAnimBeginKeep returns true when it has the item's picture from an earlier
// frame: then draw nothing before gfxAnimEndKeep. keep false: the picture just drawn isn't final yet.
bool gfxAnimBeginKeep(int x, int y, int w, int h, uint64_t key);
void gfxAnimEndKeep(int style, float t, bool keep);
// A cover part way in (t) on the item gfxAnimEndKeep has just drawn from its kept picture.
void gfxImageZoomOver(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih, float t);
// The same as those two round gfxImage with ANIM_ZOOM, in one quick pass.
void gfxImageZoom(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih, float t);
void gfxEndFrame(void);  // presents and hands the frame to the harness

// Real pixels per layout pixel (3 at 4K, 1.5 at 1080p, 1 at 720p), and the canvas size.
float gfxScale(void);
int gfxCanvasW(void);
int gfxCanvasH(void);

void gfxClear(uint32_t color);
// Fills in a slot's colour (slots 0-2) get a fixed, subtle grain (amount: +- tenths of a level, 0 off).
void gfxSetPanelNoise(int slot, uint32_t color, int amount);
void gfxRect(int x, int y, int w, int h, uint32_t color);
void gfxRectAlpha(int x, int y, int w, int h, uint32_t color, int alpha);
// Vertical fade of one colour, opacity a0 at the top to a1 at the bottom (0..255), per pixel row, dithered.
void gfxFadeRect(int x, int y, int w, int h, uint32_t color, float a0, float a1);
void gfxRoundRect(int x, int y, int w, int h, int r, uint32_t color);

void gfxTri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color);
// Same, with fractional layout coordinates (for icons that must sit exactly centred).
void gfxTriF(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t color);
void gfxRectF(float x, float y, float w, float h, uint32_t color);
void gfxCircle(int cx, int cy, int r, uint32_t color);
// Smooth icons: shapes drawn between gfxAABegin (the area they're in) and gfxAAEnd build one
// coverage mask, ignoring their colours (after gfxAAErase(true) they cut it instead); gfxAAEnd
// then paints the mask in color with smooth edges. Text isn't affected.
void gfxAABegin(int x, int y, int w, int h);
void gfxAAErase(bool on);
void gfxAAEnd(uint32_t color);
// A solid line thick layout px wide, with round-ish ends.
void gfxLine(float x0, float y0, float x1, float y1, float thick, uint32_t color);
// Vertical gradient fill from top colour to bottom colour.
void gfxGradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom);

// Text: y is the top of the line box. Returns the width drawn.
int gfxText(int x, int y, int px, int font, uint32_t color, const char *utf8);
// Same, cut with "..." to fit max_w.
int gfxTextFit(int x, int y, int px, int font, uint32_t color, const char *utf8, int max_w);
int gfxTextFitF(int x, float y, int px, int font, uint32_t color, const char *utf8, int max_w);  // y to the real pixel
int gfxTextWidth(int px, int font, const char *utf8);
// Text whose capital letters sit centred in the box from y to y+h, starting at x.
int gfxTextV(int x, int y, int h, int px, int font, uint32_t color, const char *utf8);
int gfxTextFitV(int x, int y, int h, int px, int font, uint32_t color, const char *utf8, int max_w);
// Text centred both ways in the box.
int gfxTextC(int x, int y, int w, int h, int px, int font, uint32_t color, const char *utf8);

// Draws an RGBA image (R low byte, as decoded by stb_image) scaled to w x h.
void gfxImage(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih);

// Draws a small RGB picture (RGB() values, w x h) smoothly (bilinear) scaled to the rectangle.
void gfxImageSmooth(int x, int y, int w, int h, const uint32_t *px, int iw, int ih);

// Light on dark (each channel keeps the brighter value): a line thick px wide, a filled dot.
// width is in logical pixels and may be fractional. A line that tapers sets width1 and color1
// for its (x1, y1) end and blends smoothly from one end to the other; width1 0 means the
// same all along. Chained tapered lines that share their ends' widths and colours join
// without a visible step.
typedef struct {
    float x0, y0, x1, y1;
    float width;
    uint32_t color;
    float width1;
    uint32_t color1;
} GfxLightLine;
void gfxLightLines(const GfxLightLine *lines, int count);
// The same lines as soft glows: full colour on the line, fading to nothing at width/2.
void gfxGlowLines(const GfxLightLine *lines, int count);
void gfxLineLight(float x0, float y0, float x1, float y1, int thick, uint32_t color);
void gfxGlow(float cx, float cy, float rx, float ry, uint32_t color);
void gfxDotLight(float cx, float cy, float r, uint32_t color);
// Many small filled polygons with smooth edges at once, in order, over the whole canvas painted
// back: shared between the threads, so thousands fit in a frame at 4K. Points are in layout
// pixels; each polygon has count of them, following on from the last one's. Outlines may be
// concave but shouldn't cross themselves.
typedef struct { float x, y; } GfxPoint;
// A polygon can be a piece of a bump-mapped sheet instead of one colour: the sheet lies along
// ca,sa from x,y, and a pixel's place on it is u (-1..1 along) and v (v0..v1 across). Its light is
// l0 + l1 * (v - v0), and the slopes there times su and sv; that picks from ramp.
#define GFX_RAMP 128
typedef struct { int8_t su, sv, tint, pad; } GfxSlope;
typedef struct {
    float x, y, ca, sa, ilen, curl;  // curl: how far the sheet bends sideways, times u * u - 0.3
    const float *iwidth;  // 1 / half its width at u, 65 of them, foot to tip
    float iw;             // and times this
    float m0, k, v0, v1;  // v = v0 + (across - m0) * k
    float l0, l1, su, sv; // in steps of the ramp
    const GfxSlope *map;  // size x size, u down, v across
    int size;             // a power of two
} GfxBump;
typedef struct { uint32_t color; int count; const GfxBump *bump; const uint32_t *ramp; } GfxPoly;
void gfxPolys(uint32_t back, const GfxPoint *points, const GfxPoly *polys, int count);
// Darkens the whole canvas: each channel times keep/256 (for trails).
void gfxFade(int keep);

// Text drawn once into a sprite with a soft shadow (blurred, a little below), then drawn
// many times at any opacity: for text over moving pictures. Remake it if gfxScale() changes.
typedef struct {
    int w, h, pad;
    float s;
    uint8_t *a, *sh;  // the text's coverage and its shadow's, w x h
} GfxTextSprite;
bool gfxTextSpriteMake(GfxTextSprite *t, int px, int font, const char *utf8);
// x, y: the text's top left, as for gfxText. alpha scales both; shadow (0-255) is its strength.
void gfxTextSpriteDraw(const GfxTextSprite *t, int x, int y, uint32_t color, int alpha, int shadow);
void gfxTextSpriteFree(GfxTextSprite *t);

// Patches: for pictures that build on the last frame (trails), what overlays covered.
// Between gfxPatchBegin and gfxPatchEnd, text sprites, layers and gfxPatchSave keep the pixels
// they draw over; gfxPatchRestore (next frame, before the picture is drawn) puts them back, so
// overlays don't smear into the trails. gfxPatchDrop forgets them.
void gfxPatchBegin(void);
void gfxPatchEnd(void);
void gfxPatchSave(int x, int y, int w, int h);
void gfxPatchRestore(void);
void gfxPatchDrop(void);
// The same for a filled polygon: points in layout pixels from the top left of a bw x bh box;
// draw it with gfxTextSpriteDraw at the box's top left. Its shadow is centred under it.
bool gfxPolySpriteMake(GfxTextSprite *t, const float *px, const float *py, int n, float bw, float bh);
