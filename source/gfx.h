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
void gfxExit(void);
void gfxBeginFrame(void);
// true: draw at 1920x1080 for now (much faster at 4K; the screen scales it up), false: back to
// full size. Reopens the framebuffer, so the canvas starts black; call between frames.
void gfxSetLowRes(bool low);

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
void gfxEndFrame(void);  // presents and hands the frame to the harness

// Real pixels per layout pixel (3 at 4K, 1.5 at 1080p, 1 at 720p), and the canvas size.
float gfxScale(void);
int gfxCanvasW(void);
int gfxCanvasH(void);

void gfxClear(uint32_t color);
void gfxRect(int x, int y, int w, int h, uint32_t color);
void gfxRectAlpha(int x, int y, int w, int h, uint32_t color, int alpha);
void gfxRoundRect(int x, int y, int w, int h, int r, uint32_t color);

void gfxTri(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color);
// Same, with fractional layout coordinates (for icons that must sit exactly centred).
void gfxTriF(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t color);
void gfxRectF(float x, float y, float w, float h, uint32_t color);
void gfxCircle(int cx, int cy, int r, uint32_t color);
// A solid line thick layout px wide, with round-ish ends.
void gfxLine(float x0, float y0, float x1, float y1, float thick, uint32_t color);
// Vertical gradient fill from top colour to bottom colour.
void gfxGradient(int x, int y, int w, int h, uint32_t top, uint32_t bottom);

// Text: y is the top of the line box. Returns the width drawn.
int gfxText(int x, int y, int px, int font, uint32_t color, const char *utf8);
// Same, cut with "..." to fit max_w.
int gfxTextFit(int x, int y, int px, int font, uint32_t color, const char *utf8, int max_w);
int gfxTextWidth(int px, int font, const char *utf8);
// Text whose capital letters sit centred in the box from y to y+h, starting at x.
int gfxTextV(int x, int y, int h, int px, int font, uint32_t color, const char *utf8);
// Text centred both ways in the box.
int gfxTextC(int x, int y, int w, int h, int px, int font, uint32_t color, const char *utf8);

// Draws an RGBA image (R low byte, as decoded by stb_image) scaled to w x h.
void gfxImage(int x, int y, int w, int h, const uint8_t *rgba, int iw, int ih);

// Draws a small RGB picture (RGB() values, w x h) smoothly (bilinear) scaled to the rectangle.
void gfxImageSmooth(int x, int y, int w, int h, const uint32_t *px, int iw, int ih);

// Light on dark (each channel keeps the brighter value): a line thick px wide, a filled dot.
void gfxLineLight(float x0, float y0, float x1, float y1, int thick, uint32_t color);
void gfxDotLight(int cx, int cy, int r, uint32_t color);
// Darkens the whole canvas: each channel times keep/256 (for trails).
void gfxFade(int keep);
