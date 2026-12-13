// Lyrics of the track playing: fetched on their own thread, parsed into timed lines.
#pragma once
#include <stdbool.h>

typedef enum { LYR_NONE, LYR_LOADING, LYR_READY, LYR_MISSING, LYR_ERROR } LyricsState;

typedef struct {
    double t;    // start, seconds (-1 for plain lyrics)
    char *text;  // "" for a pause
} LyricLine;

void lyricsInit(void);
void lyricsExit(void);
// Asks for this track's lyrics (does nothing if they are already here or on the way).
void lyricsWant(const char *track_id);
// Locks the lyrics for reading: state, lines and whether they are timed. Call lyricsRelease after.
LyricsState lyricsLock(const char *track_id, const LyricLine **lines, int *count, bool *synced);
void lyricsRelease(void);
