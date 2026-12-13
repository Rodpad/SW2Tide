#include "lyrics.h"
#include "tidal.h"
#include "harness.h"

#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Mutex g_lock;
static Thread g_thread;
static bool g_thread_on;
static char g_id[64];       // the track the lyrics are for
static LyricsState g_state;
static LyricLine *g_lines;
static int g_count;
static bool g_synced;

static void clearLocked(void)
{
    for (int i = 0; i < g_count; i++) free(g_lines[i].text);
    free(g_lines);
    g_lines = NULL;
    g_count = 0;
}

static void addLine(LyricLine **lines, int *n, int *cap, double t, const char *s, size_t len)
{
    if (*n == *cap) {
        int c = *cap ? *cap * 2 : 64;
        LyricLine *m = realloc(*lines, sizeof(LyricLine) * (size_t)c);
        if (!m) return;
        *lines = m, *cap = c;
    }
    while (len && (s[len - 1] == '\r' || s[len - 1] == ' ')) len--;
    while (len && *s == ' ') s++, len--;
    char *text = malloc(len + 1);
    if (!text) return;
    memcpy(text, s, len);
    text[len] = 0;
    (*lines)[(*n)++] = (LyricLine){t, text};
}

// "[01:23.45] words" rows; a row may carry several times.
static int parseSynced(const char *src, LyricLine **out)
{
    int n = 0, cap = 0;
    *out = NULL;
    for (const char *p = src; *p;) {
        const char *end = strchr(p, '\n');
        if (!end) end = p + strlen(p);
        double times[8];
        int nt = 0;
        const char *q = p;
        while (*q == '[' && nt < 8) {
            int m = 0;
            double sec = 0;
            if (sscanf(q, "[%d:%lf]", &m, &sec) == 2) times[nt++] = m * 60 + sec;
            const char *close = memchr(q, ']', (size_t)(end - q));
            if (!close) break;
            q = close + 1;
        }
        for (int i = 0; i < nt; i++) addLine(out, &n, &cap, times[i], q, (size_t)(end - q));
        p = *end ? end + 1 : end;
    }
    // In time order (rows with several times can be out of order).
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && (*out)[j].t < (*out)[j - 1].t; j--) {
            LyricLine t = (*out)[j];
            (*out)[j] = (*out)[j - 1];
            (*out)[j - 1] = t;
        }
    return n;
}

static int parsePlain(const char *src, LyricLine **out)
{
    int n = 0, cap = 0;
    *out = NULL;
    for (const char *p = src; *p;) {
        const char *end = strchr(p, '\n');
        if (!end) end = p + strlen(p);
        addLine(out, &n, &cap, -1, p, (size_t)(end - p));
        p = *end ? end + 1 : end;
    }
    return n;
}

static void fetchMain(void *arg)
{
    char id[64];
    snprintf(id, sizeof id, "%s", (const char *)arg);
    char *plain = NULL, *synced = NULL, err[256] = "";
    bool ok = tidalLyrics(id, &plain, &synced, err, sizeof err);
    LyricLine *lines = NULL;
    int n = 0;
    bool timed = false;
    if (synced) n = parseSynced(synced, &lines), timed = n > 0;
    // Word timing (enhanced LRC, "<mm:ss.xx>word") would show here; TIDAL documents line timing only.
    bool words = false;
    for (const char *w = synced; w && (w = strchr(w, '<')) && !words; w++)
        words = w[1] >= '0' && w[1] <= '9' && w[2] && (w[2] == ':' || w[3] == ':');
    if (words) LOG("lyrics: %s has word timing", id);
    if (!n && plain) n = parsePlain(plain, &lines);
    free(plain);
    free(synced);
    mutexLock(&g_lock);
    if (strcmp(id, g_id) == 0) {
        clearLocked();
        g_lines = lines;
        g_count = n;
        g_synced = timed;
        g_state = n ? LYR_READY : ok || strstr(err, "404") ? LYR_MISSING : LYR_ERROR;
        lines = NULL;
        LOG("lyrics: %s: %d lines%s%s%s", id, n, timed ? ", synced" : "", err[0] ? " - " : "", err);
    }
    mutexUnlock(&g_lock);
    if (lines) {
        for (int i = 0; i < n; i++) free(lines[i].text);
        free(lines);
    }
}

void lyricsInit(void) { mutexInit(&g_lock); }

static void joinThread(void)
{
    if (!g_thread_on) return;
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    g_thread_on = false;
}

void lyricsExit(void)
{
    joinThread();
    mutexLock(&g_lock);
    clearLocked();
    mutexUnlock(&g_lock);
}

void lyricsWant(const char *track_id)
{
    static char arg[64];
    if (!track_id || !track_id[0]) return;
    mutexLock(&g_lock);
    bool have = strcmp(g_id, track_id) == 0;  // an error isn't retried (a server error would repeat every frame)
    bool busy = g_state == LYR_LOADING;
    mutexUnlock(&g_lock);
    if (have || busy) return;  // one request at a time; a newer track is asked for when it finishes
    joinThread();
    mutexLock(&g_lock);
    snprintf(g_id, sizeof g_id, "%s", track_id);
    clearLocked();
    g_state = LYR_LOADING;
    mutexUnlock(&g_lock);
    snprintf(arg, sizeof arg, "%s", track_id);
    if (R_FAILED(threadCreate(&g_thread, fetchMain, arg, NULL, 0x20000, 0x2D, -2)) || R_FAILED(threadStart(&g_thread))) {
        mutexLock(&g_lock);
        g_state = LYR_ERROR;
        mutexUnlock(&g_lock);
        return;
    }
    g_thread_on = true;
}

LyricsState lyricsLock(const char *track_id, const LyricLine **lines, int *count, bool *synced)
{
    mutexLock(&g_lock);
    bool mine = track_id && strcmp(track_id, g_id) == 0;
    *lines = mine ? g_lines : NULL;
    *count = mine ? g_count : 0;
    *synced = mine && g_synced;
    return mine ? g_state : LYR_NONE;
}

void lyricsRelease(void) { mutexUnlock(&g_lock); }
