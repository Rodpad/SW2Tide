// Cover art: caches of thumbnails for lists and grids, and one large cover for
// the player. Downloads run on background threads with kept-open connections,
// and every picture is also kept on the SD card.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const uint8_t *rgba;  // RGBA, R in the low byte
    int w, h;
    uint32_t average;  // average colour as RGB() value
    uint32_t vivid;    // large covers: its most colourful colour (else the average)
} Art;

void artInit(void);
void artExit(void);
// Call once per frame before drawing (ages the cache, picks what to load next).
void artFrame(void);
// A grid-tile thumbnail for an image id; false while it loads.
bool artThumb(const char *cover, Art *out);
// A thumbnail for art drawn `units` layout px wide (small ones download smaller).
bool artThumbSized(const char *cover, int units, Art *out);
// Ask for art that is about to scroll into view; it loads after what is on screen.
void artPrefetch(const char *cover, int units);
// The large cover for the player; false while it loads.
bool artLarge(const char *cover, Art *out);
// Loads the next track's large cover early, so artLarge has it the moment it is asked for.
void artLargeNext(const char *cover);
