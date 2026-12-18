#include "sort.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <switch.h>

#include "harness.h"

#define SLOTS 8192  // power of two

typedef struct {
    char id[40];
    long long t;
} Entry;

static Entry g_tab[SLOTS];
static int g_used;
static Mutex g_lock;  // the worker adds TIDAL's history while the UI reads

static unsigned hashId(const char *s)
{
    unsigned h = 5381;
    while (*s) h = h * 33 + (unsigned char)*s++;
    return h;
}

static Entry *slot(const char *id, bool add)
{
    if (!id || !*id || strlen(id) >= sizeof g_tab[0].id) return NULL;
    for (unsigned i = hashId(id) & (SLOTS - 1), n = 0; n < SLOTS; i = (i + 1) & (SLOTS - 1), n++) {
        if (!g_tab[i].id[0]) {
            if (!add || g_used >= SLOTS * 3 / 4) return NULL;
            strcpy(g_tab[i].id, id);
            g_used++;
            return &g_tab[i];
        }
        if (strcmp(g_tab[i].id, id) == 0) return &g_tab[i];
    }
    return NULL;
}

void historyClear(void)
{
    mutexLock(&g_lock);
    memset(g_tab, 0, sizeof g_tab);
    g_used = 0;
    mutexUnlock(&g_lock);
}

void historyAtLeast(const char *id, long long t)
{
    mutexLock(&g_lock);
    Entry *e = slot(id, true);
    if (e && e->t < t) {
        e->t = t;
    }
    mutexUnlock(&g_lock);
}

long long historyGet(const char *id)
{
    mutexLock(&g_lock);
    Entry *e = slot(id, false);
    long long t = e ? e->t : 0;
    mutexUnlock(&g_lock);
    return t;
}

// ---------------------------------------------------------------- sorting

static SortKey g_key;
static int g_dir;

// Case-insensitive, ignoring a leading "The ".
static int textCmp(const char *a, const char *b)
{
    if (strncasecmp(a, "the ", 4) == 0) a += 4;
    if (strncasecmp(b, "the ", 4) == 0) b += 4;
    // Empty strings go last.
    if (!*a || !*b) return (*a ? 0 : 1) - (*b ? 0 : 1);
    return strcasecmp(a, b);
}

#define CMP_NUM(x, y) ((x) < (y) ? -1 : (x) > (y) ? 1 : 0)

static int compare(const void *pa, const void *pb)
{
    const Item *a = pa, *b = pb;
    int c = 0;
    switch (g_key) {
    case SORT_PLAYED: c = -CMP_NUM(a->played, b->played); break;
    case SORT_ADDED: c = -CMP_NUM(a->added, b->added); break;
    case SORT_UPDATED: c = -CMP_NUM(a->updated, b->updated); break;
    case SORT_TITLE: c = textCmp(a->title, b->title); break;
    case SORT_ARTIST:
        c = textCmp(a->artist, b->artist);
        if (!c) c = textCmp(a->album, b->album);
        break;
    case SORT_ALBUM: c = textCmp(a->album, b->album); break;
    case SORT_DURATION: c = CMP_NUM(a->duration, b->duration); break;
    case SORT_RELEASED: c = -CMP_NUM(a->released, b->released); break;
    case SORT_POPULAR: c = -CMP_NUM(a->popularity, b->popularity); break;
    default: break;
    }
    if (!c) c = CMP_NUM(a->order, b->order);
    return c * g_dir;
}

void sortItems(Item *items, int n, SortKey key, bool reversed)
{
    if (n < 2) return;
    if (key == SORT_PLAYED)
        for (int i = 0; i < n; i++) items[i].played = historyGet(items[i].id);
    static Mutex lock;  // the phone remote sorts on its own thread too
    mutexLock(&lock);
    g_key = key;
    g_dir = reversed ? -1 : 1;
    qsort(items, (size_t)n, sizeof *items, compare);
    mutexUnlock(&lock);
}
