// Colour themes: the accent colours (and a few backgrounds) used across the UI.
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t bg, panel, sel, text, dim, err;
    uint32_t accent;       // highlights, switches, progress, chosen pills
    uint32_t accent_dark;  // selected rows
    uint32_t accent_mid;   // selected sidebar entry
    uint32_t on_accent;    // text and icons drawn on top of the accent
    uint32_t chosen_dim_bg, chosen_dim_fg;  // a chosen pill while its setting is off
    uint32_t accent2;      // second colour (Neon's cyan); the accent elsewhere
} ThemeColours;

extern ThemeColours g_theme;

enum { THEME_TEAL, THEME_BLUE, THEME_PURPLE, THEME_PINK, THEME_RED, THEME_ORANGE, THEME_GOLD, THEME_GREEN,
       THEME_NEON, THEME_RAINBOW, THEME_SUNSET, THEME_OCEAN, THEME_AURORA, THEME_FIRE, THEME_MATRIX, THEME_GALAXY,
       THEME_MONO, THEME_ALBUM, THEME_COUNT };
// Saved theme numbers must keep their meaning: only ever add new themes at the end.

const char *themeName(int t);
int themeGet(void);
void themeSet(int t);   // out of range: Blue (the default)
void themeFrame(void);  // once per frame, before drawing: animates Rainbow (and eases Album art)
// Album art theme: the playing track's cover colour (0: none, keeps the last one).
void themeSetArt(uint32_t rgb);
// Colour of visualiser bar b of bands; tint is the cover's colour.
uint32_t themeBarColour(uint32_t tint, int b, int bands);
// Draws theme t's swatch: a filled circle of radius r at (cx, cy).
void themeDrawSwatch(int t, int cx, int cy, int r);
uint32_t themeMix(uint32_t a, uint32_t b, int t);  // t 0..255 from a to b
