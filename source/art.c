#include "art.h"

#include <switch.h>
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

#include "gfx.h"
#include "harness.h"
#include "net.h"
#include "stb_image.h"
#include "tidal.h"

// Cover art, built for speed:
//  - WORKERS download threads, each keeping its own HTTPS connection to TIDAL's
//    image CDN open (no new TLS handshake per picture);
//  - two sizes of thumbnail: list rows get small ones (320 px source), grid tiles
//    bigger ones (640 px source at 4K), so a track list never pulls 640 px JPEGs;
//  - the most recently drawn picture loads first, so what is on screen wins over
//    what has scrolled away, and the next screenful is prefetched behind it;
//  - every downloaded JPEG is kept on the SD card (APP_DIR/art), so a page seen
//    before shows its covers straight away, even after a restart.

#define WORKERS 4
#define MAX_SLOTS 256
#define SMALL_MAX_UNITS 100  // art drawn at most this big (layout px) uses the small pool
#define CACHE_DIR APP_DIR "/art"
#define CACHE_LIMIT (1024ull << 20)  // SD cache cap; trimmed to 90% by least recent use
#define TOUCH_AFTER (24 * 60 * 60)   // a cover read from SD gets its "last used" date renewed daily

enum { EMPTY, WANTED, LOADING, READY, FAILED };
enum { POOL_SMALL, POOL_TILE, POOLS };

typedef struct {
    char id[64];
    int state;
    int want_px;  // size to keep it at (real px)
    uint8_t *rgba;
    int w, h;
    uint32_t average;
    uint32_t vivid;  // its most colourful colour (album-art theme)
    u64 used;  // frame it was last asked for (prefetches ask a little in the past)
    u64 failed_at;  // frame it failed; tried again a while later
} Slot;

typedef struct {
    Slot slots[MAX_SLOTS];
    int count;    // slots in use for this pool (memory budget)
    int fetch;    // CDN size to download
    int max_px;   // largest size kept
} Pool;

static Pool g_pool[POOLS];
static Slot g_large;
static Slot g_large_next;  // the next track's cover, loaded early so it shows at once
static int g_large_px = 640;
static Mutex g_lock;
static Thread g_threads[WORKERS];
static int g_nthreads;
static volatile bool g_run;
static u64 g_frame;
static float g_sc = 1;
static bool g_disk = true;
static Thread g_janitor;
static bool g_janitor_on;
static u64 g_disk_bytes;     // size of the SD cache as last counted, plus writes since

// Stats for the log: one line every 24 pictures.
static struct {
    int n, disk, fail;
    u64 net_ns, dec_ns;
    size_t bytes;
} g_st;

// Box-filter downscale to size x size.
static uint8_t *shrink(const uint8_t *src, int w, int h, int size)
{
    if (w <= size && h <= size) {
        uint8_t *copy = malloc((size_t)w * h * 4);
        if (copy) memcpy(copy, src, (size_t)w * h * 4);
        return copy;
    }
    uint8_t *dst = malloc((size_t)size * size * 4);
    if (!dst) return NULL;
    for (int y = 0; y < size; y++) {
        int y0 = y * h / size, y1 = (y + 1) * h / size;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < size; x++) {
            int x0 = x * w / size, x1 = (x + 1) * w / size;
            if (x1 <= x0) x1 = x0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint8_t *p = src + ((size_t)yy * w + x0) * 4;
                for (int xx = x0; xx < x1; xx++, p += 4) {
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    n++;
                }
            }
            uint8_t *d = dst + ((size_t)y * size + x) * 4;
            d[0] = r / n;
            d[1] = g / n;
            d[2] = b / n;
            d[3] = 255;
        }
    }
    return dst;
}

static uint32_t averageOf(const uint8_t *p, int w, int h)
{
    unsigned long r = 0, g = 0, b = 0, n = (unsigned long)w * h;
    for (unsigned long i = 0; i < n; i++) {
        r += p[4 * i];
        g += p[4 * i + 1];
        b += p[4 * i + 2];
    }
    return n ? RGB(r / n, g / n, b / n) : RGB(30, 30, 30);
}

