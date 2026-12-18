// When things were last played (from TIDAL's "Recently played"), and sorting of lists.
#pragma once
#include <stdbool.h>

#include "tidal.h"

typedef enum {
    SORT_ORDER,     // as TIDAL listed it
    SORT_PLAYED,    // last played here, newest first
    SORT_ADDED,     // date added, newest first
    SORT_UPDATED,   // playlists: last changed, newest first
    SORT_TITLE,     // A-Z
    SORT_ARTIST,    // A-Z, then album, then TIDAL order
    SORT_ALBUM,     // A-Z, then TIDAL order
    SORT_DURATION,  // shortest first
    SORT_RELEASED,  // newest first
    SORT_POPULAR,   // TIDAL's popularity, most popular first
    SORT_KEYS
} SortKey;

void historyClear(void);
void historyAtLeast(const char *id, long long t);  // played at t, unless known later
long long historyGet(const char *id);

// Sorts in place; reversed flips the key's own direction.
void sortItems(Item *items, int n, SortKey key, bool reversed);