// The picture's main colour as a person would name it: the hue most of its coloured pixels
// share (24 hue bins of 15 degrees, a 75-degree window, counted by pixels rather than by how
// vivid they are, so a big teal background beats a little bright red), then the average of the
// pixels in that hue range. Mostly grey covers give their plain average. Every 3rd pixel.
static uint32_t vividOf(const uint8_t *p, int w, int h)
{
    enum { BINS = 24 };
    double hist[BINS] = {0};
    unsigned long n = (unsigned long)w * h, coloured = 0, seen = 0;
    for (unsigned long i = 0; i < n; i += 3) {
        int r = p[4 * i], g = p[4 * i + 1], b = p[4 * i + 2];
        int mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
        seen++;
        if (mx < 31 || (mx - mn) * 100 < mx * 12) continue;  // too dark, or grey
        float d = (float)(mx - mn), hue;
        if (mx == r) hue = 60.f * fmodf((g - b) / d, 6.f);
        else if (mx == g) hue = 60.f * ((b - r) / d + 2.f);
        else hue = 60.f * ((r - g) / d + 4.f);
        if (hue < 0) hue += 360.f;
        hist[(int)(hue / 15.f) % BINS] += 1.0;
        coloured++;
    }
    if (!seen || coloured * 100 < seen * 6) return averageOf(p, w, h);
    int best = 0;
    double best_v = -1;
    for (int k = 0; k < BINS; k++) {
        double v = 0;
        for (int d = -2; d <= 2; d++) v += hist[(k + d + BINS) % BINS] * (3 - abs(d));
        if (v > best_v) best_v = v, best = k;
    }
    double r = 0, g = 0, b = 0, cnt = 0;
    for (unsigned long i = 0; i < n; i += 3) {
        int pr = p[4 * i], pg = p[4 * i + 1], pb = p[4 * i + 2];
        int mx = pr > pg ? (pr > pb ? pr : pb) : (pg > pb ? pg : pb), mn = pr < pg ? (pr < pb ? pr : pb) : (pg < pb ? pg : pb);
        if (mx < 31 || (mx - mn) * 100 < mx * 12) continue;
        float d = (float)(mx - mn), hue;
        if (mx == pr) hue = 60.f * fmodf((pg - pb) / d, 6.f);
        else if (mx == pg) hue = 60.f * ((pb - pr) / d + 2.f);
        else hue = 60.f * ((pr - pg) / d + 4.f);
        if (hue < 0) hue += 360.f;
        int k = (int)(hue / 15.f) % BINS, off = (k - best + BINS) % BINS;
        if (off > 2 && off < BINS - 2) continue;
        r += pr, g += pg, b += pb, cnt++;
    }
    if (cnt < 1) return averageOf(p, w, h);
    return RGB((int)(r / cnt), (int)(g / cnt), (int)(b / cnt));
}

// ---------------------------------------------------------------- SD card cache

static void cachePath(const char *id, int size, char *out, size_t n)
{
    // Two letters of the id as a folder keeps FAT directories small.
    char a = id[0] ? id[0] : '_', b = id[0] && id[1] ? id[1] : '_';
    snprintf(out, n, CACHE_DIR "/%c%c/%s_%d.jpg", a, b, id, size);
}

static void cacheWrite(const char *id, int size, const void *data, size_t len, int worker, bool fresh);

static uint8_t *cacheRead(const char *id, int size, size_t *len, int worker)
{
    if (!g_disk) return NULL;
    char path[160];
    cachePath(id, size, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 && n < (8 << 20) ? malloc(n) : NULL;
    if (buf && fread(buf, 1, n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    // A file's modified date is its last-use date: renew it (rewrite the file)
    // once a day so the cap trims covers nobody has looked at for longest.
    struct stat st;
    bool touch = buf && fstat(fileno(f), &st) == 0 && st.st_mtime > 0 && time(NULL) - st.st_mtime > TOUCH_AFTER;
    fclose(f);
    *len = buf ? (size_t)n : 0;
    if (touch) cacheWrite(id, size, buf, (size_t)n, worker, false);
    return buf;
}

static void cacheWrite(const char *id, int size, const void *data, size_t len, int worker, bool fresh)
{
    if (!g_disk || len == 0) return;
    char path[160], tmp[176], dir[160];
    cachePath(id, size, path, sizeof path);
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    mkdir(dir, 0777);
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, worker);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    bool ok = fwrite(data, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    if (ok) {
        remove(path);
        ok = rename(tmp, path) == 0;
    }
    if (!ok) remove(tmp);
    if (ok && fresh) {
        mutexLock(&g_lock);
        g_disk_bytes += len;
        mutexUnlock(&g_lock);
    }
}

// ---------------------------------------------------------------- SD cache cap

typedef struct {
    time_t t;
    u32 size;
    char path[96];
} CacheFile;

// Counts the cached bytes and, when `list` is given, lists every file with its date.
static u64 cacheScan(CacheFile **list, int *count)
{
    u64 total = 0;
    int n = 0, cap = 0;
    DIR *top = opendir(CACHE_DIR);
    if (!top) return 0;
    struct dirent *d;
    while (g_run && (d = readdir(top))) {
        if (d->d_name[0] == '.') continue;
        char dir[160];
        snprintf(dir, sizeof dir, CACHE_DIR "/%s", d->d_name);
        DIR *sub = opendir(dir);
        if (!sub) continue;
        struct dirent *e;
        while (g_run && (e = readdir(sub))) {
            if (e->d_name[0] == '.') continue;
            char path[256];
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            total += (u64)st.st_size;
            if (!list || strlen(path) >= sizeof((*list)->path)) continue;
            if (n == cap) {
                int nc = cap ? cap * 2 : 4096;
                CacheFile *g = realloc(*list, (size_t)nc * sizeof **list);
                if (!g) continue;
                *list = g;
                cap = nc;
            }
            (*list)[n].t = st.st_mtime;
            (*list)[n].size = (u32)st.st_size;
            snprintf((*list)[n].path, sizeof (*list)[n].path, "%s", path);
            n++;
        }
        closedir(sub);
    }
    closedir(top);
    if (count) *count = n;
    return total;
}

static int byAge(const void *a, const void *b)
{
    time_t x = ((const CacheFile *)a)->t, y = ((const CacheFile *)b)->t;
    return x < y ? -1 : x > y;
}

static void cacheTrim(void)
{
    CacheFile *list = NULL;
    int n = 0;
    mutexLock(&g_lock);
    g_disk_bytes = 0;  // writes from now on add to the fresh count
    mutexUnlock(&g_lock);
    u64 total = cacheScan(&list, &n);
    qsort(list, n, sizeof *list, byAge);
    u64 target = CACHE_LIMIT / 10 * 9, freed = 0;
    int removed = 0;
    for (int i = 0; i < n && g_run && total - freed > target; i++)
        if (remove(list[i].path) == 0) {
            freed += list[i].size;
            removed++;
        }
    free(list);
    mutexLock(&g_lock);
    g_disk_bytes += total - freed;
    mutexUnlock(&g_lock);
    LOG("art: SD cache over %llu MB: removed %d least recently used covers (%llu MB), %llu MB left",
        (unsigned long long)(CACHE_LIMIT >> 20), removed, (unsigned long long)(freed >> 20),
        (unsigned long long)((total - freed) >> 20));
}

// Counts the cache once at start, then trims it whenever it passes the cap.
static void janitorMain(void *arg)
{
    (void)arg;
    mutexLock(&g_lock);
    g_disk_bytes = 0;
    mutexUnlock(&g_lock);
    u64 t0 = armTicksToNs(armGetSystemTick());
    u64 total = cacheScan(NULL, NULL);
    mutexLock(&g_lock);
    g_disk_bytes += total;
    u64 now_bytes = g_disk_bytes;
    mutexUnlock(&g_lock);
    LOG("art: SD cache holds %llu MB (counted in %llu ms)", (unsigned long long)(now_bytes >> 20),
        (unsigned long long)((armTicksToNs(armGetSystemTick()) - t0) / 1000000));
    while (g_run) {
        mutexLock(&g_lock);
        bool over = g_disk_bytes > CACHE_LIMIT;
        mutexUnlock(&g_lock);
        if (over) cacheTrim();
        for (int i = 0; i < 20 && g_run; i++) svcSleepThread(100000000ull);
    }
}

// ---------------------------------------------------------------- loading

// Downloads (or reads from the SD card) the image at one of the sizes in
// `sizes`, trying them in order; playlist pictures come in other sizes than
// album covers. Returns decoded RGBA.
static uint8_t *fetch(NetConn *conn, const char *id, const int *sizes, int nsizes, int worker, int *w, int *h)
{
    int n = 0;
    for (int i = 0; i < nsizes; i++) {
        size_t len = 0;
        uint8_t *jpg = cacheRead(id, sizes[i], &len, worker);
        if (jpg) {
            u64 t0 = armTicksToNs(armGetSystemTick());
            uint8_t *px = stbi_load_from_memory(jpg, (int)len, w, h, &n, 4);
            u64 t1 = armTicksToNs(armGetSystemTick());
            free(jpg);
            if (px) {
                mutexLock(&g_lock);
                g_st.disk++;
                g_st.dec_ns += t1 - t0;
                mutexUnlock(&g_lock);
                return px;
            }
        }
    }
    for (int i = 0; i < nsizes; i++) {
        char url[1024];
        tidalCoverUrl(id, sizes[i], url, sizeof url);
        if (!url[0]) break;  // a mix whose artwork address isn't known (yet)
        NetResponse r;
        u64 t0 = armTicksToNs(armGetSystemTick());
        bool ok = netConnGet(conn, url, &r) && r.status == 200;
        u64 t1 = armTicksToNs(armGetSystemTick());
        uint8_t *px = ok ? stbi_load_from_memory((const stbi_uc *)r.data, (int)r.len, w, h, &n, 4) : NULL;
        u64 t2 = armTicksToNs(armGetSystemTick());
        if (px) cacheWrite(id, sizes[i], r.data, r.len, worker, true);
        mutexLock(&g_lock);
        g_st.net_ns += t1 - t0;
        g_st.dec_ns += t2 - t1;
        g_st.bytes += r.len;
        mutexUnlock(&g_lock);
        long status = r.status;
        netResponseFree(&r);
        if (px) return px;
        // A size that doesn't exist answers 404 or 403 (artist pictures), and a few
        // files stb_image can't decode (some progressive JPEGs): try the next size.
        if (status != 404 && status != 403 && status != 200) {
            LOG("art: %s -> %ld", url, status);
            break;
        }
        if (i == nsizes - 1) LOG("art: %s -> %ld%s (no size left)", url, status, status == 200 ? ", not decoded" : "");
    }
    return NULL;
}

static void load(NetConn *conn, Slot *s, const char *id, bool large, int fetch_px, int keep_px, int worker)
{
    int w = 0, h = 0;
    uint8_t *px, *out = NULL;
    if (large) {
        int sizes[] = {fetch_px, 750, 640, 480};
        px = fetch(conn, id, sizes, 4, worker, &w, &h);
        out = px;
    } else {
        // Album covers come in 80/160/320/640/1280, playlist pictures in
        // 160/320/480/750/1080: the first size that exists wins (and is then
        // the one kept on the SD card).
        int alt = fetch_px == 640 ? 320 : 640;
        int sizes[] = {fetch_px, 480, alt, 750, 160};
        px = fetch(conn, id, sizes, 5, worker, &w, &h);
        if (px) {
            out = shrink(px, w, h, keep_px);
            stbi_image_free(px);
            if (w > keep_px || h > keep_px) w = h = keep_px;
        }
    }
    uint32_t avg = out ? averageOf(out, w, h) : RGB(30, 30, 30);
    uint32_t vivid = out && large ? vividOf(out, w, h) : avg;
    mutexLock(&g_lock);
    if (strcmp(s->id, id) == 0 && s->state == LOADING) {
        free(s->rgba);
        s->rgba = out;
        s->w = w;
        s->h = h;
        s->average = avg;
        s->vivid = vivid;
        s->state = out ? READY : FAILED;
        s->failed_at = g_frame;
    } else {
        free(out);
    }
    if (!out) g_st.fail++;
    if (++g_st.n >= 24) {
        int net = g_st.n - g_st.disk;
        LOG("art: %d pictures, %d from SD, %d failed; download %llu ms avg (%u KB), decode %llu ms avg",
            g_st.n, g_st.disk, g_st.fail, net > 0 ? (unsigned long long)(g_st.net_ns / 1000000 / net) : 0ull,
            (unsigned)(g_st.bytes >> 10), (unsigned long long)(g_st.dec_ns / 1000000 / g_st.n));
        memset(&g_st, 0, sizeof g_st);
    }
    mutexUnlock(&g_lock);
}

static void artMain(void *arg)
{
    int worker = (int)(intptr_t)arg;
    NetConn *conn = netConnNew();
    while (g_run) {
        // The player's cover first, then the most recently wanted thumbnail.
        Slot *pick = NULL;
        bool large = false;
        int fetch_px = 0, keep_px = 0;
        char id[64];
        mutexLock(&g_lock);
        if (g_large.state == WANTED || g_large_next.state == WANTED) {
            pick = g_large.state == WANTED ? &g_large : &g_large_next;
            large = true;
            fetch_px = g_large_px;
        } else {
            for (int p = 0; p < POOLS; p++)
                for (int i = 0; i < g_pool[p].count; i++) {
                    Slot *s = &g_pool[p].slots[i];
                    if (s->state == WANTED && (!pick || s->used > pick->used)) {
                        pick = s;
                        fetch_px = g_pool[p].fetch;
                        keep_px = s->want_px;
                    }
                }
        }
        if (pick) {
            pick->state = LOADING;
            snprintf(id, sizeof id, "%s", pick->id);
        }
        mutexUnlock(&g_lock);
        if (pick) load(conn, pick, id, large, fetch_px, keep_px, worker);
        else svcSleepThread(15000000ull);
    }
    netConnFree(conn);
}

// Heap still free for us, in bytes (libnx hands the whole heap to malloc up front,
// so the kernel's "used memory" says nothing about it).
extern char *fake_heap_start, *fake_heap_end;
static u64 heapFree(void)
{
    struct mallinfo mi = mallinfo();
    u64 total = (u64)(fake_heap_end - fake_heap_start);
    u64 used = (u64)mi.uordblks;
    return total > used ? total - used : 0;
}

void artInit(void)
{
    mutexInit(&g_lock);
    g_sc = gfxScale();
    if (g_sc < 1) g_sc = 1;
    // Grid tiles are 168 layout px; list rows 60.
    g_pool[POOL_TILE].max_px = (int)(168 * g_sc + 0.5f);
    g_pool[POOL_TILE].fetch = g_pool[POOL_TILE].max_px > 320 ? 640 : 320;
    g_pool[POOL_SMALL].max_px = (int)(SMALL_MAX_UNITS * g_sc + 0.5f);
    g_pool[POOL_SMALL].fetch = g_pool[POOL_SMALL].max_px > 160 ? 320 : 160;
    g_large_px = g_sc > 1.01f ? 1280 : 640;

    // Memory: tiles may use a quarter of the free heap, small art an eighth.
    u64 free_b = heapFree();
    if (free_b == 0) free_b = 128ull << 20;
    u64 tile_b = (u64)g_pool[POOL_TILE].max_px * g_pool[POOL_TILE].max_px * 4;
    u64 row_px = (u64)(60 * g_sc + 0.5f);
    u64 small_b = row_px * row_px * 4;
    int nt = (int)(free_b / 4 / tile_b), ns = (int)(free_b / 8 / small_b);
    if (nt > 96) nt = 96;
    if (nt < 24) nt = 24;
    if (ns > MAX_SLOTS) ns = MAX_SLOTS;
    if (ns < 48) ns = 48;
    g_pool[POOL_TILE].count = nt;
    g_pool[POOL_SMALL].count = ns;

    mkdir("sdmc:/switch", 0777);
    mkdir(APP_DIR, 0777);
    mkdir(CACHE_DIR, 0777);
    struct stat st;
    g_disk = stat(CACHE_DIR, &st) == 0;
    LOG("art: tiles %d px (%d cached), rows %d px (%d cached), cover %d px, %d workers, %llu MB heap free, SD cache %s",
        g_pool[POOL_TILE].max_px, nt, (int)row_px, ns, g_large_px, WORKERS, (unsigned long long)(free_b >> 20),
        g_disk ? "on" : "off");

    g_run = true;
    g_janitor_on = g_disk &&
                   (R_SUCCEEDED(threadCreate(&g_janitor, janitorMain, NULL, NULL, 0x10000, 0x3B, 2)) ||
                    R_SUCCEEDED(threadCreate(&g_janitor, janitorMain, NULL, NULL, 0x10000, 0x3B, -2)));
    if (g_janitor_on && R_FAILED(threadStart(&g_janitor))) {
        threadClose(&g_janitor);
        g_janitor_on = false;
    }
    g_nthreads = 0;
    for (int i = 0; i < WORKERS; i++) {
        // Off the UI thread's core where the system lets us (cores 1 and 2).
        Thread *t = &g_threads[g_nthreads];
        if (R_FAILED(threadCreate(t, artMain, (void *)(intptr_t)i, NULL, 0x40000, 0x2D, 1 + (i & 1))) &&
            R_FAILED(threadCreate(t, artMain, (void *)(intptr_t)i, NULL, 0x40000, 0x2D, -2)))
            continue;
        threadStart(&g_threads[g_nthreads]);
        g_nthreads++;
    }
}

void artExit(void)
{
    g_run = false;
    for (int i = 0; i < g_nthreads; i++) {
        threadWaitForExit(&g_threads[i]);
        threadClose(&g_threads[i]);
    }
    g_nthreads = 0;
    if (g_janitor_on) {
        threadWaitForExit(&g_janitor);
        threadClose(&g_janitor);
        g_janitor_on = false;
    }
    for (int p = 0; p < POOLS; p++)
        for (int i = 0; i < MAX_SLOTS; i++) {
            free(g_pool[p].slots[i].rgba);
            g_pool[p].slots[i].rgba = NULL;
        }
    free(g_large.rgba);
    g_large.rgba = NULL;
    free(g_large_next.rgba);
    g_large_next.rgba = NULL;
}

void artFrame(void)
{
    g_frame++;
    // Pictures nobody asked for in the last ~3 s stop waiting for a download.
    mutexLock(&g_lock);
    for (int p = 0; p < POOLS; p++)
        for (int i = 0; i < g_pool[p].count; i++) {
            Slot *s = &g_pool[p].slots[i];
            if (s->state == WANTED && g_frame + 30 - s->used > 75) s->state = EMPTY;
            // A failed picture (network hiccup) gets another go after ~20 s.
            if (s->state == FAILED && g_frame - s->failed_at > 300) s->state = EMPTY;
        }
    mutexUnlock(&g_lock);
}

static bool fill(Slot *s, Art *out)
{
    if (s->state != READY || !s->rgba) return false;
    out->rgba = s->rgba;
    out->w = s->w;
    out->h = s->h;
    out->average = s->average;
    out->vivid = s->vivid;
    return true;
}

// Called from the UI thread only; the pixels stay valid until the slot is reused,
// which only this thread does. `ago` makes a prefetch rank below what is drawn.
static bool ask(const char *cover, int units, u64 ago, Art *out)
{
    if (!cover || !cover[0]) return false;
    Pool *pool = &g_pool[units <= SMALL_MAX_UNITS ? POOL_SMALL : POOL_TILE];
    int px = (int)(units * g_sc + 0.5f);
    if (px > pool->max_px) px = pool->max_px;
    if (px < 16) px = 16;
    u64 stamp = g_frame + 30 - ago;  // +30 keeps the arithmetic unsigned
    mutexLock(&g_lock);
    Slot *hit = NULL, *victim = NULL;
    for (int i = 0; i < pool->count; i++) {
        Slot *s = &pool->slots[i];
        if (strcmp(s->id, cover) == 0) {
            hit = s;
            break;
        }
        if (s->state != LOADING && (!victim || s->state == EMPTY || (victim->state != EMPTY && s->used < victim->used)))
            victim = s;
    }
    bool ok = false;
    if (hit) {
        if (stamp > hit->used) hit->used = stamp;
        if (hit->state == EMPTY) hit->state = WANTED;
        ok = out && fill(hit, out);
    } else if (victim && (victim->state == EMPTY || victim->used < stamp)) {
        free(victim->rgba);
        memset(victim, 0, sizeof *victim);
        snprintf(victim->id, sizeof victim->id, "%s", cover);
        victim->state = WANTED;
        victim->used = stamp;
        victim->want_px = px;
    }
    mutexUnlock(&g_lock);
    return ok;
}

bool artThumb(const char *cover, Art *out) { return ask(cover, 168, 0, out); }

bool artThumbSized(const char *cover, int units, Art *out) { return ask(cover, units, 0, out); }

void artPrefetch(const char *cover, int units) { ask(cover, units, 2, NULL); }

bool artLarge(const char *cover, Art *out)
{
    if (!cover || !cover[0]) return false;
    mutexLock(&g_lock);
    Slot *s = &g_large;
    if (strcmp(s->id, cover) != 0 && s->state != LOADING && strcmp(g_large_next.id, cover) == 0 &&
        g_large_next.state == READY) {  // loaded early: it takes over now
        Slot t = *s;
        *s = g_large_next;
        g_large_next = t;
    }
    if (strcmp(s->id, cover) != 0 && s->state != LOADING) {
        free(s->rgba);
        s->rgba = NULL;
        snprintf(s->id, sizeof s->id, "%s", cover);
        s->state = WANTED;
    }
    bool ok = strcmp(s->id, cover) == 0 && fill(s, out);
    mutexUnlock(&g_lock);
    return ok;
}

void artLargeNext(const char *cover)
{
    if (!cover || !cover[0]) return;
    mutexLock(&g_lock);
    Slot *s = &g_large_next;
    if (strcmp(g_large.id, cover) != 0 && strcmp(s->id, cover) != 0 && s->state != LOADING) {
        free(s->rgba);
        s->rgba = NULL;
        snprintf(s->id, sizeof s->id, "%s", cover);
        s->state = WANTED;
    }
    mutexUnlock(&g_lock);
}
