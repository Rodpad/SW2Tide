// Playback: a download thread fills a ring buffer from the track's URLs, the
// player thread decodes it with FFmpeg, converts to the output rate (16-bit
// stereo) and queues it on audout.
//
// Seeking: a single-file stream (FLAC or AAC) is seekable through HTTP ranges
// (the AVIO seek callback restarts the download at the offset). A DASH stream
// restarts at the segment that holds the target time.
#include "player.h"
#include "eq.h"

#include <switch.h>
#include <curl/curl.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"

// With the background player installed, it plays and the app's calls go to it (link.h).
#ifndef SW2_PLUGIN
#include "link.h"
#define LINKED(...) do { if (linkOn()) { __VA_ARGS__; } } while (0)
static int lcall(uint32_t fn, int a, int b, int c, double t, const char *str, const Item *items, int n, Item *ret)
{
    LinkCall k = {.fn = fn, .a = a, .b = b, .c = c, .t = t, .nitems = (uint32_t)(n > 0 ? n : 0)};
    if (str) snprintf(k.s, sizeof k.s, "%s", str);
    return linkCall(&k, items, ret);
}
#define L0(fn) lcall(fn, 0, 0, 0, 0, NULL, NULL, 0, NULL)
static bool g_link_reset;  // the account changed: a restore is taken (at start one is not)
#else
#define LINKED(...) do { } while (0)
#endif

#define RING_SIZE (16 * 1024 * 1024)
#define AUDIO_BUFFERS 4
#define BUFFER_FRAMES 3072
#define BUFFER_BYTES (BUFFER_FRAMES * 2 * sizeof(int16_t))
#define BUFFER_ALLOC ((BUFFER_BYTES + 0xfff) & ~0xfff)
#define NET_WAIT_S 180ull  // how long a lost network is waited for
#define TAP_SIZE 16384  // mono history for the visualiser (power of two)

// ---------------------------------------------------------------- ring buffer

typedef struct {
    Mutex lock;
    CondVar cv;
    uint8_t *data;
    size_t head, size;  // read position and bytes held
    int64_t start;      // file offset of the first byte this download writes
    int64_t file_size;  // whole file, when known (single-file streams)
    size_t written;     // bytes received since start
    bool eof, abort, failed;
} Ring;


static void ringReset(Ring *r, int64_t start)
{
    mutexLock(&r->lock);
    r->head = r->size = r->written = 0;
    r->start = start;
    r->eof = r->abort = r->failed = false;
    mutexUnlock(&r->lock);
}

static size_t ringWrite(Ring *r, const uint8_t *p, size_t n)
{
    size_t done = 0;
    mutexLock(&r->lock);
    while (done < n && !r->abort) {
        size_t space = RING_SIZE - r->size;
        if (!space) {
            condvarWaitTimeout(&r->cv, &r->lock, 100000000ull);
            continue;
        }
        size_t tail = (r->head + r->size) % RING_SIZE;
        size_t chunk = n - done;
        if (chunk > space) chunk = space;
        if (chunk > RING_SIZE - tail) chunk = RING_SIZE - tail;
        memcpy(r->data + tail, p + done, chunk);
        r->size += chunk;
        r->written += chunk;
        done += chunk;
        condvarWakeAll(&r->cv);
    }
    mutexUnlock(&r->lock);
    return done;
}

// Blocks until there is data. 0 = end of stream (or aborted). p may be NULL to skip.
static int ringRead(Ring *r, uint8_t *p, int n)
{
    mutexLock(&r->lock);
    while (!r->size && !r->eof && !r->abort) condvarWaitTimeout(&r->cv, &r->lock, 100000000ull);
    size_t got = 0;
    if (!r->abort) {
        got = (size_t)n < r->size ? (size_t)n : r->size;
        size_t first = got;
        if (first > RING_SIZE - r->head) first = RING_SIZE - r->head;
        if (p) {
            memcpy(p, r->data + r->head, first);
            memcpy(p + first, r->data, got - first);
        }
        r->head = (r->head + got) % RING_SIZE;
        r->size -= got;
        condvarWakeAll(&r->cv);
    }
    mutexUnlock(&r->lock);
    return (int)got;
}

// ---------------------------------------------------------------- download thread

typedef struct {
    AVFormatContext *fmt;
    AVIOContext *io;
    AVCodecContext *dec;
    SwrContext *swr;
    AVPacket *pkt;
    AVFrame *frame;
    int stream;
    int16_t *out;
    int out_cap;  // frames
} Decoder;

// A track being played: its download, its decoder and the audio decoded but not yet used.
// Two of them: the one playing, and the next one (opened early for gapless and crossfade).
typedef struct {
    Ring ring;
    TidalStream stream;
    Thread fetch_thread;
    bool fetch_running;
    int first_media;      // DASH: first media segment to fetch (index into urls, >= 1)
    size_t url_written;   // bytes of the current URL received (for resuming)
    int64_t range_from;   // where the current request started
    int64_t io_pos;       // file offset the decoder has read up to
    Decoder d;
    Item track;
    double duration;
    int32_t gain;         // normalisation, 1.0 = 1 << 15
    double base_s;        // time of the first frame since the last (re)start
    u64 frames_out;       // frames used since base_s
    bool take_pts, eof;
    int16_t *fifo;        // decoded stereo frames not used yet
    int fifo_n, fifo_cap;
} Source;

static Source g_src[2];
static int g_cur;  // g_src[g_cur] plays; the other is the next track
#define CUR (&g_src[g_cur])
#define NXT (&g_src[g_cur ^ 1])

static size_t onBody(char *p, size_t size, size_t n, void *user)
{
    Source *s = user;
    size_t done = ringWrite(&s->ring, (const uint8_t *)p, size * n);
    s->url_written += done;
    return done;
}

static int onProgress(void *user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    Source *s = user;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    if (dltotal > 0 && s->stream.url_count == 1 && s->ring.file_size <= 0) {
        mutexLock(&s->ring.lock);
        s->ring.file_size = s->range_from + (int64_t)dltotal;
        mutexUnlock(&s->ring.lock);
    }
    return s->ring.abort ? 1 : 0;
}

static bool fetchUrl(Source *s, CURL *c, const char *url, int64_t offset)
{
    // A lost network (docking swaps Wi-Fi for the cable) comes back: it keeps trying for
    // NET_WAIT_S while what is buffered plays (Luke, 18 Dec). A refusal by the server gets 5 tries.
    s->url_written = 0;
    size_t had = 0;
    int refused = 0;
    u64 t_lost = 0;
    for (int attempt = 0; !s->ring.abort; attempt++) {
        int64_t from = offset + (int64_t)s->url_written;
        s->range_from = from;
        char range[48];
        curl_easy_reset(c);
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 6L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 10L);
        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, s);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, onProgress);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, s);
        if (from > 0) {
            snprintf(range, sizeof range, "%lld-", (long long)from);
            curl_easy_setopt(c, CURLOPT_RANGE, range);
        }
        CURLcode rc = curl_easy_perform(c);
        if (rc == CURLE_OK) return true;
        if (s->ring.abort) return false;
        // Carries on from where it broke (HTTP range), so nothing is repeated.
        u64 now = armGetSystemTick();
        if (s->url_written > had || !t_lost) t_lost = now, refused = attempt = 0;  // it got further: a new break
        had = s->url_written;
        if (attempt < 5 || attempt % 10 == 0)
            LOG("player: download broke at %lld (%s), resuming (try %d)", (long long)(offset + s->url_written),
                curl_easy_strerror(rc), attempt + 1);
        if (rc == CURLE_HTTP_RETURNED_ERROR && ++refused >= 5) return false;
        if (armTicksToNs(now - t_lost) > NET_WAIT_S * 1000000000ull) return false;
        for (int i = 0; i < (attempt < 5 ? 10 : 30) && !s->ring.abort; i++) svcSleepThread(50000000ull);
    }
    return false;
}

static void fetchMain(void *arg)
{
    Source *s = arg;
    CURL *c = curl_easy_init();
    u64 t0 = armGetSystemTick();
    bool ok = c != NULL;
    if (ok && s->stream.url_count == 1) {
        ok = fetchUrl(s, c, s->stream.urls[0], s->ring.start);
    } else if (ok) {
        ok = fetchUrl(s, c, s->stream.urls[0], 0);  // init segment
        for (int i = s->first_media; ok && i < s->stream.url_count && !s->ring.abort; i++)
            ok = fetchUrl(s, c, s->stream.urls[i], 0);
    }
    if (c) curl_easy_cleanup(c);
    double t = armTicksToNs(armGetSystemTick() - t0) / 1e9;
    if (!s->ring.abort)
        LOG("player: downloaded %zu KB in %.1f s (%.0f KB/s)%s", s->ring.written / 1024, t,
            t > 0 ? s->ring.written / 1024.0 / t : 0, ok ? "" : " - FAILED");
    mutexLock(&s->ring.lock);
    s->ring.failed = !ok && !s->ring.abort;
    s->ring.eof = true;
    condvarWakeAll(&s->ring.cv);
    mutexUnlock(&s->ring.lock);
}

static void ringAbort(Ring *r)
{
    mutexLock(&r->lock);
    r->abort = true;
    condvarWakeAll(&r->cv);
    mutexUnlock(&r->lock);
}

static void fetchStop(Source *s)
{
    if (!s->fetch_running) return;
    ringAbort(&s->ring);
    threadWaitForExit(&s->fetch_thread);
    threadClose(&s->fetch_thread);
    s->fetch_running = false;
}

static bool fetchStart(Source *s, int64_t offset, int first_media)
{
    fetchStop(s);
    ringReset(&s->ring, offset);
    s->first_media = first_media < 1 ? 1 : first_media;
    if (R_FAILED(threadCreate(&s->fetch_thread, fetchMain, s, NULL, 0x40000, 0x2C, -2))) return false;
    if (R_FAILED(threadStart(&s->fetch_thread))) {
        threadClose(&s->fetch_thread);
        return false;
    }
    s->fetch_running = true;
    return true;
}

// ---------------------------------------------------------------- audio out

static void *g_buf_mem[AUDIO_BUFFERS];
static AudioOutBuffer g_bufs[AUDIO_BUFFERS];
static bool g_buf_queued[AUDIO_BUFFERS];
static int g_fill = -1;
static size_t g_fill_frames;
static u32 g_out_rate = 48000;

// Visualiser tap: mono samples as they are queued, and how many are queued ahead.
static float g_tap[TAP_SIZE];
static u64 g_tap_written;
static Mutex g_tap_lock;

static int queuedBuffers(void)
{
    int n = 0;
    for (int i = 0; i < AUDIO_BUFFERS; i++) n += g_buf_queued[i];
    return n;
}

static void reapBuffers(u64 timeout)
{
    AudioOutBuffer *released = NULL;
    u32 count = 0;
    if (timeout) {
        if (R_SUCCEEDED(audoutWaitPlayFinish(&released, &count, timeout)))
            for (int i = 0; i < AUDIO_BUFFERS; i++)
                if (&g_bufs[i] == released) g_buf_queued[i] = false;
    }
    while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &count)) && count && released) {
        for (int i = 0; i < AUDIO_BUFFERS; i++)
            if (&g_bufs[i] == released) g_buf_queued[i] = false;
    }
}

static int freeBuffer(void)
{
    for (;;) {
        reapBuffers(0);
        for (int i = 0; i < AUDIO_BUFFERS; i++)
            if (!g_buf_queued[i] && i != g_fill) return i;
        reapBuffers(1000000000ull);
    }
}

static void submitFill(void)
{
    if (g_fill < 0 || !g_fill_frames) return;
    AudioOutBuffer *b = &g_bufs[g_fill];
    b->next = NULL;
    b->buffer = g_buf_mem[g_fill];
    b->buffer_size = BUFFER_ALLOC;
    b->data_size = g_fill_frames * 2 * sizeof(int16_t);
    b->data_offset = 0;
    if (R_SUCCEEDED(audoutAppendAudioOutBuffer(b))) g_buf_queued[g_fill] = true;
    g_fill = -1;
    g_fill_frames = 0;
}

// Drops what is queued (after a seek or a skip), so the new audio starts at once.
static void flushAudio(void)
{
    eqResetState();
    bool flushed = false;
    audoutFlushAudioOutBuffers(&flushed);
    reapBuffers(0);
    svcSleepThread(5000000ull);
    reapBuffers(0);
    g_fill = -1;
    g_fill_frames = 0;
}

static void writePcm(const int16_t *pcm, size_t frames)
{
    mutexLock(&g_tap_lock);
    for (size_t i = 0; i < frames; i++)
        g_tap[(g_tap_written + i) & (TAP_SIZE - 1)] = (pcm[2 * i] + pcm[2 * i + 1]) * (1.0f / 65536.0f);
    g_tap_written += frames;
    mutexUnlock(&g_tap_lock);
    while (frames) {
        if (g_fill < 0) {
            g_fill = freeBuffer();
            g_fill_frames = 0;
        }
        size_t n = BUFFER_FRAMES - g_fill_frames;
        if (n > frames) n = frames;
        memcpy((int16_t *)g_buf_mem[g_fill] + g_fill_frames * 2, pcm, n * 2 * sizeof(int16_t));
        g_fill_frames += n;
        pcm += n * 2;
        frames -= n;
        if (g_fill_frames == BUFFER_FRAMES) submitFill();
    }
}

// Frames written but not yet heard.
static u64 framesAhead(void) { return (u64)queuedBuffers() * BUFFER_FRAMES + g_fill_frames; }

int playerSamples(float *out, int n)
{
    LINKED(return linkSamples(out, n));
    if (n > TAP_SIZE / 2) n = TAP_SIZE / 2;
    mutexLock(&g_tap_lock);
    u64 ahead = framesAhead();
    u64 end = g_tap_written > ahead ? g_tap_written - ahead : 0;
    for (int i = 0; i < n; i++) {
        u64 at = end - (u64)n + (u64)i;
        out[i] = (end >= (u64)n) ? g_tap[at & (TAP_SIZE - 1)] : 0.0f;
    }
    mutexUnlock(&g_tap_lock);
    return (int)g_out_rate;
}

// ---------------------------------------------------------------- state

static Mutex g_lock;
static Thread g_thread;
static bool g_decoding;
static CondVar g_idle;
static volatile bool g_running;
static PlayerStatus g_status;
static Item *g_queue;
static int g_queue_count, g_index;  // g_index: the queue entry playing, g_order[g_pos]
static int *g_order, g_pos;          // play order (shuffled or not) and the place in it
static int g_order_count;            // entries in g_order (always g_queue_count)
// The user's queue: plays before the context (g_queue) goes on. g_play_uq: what plays
// now is g_uq_item, taken from it; the context stays at g_pos until it is used up.
static Item *g_uq, g_uq_item;
static int g_uq_count, g_uq_cap;
static bool g_play_uq;
static bool g_shuffle;
static int g_repeat, g_norm;

static const char *artistKey(const Item *it) { return it->artist_id[0] ? it->artist_id : it->artist; }

// Smart shuffle: no artist twice in a row where it can be helped. A track by the same artist as
// the one before swaps with the next one further on by someone else.
static void spreadArtistsLocked(void)
{
    int moved = 0;
    for (int i = 1; i < g_order_count; i++) {
        const char *prev = artistKey(&g_queue[g_order[i - 1]]);
        if (strcasecmp(artistKey(&g_queue[g_order[i]]), prev) != 0) continue;
        int j = i + 1;
        while (j < g_order_count && strcasecmp(artistKey(&g_queue[g_order[j]]), prev) == 0) j++;
        if (j >= g_order_count) break;  // only theirs left
        int t = g_order[i];
        g_order[i] = g_order[j];
        g_order[j] = t;
        moved++;
    }
    if (moved) LOG("player: smart shuffle moved %d track(s) apart", moved);
}

// Rebuilds the play order with queue entry first (-1: none) as the current one.
static void buildOrderLocked(int first)
{
    free(g_order);
    g_order = malloc(sizeof(int) * (size_t)(g_queue_count > 0 ? g_queue_count : 1));
    if (!g_order) {
        g_pos = g_order_count = 0;
        return;
    }
    for (int i = 0; i < g_queue_count; i++) g_order[i] = i;
    g_order_count = g_queue_count;
    g_pos = first >= 0 && first < g_queue_count ? first : 0;
    if (g_shuffle && g_queue_count > 1) {
        for (int i = g_queue_count - 1; i > 0; i--) {
            int j = (int)(randomGet64() % (u64)(i + 1));
            int t = g_order[i];
            g_order[i] = g_order[j];
            g_order[j] = t;
        }
        if (first >= 0)
            for (int i = 0; i < g_queue_count; i++)
                if (g_order[i] == first) {  // the current track leads the shuffled order
                    g_order[i] = g_order[0];
                    g_order[0] = first;
                    break;
                }
        g_pos = 0;
        spreadArtistsLocked();
    }
    g_index = g_queue_count ? g_order[g_pos] : 0;
    g_status.shuffle = g_shuffle;
}

static void gotoPosLocked(int pos)
{
    g_pos = pos;
    g_index = g_order ? g_order[pos] : pos;
    g_play_uq = false;
}

static void uqStatusLocked(void);

// Puts n tracks into the user's queue at position at.
static int uqInsertLocked(const Item *items, int n, int at)
{
    if (n <= 0) return 0;
    if (g_uq_count + n > g_uq_cap) {
        int cap = (g_uq_count + n) * 3 / 2 + 16;
        Item *m = realloc(g_uq, sizeof(Item) * (size_t)cap);
        if (!m) return 0;
        g_uq = m;
        g_uq_cap = cap;
    }
    if (at < 0) at = 0;
    if (at > g_uq_count) at = g_uq_count;
    memmove(g_uq + at + n, g_uq + at, sizeof(Item) * (size_t)(g_uq_count - at));
    memcpy(g_uq + at, items, sizeof(Item) * (size_t)n);
    g_uq_count += n;
    uqStatusLocked();
    return n;
}

static void uqRemoveLocked(int at, int n)
{
    if (at < 0 || n <= 0 || at + n > g_uq_count) return;
    memmove(g_uq + at, g_uq + at + n, sizeof(Item) * (size_t)(g_uq_count - at - n));
    g_uq_count -= n;
    uqStatusLocked();
}

// The first track of the user's queue becomes the one to play.
static void uqPopLocked(void)
{
    g_uq_item = g_uq[0];
    uqRemoveLocked(0, 1);
    g_play_uq = true;
}

static void uqStatusLocked(void) { g_status.queue_count = g_uq_count; }

// Moves on to what plays next: the user's queue first, then the context where it was.
// manual: Next was pressed (any repeat mode wraps); otherwise the track ended. false: nothing left.
static bool advanceLocked(bool manual)
{
    if (g_uq_count) {
        uqPopLocked();
        return true;
    }
    if (g_pos + 1 < g_order_count) {
        gotoPosLocked(g_pos + 1);
        return true;
    }
    if (g_order_count && (manual ? g_repeat != REPEAT_OFF : g_repeat == REPEAT_ALL)) {
        if (g_shuffle && !manual) buildOrderLocked(-1);  // a fresh shuffle each time round
        gotoPosLocked(0);
        return true;
    }
    return false;
}

static int32_t computeGain(const TidalStream *st)
{
    float db = 0, peak = 1;
    bool have = false;
    if (g_norm == NORM_ALBUM && st->has_album_gain) {
        db = st->album_gain;
        peak = st->album_peak;
        have = true;
    } else if (g_norm != NORM_OFF && st->has_track_gain) {
        db = st->track_gain;
        peak = st->track_peak;
        have = true;
    }
    float g = have ? powf(10.f, db / 20.f) : 1.f;
    if (peak > 0 && g * peak > 1.f) g = 1.f / peak;  // never push the loudest sample past full scale
    if (g > 4.f) g = 4.f;
    if (have) LOG("player: normalise %s %.2f dB (peak %.3f) -> x%.3f", g_norm == NORM_ALBUM ? "album" : "track", db, peak, g);
    return (int32_t)(g * 32768.f + 0.5f);
}

// Level meter (diagnostic): logs peak/RMS of what we hand to audout once a second
// for the first minute of each track, so volume changes can be traced to the source.
static u64 g_meter_frames, g_meter_total;
static double g_meter_sq;
static int g_meter_peak, g_meter_clips;
static void meterReset(void) { g_meter_frames = g_meter_total = 0; g_meter_sq = 0; g_meter_peak = g_meter_clips = 0; }
static void meterFeed(const int16_t *pcm, size_t frames)
{
    if (g_meter_total >= 60ull * g_out_rate) return;
    for (size_t i = 0; i < frames * 2; i++) {
        int v = pcm[i], a = v < 0 ? -v : v;
        if (a > g_meter_peak) g_meter_peak = a;
        if (a >= 32767) g_meter_clips++;
        g_meter_sq += (double)v * v;
    }
    g_meter_frames += frames;
    g_meter_total += frames;
    if (g_meter_frames >= g_out_rate) {
        double rms = sqrt(g_meter_sq / (double)(g_meter_frames * 2)) / 32768.0;
        LOG("level: t=%2llus peak %.1f dBFS rms %.1f dBFS clips %d", (unsigned long long)(g_meter_total / g_out_rate),
            g_meter_peak ? 20 * log10(g_meter_peak / 32768.0) : -99.0, rms > 0 ? 20 * log10(rms) : -99.0, g_meter_clips);
        g_meter_frames = 0;
        g_meter_sq = 0;
        g_meter_peak = g_meter_clips = 0;
    }
}

static void applyGain(int16_t *pcm, size_t frames, int32_t g)
{
    if (g == 1 << 15) return;
    for (size_t i = 0; i < frames * 2; i++) {
        int32_t v = (pcm[i] * g + (1 << 14)) >> 15;
        pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}
static volatile int g_command;
static char g_quality[24] = "LOSSLESS";
static volatile u32 g_generation;  // bumps whenever what should play changes
static double g_seek_to = -1;      // pending seek, seconds
// Restored from the last run: the track shows paused at its place but isn't opened until Play.
static bool g_restored;
static double g_resume_at;  // where the next load starts (the restored place), 0 = the start

// Autoqueue: when the list ends, the radio of its last track's artist carries on (Luke, 18 Dec).
// The tracks join the end of the list, fetched as its last one plays.
static bool g_autoqueue;
static unsigned g_list_gen;        // bumps with every new list
static Thread g_auto_thread;
static bool g_auto_running;        // the thread needs joining
static volatile bool g_auto_busy;
static unsigned g_auto_gen;        // the list it is for
static char g_auto_seed[64], g_auto_artist[24];
static u64 g_auto_failed;          // when the last try failed
static char g_auto_hold[64];       // the queue was cleared during this track: nothing joins until it is ending

// Sleep timer: counts from when it is set, whatever plays. The music fades out over the last
// SLEEP_FADE_S, then pauses; the background player then puts the console to sleep, or the app
// where there is none or it could not (status.sleep_fired, sleep_failed).
#define SLEEP_FADE_S 300.0
static u64 g_sleep_at;   // system tick, 0 = off
static double g_sleep_fade = SLEEP_FADE_S;  // seconds of fade (a short timer has a shorter one)
static float g_sleep_gain = 1.f;

enum { CMD_NONE, CMD_LOAD };

static void setState(PlayerState s, const char *error)
{
    mutexLock(&g_lock);
    g_status.state = s;
    if (error) snprintf(g_status.error, sizeof g_status.error, "%s", error);
    else g_status.error[0] = 0;
    mutexUnlock(&g_lock);
}

// ---------------------------------------------------------------- decoding

static int ioRead(void *opaque, uint8_t *buf, int size)
{
    Source *s = opaque;
    int n = ringRead(&s->ring, buf, size);
    s->io_pos += n;
    return n > 0 ? n : AVERROR_EOF;
}

static int64_t ioSeek(void *opaque, int64_t offset, int whence)
{
    Source *s = opaque;
    int64_t size = s->ring.file_size;
    if (whence & AVSEEK_SIZE) return size > 0 ? size : -1;
    whence &= ~AVSEEK_FORCE;
    int64_t to = whence == SEEK_SET ? offset : whence == SEEK_CUR ? s->io_pos + offset
               : whence == SEEK_END && size > 0 ? size + offset : -1;
    if (to < 0 || (size > 0 && to > size)) return -1;
    if (to == s->io_pos) return to;
    // A short hop forward inside what is already downloaded: skip, no new request.
    if (to > s->io_pos && to - s->io_pos <= (int64_t)s->ring.size) {
        int64_t skip = to - s->io_pos;
        while (skip > 0) {
            int n = ringRead(&s->ring, NULL, skip > (1 << 20) ? (1 << 20) : (int)skip);
            if (n <= 0) break;
            skip -= n;
            s->io_pos += n;
        }
        if (s->io_pos == to) return to;
    }
    if (!fetchStart(s, to, 1)) return -1;
    s->io_pos = to;
    return to;
}

static void decoderClose(Decoder *d)
{
    if (d->fmt) avformat_close_input(&d->fmt);
    if (d->io) {
        av_freep(&d->io->buffer);
        avio_context_free(&d->io);
    }
    avcodec_free_context(&d->dec);
    swr_free(&d->swr);
    av_packet_free(&d->pkt);
    av_frame_free(&d->frame);
    free(d->out);
    memset(d, 0, sizeof *d);
}

static bool decoderOpen(Source *s, char *err, size_t err_size)
{
    Decoder *d = &s->d;
    memset(d, 0, sizeof *d);
    bool single = s->stream.url_count == 1;
    s->io_pos = s->ring.start;
    d->fmt = avformat_alloc_context();
    uint8_t *iobuf = av_malloc(64 * 1024);
    d->io = avio_alloc_context(iobuf, 64 * 1024, 0, s, ioRead, NULL, single ? ioSeek : NULL);
    if (!d->fmt || !d->io) {
        snprintf(err, err_size, "out of memory");
        return false;
    }
    d->io->seekable = single ? AVIO_SEEKABLE_NORMAL : 0;
    d->fmt->pb = d->io;
    d->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    const char *codec = s->stream.codec;
    const AVInputFormat *hint = NULL;
    if (strcasecmp(codec, "flac") == 0) hint = av_find_input_format("flac");
    if (strncmp(codec, "mp4a", 4) == 0 || strcasecmp(codec, "aac") == 0) hint = av_find_input_format("mov");
    if (!single) hint = av_find_input_format("mov");  // DASH: fragmented MP4 (FLAC or AAC inside)
    int rc = avformat_open_input(&d->fmt, NULL, hint, NULL);
    if (rc < 0) {
        snprintf(err, err_size, "can't read the stream (%s)", av_err2str(rc));
        d->fmt = NULL;  // freed by avformat_open_input
        return false;
    }
    rc = avformat_find_stream_info(d->fmt, NULL);
    if (rc < 0) LOG("player: find_stream_info: %s", av_err2str(rc));
    d->stream = av_find_best_stream(d->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (d->stream < 0) {
        snprintf(err, err_size, "no audio in the stream");
        return false;
    }
    AVCodecParameters *par = d->fmt->streams[d->stream]->codecpar;
    const AVCodec *c = avcodec_find_decoder(par->codec_id);
    if (!c) {
        snprintf(err, err_size, "no decoder for %s", avcodec_get_name(par->codec_id));
        return false;
    }
    d->dec = avcodec_alloc_context3(c);
    avcodec_parameters_to_context(d->dec, par);
    d->dec->thread_count = 1;
    if ((rc = avcodec_open2(d->dec, c, NULL)) < 0) {
        snprintf(err, err_size, "decoder failed (%s)", av_err2str(rc));
        return false;
    }
    AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
    AVChannelLayout in_layout;
    if (d->dec->ch_layout.nb_channels > 0)
        av_channel_layout_copy(&in_layout, &d->dec->ch_layout);
    else
        av_channel_layout_default(&in_layout, 2);
    rc = swr_alloc_set_opts2(&d->swr, &stereo, AV_SAMPLE_FMT_S16, (int)g_out_rate, &in_layout, d->dec->sample_fmt,
                             d->dec->sample_rate, 0, NULL);
    av_channel_layout_uninit(&in_layout);
    if (rc < 0 || swr_init(d->swr) < 0) {
        snprintf(err, err_size, "resampler failed");
        return false;
    }
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    AVStream *st = d->fmt->streams[d->stream];
    s->duration = st->duration > 0 && st->time_base.den ? st->duration * av_q2d(st->time_base) : s->track.duration;
    s->base_s = 0;
    s->frames_out = 0;
    s->take_pts = false;
    s->eof = false;
    s->fifo_n = 0;
    return true;
}

// Shows the source's format on the player.
static void publishFormat(Source *s)
{
    Decoder *d = &s->d;
    AVCodecParameters *par = d->fmt->streams[d->stream]->codecpar;
    mutexLock(&g_lock);
    bool aac = par->codec_id == AV_CODEC_ID_AAC;
    snprintf(g_status.codec, sizeof g_status.codec, "%s",
             par->codec_id == AV_CODEC_ID_FLAC ? "FLAC" : aac ? "AAC" : avcodec_get_name(par->codec_id));
    int bits = par->bits_per_raw_sample ? par->bits_per_raw_sample : s->stream.bit_depth;
    int rate = par->sample_rate ? par->sample_rate : s->stream.sample_rate;
    char khz[16];
    snprintf(khz, sizeof khz, rate % 1000 ? "%.1f" : "%.0f", rate / 1000.0);
    if (aac || !bits) {
        long kbps = par->bit_rate ? (long)(par->bit_rate / 1000) : d->fmt->bit_rate ? (long)(d->fmt->bit_rate / 1000) : 0;
        if (kbps) snprintf(g_status.format, sizeof g_status.format, "%ld kbps / %s kHz", kbps, khz);
        else snprintf(g_status.format, sizeof g_status.format, "%s kHz", khz);
    } else {
        snprintf(g_status.format, sizeof g_status.format, "%d-bit / %s kHz", bits, khz);
    }
    snprintf(g_status.quality, sizeof g_status.quality, "%s", s->stream.quality);
    if (s->duration > 0) g_status.duration = s->duration;
    mutexUnlock(&g_lock);
    LOG("player: decoding %s %s (%d ch)", g_status.codec, g_status.format, d->dec->ch_layout.nb_channels);
}

// Seeks the open decoder; for DASH it reopens at the right segment.
// base_s receives the time playback restarts from.
static bool doSeek(Source *s, double target, double *base_s)
{
    flushAudio();
    if (s->stream.url_count == 1) {
        AVStream *st = s->d.fmt->streams[s->d.stream];
        int64_t ts = (int64_t)(target / av_q2d(st->time_base));
        int rc = av_seek_frame(s->d.fmt, s->d.stream, ts, AVSEEK_FLAG_BACKWARD);
        if (rc < 0) {
            LOG("player: seek to %.1f failed: %s", target, av_err2str(rc));
            return false;
        }
        avcodec_flush_buffers(s->d.dec);
        *base_s = -1;  // taken from the next frame's timestamp
        return true;
    }
    // DASH: the segment that holds target.
    int segs = s->stream.url_count - 1, k = 0;
    while (s->stream.seg_start && k + 1 < segs && s->stream.seg_start[k + 1] <= target) k++;
    decoderClose(&s->d);
    if (!fetchStart(s, 0, k + 1)) return false;
    char err[256];
    double keep = s->duration;
    if (!decoderOpen(s, err, sizeof err)) {
        LOG("player: reopen after seek: %s", err);
        return false;
    }
    if (keep > 0) s->duration = keep;
    *base_s = s->stream.seg_start ? s->stream.seg_start[k] : 0;
    return true;
}

static void sourceClose(Source *s)
{
    decoderClose(&s->d);
    fetchStop(s);
    s->fifo_n = 0;
    s->eof = false;
}

// Decodes until the source holds want frames or its stream ends. false: interrupted.
static bool sourceFill(Source *s, int want, u32 generation)
{
    Decoder *d = &s->d;
    while (s->fifo_n < want && !s->eof) {
        if (g_generation != generation || !g_running) return false;
        int rc = av_read_frame(d->fmt, d->pkt);
        if (rc < 0) {
            avcodec_send_packet(d->dec, NULL);  // drain
        } else if (d->pkt->stream_index != d->stream) {
            av_packet_unref(d->pkt);
            continue;
        } else {
            avcodec_send_packet(d->dec, d->pkt);
            av_packet_unref(d->pkt);
        }
        while (avcodec_receive_frame(d->dec, d->frame) == 0) {
            if (s->take_pts) {
                int64_t pts = d->frame->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE) s->base_s = pts * av_q2d(d->fmt->streams[d->stream]->time_base);
                s->take_pts = false;
            }
            int max = (int)swr_get_out_samples(d->swr, d->frame->nb_samples);
            if (max > d->out_cap) {
                free(d->out);
                d->out = malloc((size_t)max * 2 * sizeof(int16_t));
                d->out_cap = d->out ? max : 0;
            }
            uint8_t *outp = (uint8_t *)d->out;
            int got = swr_convert(d->swr, &outp, d->out_cap, (const uint8_t **)d->frame->extended_data,
                                  d->frame->nb_samples);
            if (got > 0) {
                applyGain(d->out, (size_t)got, s->gain);
                if (s->fifo_n + got > s->fifo_cap) {
                    int cap = (s->fifo_n + got) * 2;
                    int16_t *m = realloc(s->fifo, (size_t)cap * 2 * sizeof(int16_t));
                    if (m) s->fifo = m, s->fifo_cap = cap;
                }
                if (s->fifo_n + got <= s->fifo_cap) {
                    memcpy(s->fifo + s->fifo_n * 2, d->out, (size_t)got * 2 * sizeof(int16_t));
                    s->fifo_n += got;
                }
            }
            av_frame_unref(d->frame);
        }
        if (rc < 0) {
            if (rc != AVERROR_EOF) LOG("player: read_frame: %s", av_err2str(rc));
            s->eof = true;
        }
    }
    return true;
}

static int sourceTake(Source *s, int16_t *out, int n)
{
    if (n > s->fifo_n) n = s->fifo_n;
    memcpy(out, s->fifo, (size_t)n * 2 * sizeof(int16_t));
    memmove(s->fifo, s->fifo + n * 2, (size_t)(s->fifo_n - n) * 2 * sizeof(int16_t));
    s->fifo_n -= n;
    s->frames_out += (u64)n;
    return n;
}

static double sourceTime(const Source *s) { return s->base_s + (double)s->frames_out / g_out_rate; }

// ---------------------------------------------------------------- the next track

// Near the end of a track the next one is opened on its own thread, so it can follow
// without a gap (gapless) or fade in over the end (crossfade).
enum { PREP_NONE, PREP_WORKING, PREP_READY, PREP_FAILED };
static Thread g_prep_thread;
static bool g_prep_running;
static volatile int g_prep_state;
static volatile bool g_prep_cancel;
static bool g_gapless = true;
static int g_crossfade;    // seconds, 0 = off
static bool g_keep_tail;   // the last track ended by itself: what is queued of it plays out
static volatile bool g_fading;  // a crossfade is playing both tracks
static char g_prep_id[64];      // the track prepStart was last asked for
// The next track opens this far into one (not only near its end), so Next starts it at once.
#define PRELOAD_S 4.0

static void prepMain(void *arg)
{
    Source *s = arg;
    char quality[24], err[256] = "";
    mutexLock(&g_lock);
    snprintf(quality, sizeof quality, "%s", g_quality);
    mutexUnlock(&g_lock);
    tidalStreamFree(&s->stream);
    s->ring.file_size = 0;
    bool ok = !g_prep_cancel && tidalStreamInfo(s->track.id, quality, &s->stream) && !g_prep_cancel;
    if (ok) {
        mutexLock(&g_lock);
        s->gain = computeGain(&s->stream);
        mutexUnlock(&g_lock);
        ok = fetchStart(s, 0, 1) && !g_prep_cancel;
    }
    if (ok && !decoderOpen(s, err, sizeof err)) ok = false;
    if (!ok) sourceClose(s);
    LOG("player: next track %s: %s %s", s->track.title, ok ? "ready" : "not ready", err);
    g_prep_state = ok ? PREP_READY : PREP_FAILED;
}

static void prepJoin(void)
{
    if (!g_prep_running) return;
    threadWaitForExit(&g_prep_thread);
    threadClose(&g_prep_thread);
    g_prep_running = false;
}

static void prepStart(const Item *next)
{
    Source *s = NXT;
    g_prep_state = PREP_FAILED;  // until it is under way
    if (!s->ring.data) return;
    sourceClose(s);
    s->track = *next;
    snprintf(g_prep_id, sizeof g_prep_id, "%s", next->id);
    g_prep_cancel = false;
    g_prep_state = PREP_WORKING;
    if (R_FAILED(threadCreate(&g_prep_thread, prepMain, s, NULL, 0x80000, 0x2C, -2))) {
        g_prep_state = PREP_FAILED;
        return;
    }
    if (R_FAILED(threadStart(&g_prep_thread))) {
        threadClose(&g_prep_thread);
        g_prep_state = PREP_FAILED;
        return;
    }
    g_prep_running = true;
}

// Drops the next track (and stops it, if a crossfade had started it).
static void prepCancel(void)
{
    if (g_prep_running) {
        g_prep_cancel = true;
        while (g_prep_state == PREP_WORKING) {
            ringAbort(&NXT->ring);
            svcSleepThread(10000000ull);
        }
        prepJoin();
    }
    sourceClose(NXT);
    g_prep_state = PREP_NONE;
    g_prep_cancel = false;
    g_prep_id[0] = 0;
}

// Takes the track opened early as the one to play, if it is `id` and ready (waiting for it if
// it is still opening). false: it's something else, failed, or was stopped.
static bool prepTake(const char *id, u32 generation)
{
    if (g_prep_state == PREP_NONE || strcmp(g_prep_id, id) != 0) return false;
    while (g_prep_state == PREP_WORKING && g_generation == generation && g_running) svcSleepThread(5000000ull);
    prepJoin();
    if (g_prep_state != PREP_READY || g_generation != generation) return false;
    mutexLock(&NXT->ring.lock);
    bool aborted = NXT->ring.abort || NXT->ring.failed;
    mutexUnlock(&NXT->ring.lock);
    if (aborted) return false;
    sourceClose(CUR);
    g_cur ^= 1;
    g_prep_state = PREP_NONE;
    g_prep_id[0] = 0;
    return true;
}

// What plays when this track ends by itself, without moving to it. false: nothing, or not
// known yet (a fresh shuffle at the end of the list).
static bool peekNextLocked(Item *out)
{
    if (g_repeat == REPEAT_ONE) {
        if (g_play_uq) *out = g_uq_item;
        else if (g_index >= 0 && g_index < g_queue_count) *out = g_queue[g_index];
        else return false;
        return true;
    }
    if (g_uq_count) {
        *out = g_uq[0];
        return true;
    }
    if (g_pos + 1 < g_order_count) {
        *out = g_queue[g_order[g_pos + 1]];
        return true;
    }
    if (g_order_count && g_repeat == REPEAT_ALL && !g_shuffle) {
        *out = g_queue[g_order[0]];
        return true;
    }
    return false;
}

// The next track takes over. false: the queue changed since it was opened, so it's dropped.
static bool beginNext(const char *how)
{
    Source *s = NXT;
    prepJoin();
    Item peek;
    mutexLock(&g_lock);
    bool ok = peekNextLocked(&peek) && strcmp(peek.id, s->track.id) == 0;
    if (ok) {
        if (g_repeat != REPEAT_ONE) advanceLocked(false);
        g_status.from_queue = g_play_uq;
        g_status.track = s->track;
        g_status.index = g_pos;
        g_status.count = g_queue_count;
        g_status.position = 0;
        g_status.duration = s->duration;
        g_status.buffered_pct = 0;
        g_status.error[0] = 0;
    }
    mutexUnlock(&g_lock);
    g_prep_state = PREP_NONE;
    if (!ok) {
        LOG("player: the queue changed, %s dropped", s->track.title);
        sourceClose(s);
        return false;
    }
    LOG("player: [%s] %s - %s", how, s->track.title, s->track.subtitle);
    publishFormat(s);
    meterReset();
    return true;
}

// Consecutive tracks of one album (a live or concept album): no crossfade, only gapless.
static bool albumRun(const Source *a, const Source *b)
{
    return a->track.album_id[0] && strcmp(a->track.album_id, b->track.album_id) == 0 &&
           a->track.disc == b->track.disc && a->track.track_no && b->track.track_no == a->track.track_no + 1;
}

// ---- autoqueue

static void autoMain(void *arg)
{
    (void)arg;
    tidalQuietThread();
    ItemList l = {0};
    bool ok = g_auto_artist[0] && tidalArtistRadio(g_auto_artist, &l) && l.count > 0;
    if (!ok) {  // no artist radio: the track's own
        itemListFree(&l);
        memset(&l, 0, sizeof l);
        ok = tidalTrackRadio(g_auto_seed, &l) && l.count > 0;
    }
    int added = 0;
    mutexLock(&g_lock);
    if (ok && g_auto_gen == g_list_gen && g_queue && g_order) {
        Item *q = realloc(g_queue, sizeof(Item) * (size_t)(g_queue_count + l.count));
        if (q) g_queue = q;
        int *o = realloc(g_order, sizeof(int) * (size_t)(g_order_count + l.count));
        if (o) g_order = o;
        for (int i = 0; q && o && i < l.count; i++) {
            const Item *it = &l.items[i];
            bool dup = it->kind != ITEM_TRACK || !it->available;
            for (int k = 0; k < g_queue_count && !dup; k++) dup = strcmp(g_queue[k].id, it->id) == 0;
            if (dup) continue;
            g_queue[g_queue_count] = *it;
            g_order[g_order_count++] = g_queue_count++;
            added++;
        }
        g_status.count = g_queue_count;
    }
    g_auto_failed = added ? 0 : armGetSystemTick();
    mutexUnlock(&g_lock);
    itemListFree(&l);
    LOG("player: autoqueue: %d track(s) of radio added", added);
    g_auto_busy = false;
}

static void autoJoin(void)
{
    if (!g_auto_running) return;
    threadWaitForExit(&g_auto_thread);
    threadClose(&g_auto_thread);
    g_auto_running = false;
}

// Starts the fetch if the list is running out (player thread). ending: the track is over or nearly.
static void autoTick(bool ending)
{
    if (g_auto_busy) return;
    autoJoin();
    mutexLock(&g_lock);
    bool want = g_autoqueue && g_repeat == REPEAT_OFF && g_queue && g_order_count && g_pos + 2 >= g_order_count &&
                (ending || strcmp(g_auto_hold, g_status.track.id) != 0) &&
                (!g_auto_failed || armTicksToNs(armGetSystemTick() - g_auto_failed) > 30000000000ull);
    if (want) {
        // After tracks already in it: from the last of the list, or (nothing new came) the one playing.
        const Item *seed = g_auto_failed && g_status.track.id[0] ? &g_status.track : &g_queue[g_order[g_order_count - 1]];
        snprintf(g_auto_seed, sizeof g_auto_seed, "%s", seed->id);
        snprintf(g_auto_artist, sizeof g_auto_artist, "%s", seed->artist_id);
        g_auto_gen = g_list_gen;
        LOG("player: the list is ending, fetching the radio of %s (%s)", seed->artist, seed->title);
    }
    mutexUnlock(&g_lock);
    if (!want) return;
    g_auto_busy = true;
    if (R_FAILED(threadCreate(&g_auto_thread, autoMain, NULL, NULL, 0x80000, 0x2C, -2))) {
        g_auto_busy = false;
        return;
    }
    g_auto_running = true;
    if (R_FAILED(threadStart(&g_auto_thread))) {
        threadClose(&g_auto_thread);
        g_auto_running = g_auto_busy = false;
    }
}

// ---- sleep timer (player thread)

// How loud the music is now: 1, or falling over the last minutes. Even steps to the ear.
static float sleepGainNow(void)
{
    u64 at = g_sleep_at, now = armGetSystemTick();
    if (!at) return 1.f;
    double left = at > now ? armTicksToNs(at - now) / 1e9 : 0;
    if (left >= g_sleep_fade) return 1.f;
    float x = (float)(left / g_sleep_fade);
    return x * x * x;
}

static void sleepTick(void)
{
    if (!g_sleep_at) return;
    mutexLock(&g_lock);
    u64 now = armGetSystemTick();
    if (g_sleep_at && now >= g_sleep_at && g_status.state != PLAYER_LOADING) {
        bool late = armTicksToNs(now - g_sleep_at) > 60000000000ull;  // the console slept through it
        g_sleep_at = 0;
        g_status.sleep_min = 0;
        if (!late) {
            if (g_status.state == PLAYER_PLAYING) g_status.state = PLAYER_PAUSED;
            g_status.sleep_fired++;
        }
        LOG("player: sleep timer %s", late ? "passed while asleep: dropped" : "done: paused");
    }
    mutexUnlock(&g_lock);
}

static void sleepFade(int16_t *pcm, size_t frames)
{
    float to = sleepGainNow(), from = g_sleep_gain;
    if (to > from + 0.1f) to = from + 0.1f;  // set again or switched off during the fade: back up gently
    g_sleep_gain = to;
    if (from >= 1.f && to >= 1.f) return;
    for (size_t i = 0; i < frames; i++) {
        float g = from + (to - from) * (float)i / (float)frames;
        pcm[2 * i] = (int16_t)lrintf(pcm[2 * i] * g);
        pcm[2 * i + 1] = (int16_t)lrintf(pcm[2 * i + 1] * g);
    }
}

// Plays until the list ends or what should play changes, moving on through the tracks that
// were opened early. Returns 1 if the last track ended by itself, 0 if interrupted, -1 on error.
#define MIX_FRAMES 1024
static int playLoop(u32 generation)
{
    static int16_t mix[MIX_FRAMES * 2], inc[MIX_FRAMES * 2];
    bool fading = false;
    int recheck = 0;
    double fade_total = 0, fade_done = 0;  // frames
    for (;;) {
        if (g_generation != generation || !g_running) return 0;
        sleepTick();
        Source *a = CUR, *b = NXT;
        mutexLock(&g_lock);
        bool paused = g_status.state == PLAYER_PAUSED;
        double seek = g_seek_to;
        g_seek_to = -1;
        bool gapless = g_gapless;
        int xf = g_crossfade;
        mutexUnlock(&g_lock);
        if (seek >= 0) {
            if (fading) {  // the seek is in the track fading in: the old one stops now
                sourceClose(a);
                g_cur ^= 1;
                a = CUR;
                fading = g_fading = false;
            }
            if (g_prep_state == PREP_FAILED) prepCancel();  // may be worth trying again later
            LOG("player: seek to %.1f s", seek);
            double base = 0;
            if (!doSeek(a, seek, &base)) return -1;
            a->fifo_n = 0;
            a->eof = false;
            a->frames_out = 0;
            a->take_pts = base < 0;
            a->base_s = base < 0 ? seek : base;
            mutexLock(&g_lock);
            g_status.position = seek;
            g_status.seeking = false;
            mutexUnlock(&g_lock);
            continue;
        }
        if (paused) {
            svcSleepThread(20000000ull);
            continue;
        }
        double t = sourceTime(a), dur = a->duration;
        static int auto_n;
        if (!fading && t > 2 && ++auto_n >= 32) {
            auto_n = 0;
            autoTick(dur > 0 && t > dur - xf - 45);
        }
        if (!fading && g_prep_state != PREP_WORKING && g_prep_state != PREP_NONE && ++recheck >= 64) {
            // The queue changed since the next track was opened: open the new one instead.
            recheck = 0;
            Item next;
            mutexLock(&g_lock);
            bool have = peekNextLocked(&next);
            mutexUnlock(&g_lock);
            if (have && strcmp(next.id, g_prep_id) != 0) {
                LOG("player: next track is now %s", next.title);
                prepCancel();
            } else if (have && g_prep_state == PREP_FAILED) {  // the network may be back
                static u64 again;
                u64 now = armGetSystemTick();
                if (armTicksToNs(now - again) > 10000000000ull) {
                    again = now;
                    prepCancel();
                }
            }
        }
        mutexLock(&g_lock);
        bool early = g_repeat != REPEAT_ONE;  // (repeating one track: it is already here)
        mutexUnlock(&g_lock);
        if (!fading && g_prep_state == PREP_NONE && dur > 0 &&
            ((early && t > PRELOAD_S) || ((gapless || xf) && t > dur - xf - 20))) {
            Item next;
            mutexLock(&g_lock);
            bool have = peekNextLocked(&next);
            mutexUnlock(&g_lock);
            if (have) prepStart(&next);
            else g_prep_state = PREP_FAILED;
        }
        if (xf && !fading && g_prep_state == PREP_READY && dur > 2 * xf && t >= dur - xf && !albumRun(a, b) &&
            beginNext("crossfade")) {
            fading = g_fading = true;
            fade_total = fmax((dur - t) * g_out_rate, g_out_rate * 0.5);
            fade_done = 0;
        }
        if (!sourceFill(a, MIX_FRAMES, generation)) return 0;
        int n = sourceTake(a, mix, MIX_FRAMES);
        if (fading) {
            if (n < MIX_FRAMES && a->eof) {  // ended early: the fade carries on over silence
                memset(mix + n * 2, 0, (size_t)(MIX_FRAMES - n) * 2 * sizeof(int16_t));
                n = MIX_FRAMES;
            }
            if (!sourceFill(b, n, generation)) return 0;
            int m = sourceTake(b, inc, n);
            if (m < n) memset(inc + m * 2, 0, (size_t)(n - m) * 2 * sizeof(int16_t));
            for (int i = 0; i < n; i++) {
                float k = (float)((fade_done + i) / fade_total);
                if (k > 1.f) k = 1.f;
                float ga = cosf(k * 1.5707963f), gb = sinf(k * 1.5707963f);  // equal power
                for (int c = 0; c < 2; c++) {
                    float v = mix[2 * i + c] * ga + inc[2 * i + c] * gb;
                    mix[2 * i + c] = (int16_t)(v > 32767.f ? 32767.f : v < -32768.f ? -32768.f : v);
                }
            }
            fade_done += n;
        }
        if (n > 0) {
            eqProcess(mix, (size_t)n, g_out_rate);
            sleepFade(mix, (size_t)n);
            meterFeed(mix, (size_t)n);
            writePcm(mix, (size_t)n);
            Source *shown = fading ? b : a;
            u64 ahead = framesAhead();
            double heard = shown->base_s + (shown->frames_out > ahead ? (double)(shown->frames_out - ahead) : 0) / g_out_rate;
            mutexLock(&g_lock);
            if (g_seek_to < 0) g_status.position = heard;
            if (shown->ring.file_size > 0)
                g_status.buffered_pct = (int)((shown->ring.start + (int64_t)shown->ring.written) * 100 / shown->ring.file_size);
            else if (shown->stream.url_count > 1)
                g_status.buffered_pct = 100;  // segments: not tracked
            mutexUnlock(&g_lock);
        }
        if (fading && fade_done >= fade_total) {
            sourceClose(a);
            g_cur ^= 1;
            fading = g_fading = false;
            continue;
        }
        if (n == 0 && a->eof) {
            submitFill();
            if (a->ring.failed) return -1;
            while (g_prep_state == PREP_WORKING && g_generation == generation && g_running) svcSleepThread(10000000ull);
            if ((gapless || xf) && g_prep_state == PREP_READY && beginNext("gapless")) {
                sourceClose(a);
                g_cur ^= 1;
                continue;
            }
            return 1;
        }
    }
}

static void playIndexRun(u32 generation);
static void playIndex(int index, u32 generation)
{
    Item track;
    mutexLock(&g_lock);
    if (!g_play_uq && (index < 0 || index >= g_queue_count)) {
        g_status.state = PLAYER_STOPPED;
        mutexUnlock(&g_lock);
        return;
    }
    track = g_play_uq ? g_uq_item : g_queue[index];
    if (!g_play_uq) g_index = index;
    g_status.from_queue = g_play_uq;
    g_status.track = track;
    g_status.index = g_pos;
    g_status.count = g_queue_count;
    g_status.position = 0;
    g_status.duration = track.duration;
    g_status.format[0] = g_status.codec[0] = g_status.quality[0] = 0;
    g_status.buffered_pct = 0;
    g_status.state = PLAYER_LOADING;
    g_status.ended = false;
    g_status.error[0] = 0;
    g_seek_to = -1;
    double resume = g_resume_at;
    g_resume_at = 0;
    if (resume > 0) g_status.position = resume;
    bool keep = g_keep_tail;
    g_keep_tail = false;
    char quality[24];
    snprintf(quality, sizeof quality, "%s", g_quality);
    mutexUnlock(&g_lock);

    LOG("player: [%s%d/%d] %s - %s", g_play_uq ? "queue, " : "", index + 1, g_queue_count, track.title, track.subtitle);
    g_fading = false;
    if (!keep) flushAudio();  // after a track ends by itself its last moments still play
    if (resume <= 0 && prepTake(track.id, generation)) {  // opened early: it starts now
        Source *s = CUR;
        s->track = track;
        LOG("player: %s was ready", track.title);
        publishFormat(s);
        meterReset();
        mutexLock(&g_lock);
        if (g_status.state == PLAYER_LOADING) g_status.state = PLAYER_PLAYING;
        g_status.duration = s->duration > 0 ? s->duration : track.duration;
        mutexUnlock(&g_lock);
        playIndexRun(generation);
        return;
    }
    prepCancel();
    Source *s = CUR;
    sourceClose(s);
    tidalStreamFree(&s->stream);
    s->ring.file_size = 0;
    s->track = track;
    for (u64 t0 = armGetSystemTick(); !tidalStreamInfo(track.id, quality, &s->stream);) {
        // No network (it is changing over): wait for it, as a download does.
        if (g_generation != generation || !g_running) return;
        if (strncmp(s->stream.error, "network", 7) != 0 || armTicksToNs(armGetSystemTick() - t0) > 60000000000ull) {
            setState(PLAYER_ERROR, s->stream.error);
            return;
        }
        for (int i = 0; i < 20 && g_generation == generation && g_running; i++) svcSleepThread(50000000ull);
    }
    if (g_generation != generation) return;
    mutexLock(&g_lock);
    s->gain = computeGain(&s->stream);
    mutexUnlock(&g_lock);
    meterReset();
    if (!fetchStart(s, 0, 1)) {
        setState(PLAYER_ERROR, "could not start the download");
        return;
    }
    char err[256] = "";
    if (!decoderOpen(s, err, sizeof err)) {
        LOG("player: %s", err);
        sourceClose(s);
        setState(PLAYER_ERROR, err);
        return;
    }
    publishFormat(s);
    mutexLock(&g_lock);
    if (resume > 0 && g_seek_to < 0) g_seek_to = resume;
    if (g_status.state == PLAYER_LOADING) g_status.state = PLAYER_PLAYING;
    mutexUnlock(&g_lock);
    playIndexRun(generation);
}

// Plays the track now in CUR, then moves on (or stops) when it ends.
static void playIndexRun(u32 generation)
{
    int ended = playLoop(generation);
    sourceClose(CUR);
    // The next track stays open for the next load to take (Next pressed), unless it was
    // already playing in a crossfade or this one failed.
    if (g_fading || ended != 0) prepCancel();
    g_fading = false;
    if (ended == 1 && g_generation == generation) {
        LOG("player: track ended at %.1f s", g_status.position);
        mutexLock(&g_lock);
        Item more;
        bool dry = g_autoqueue && g_repeat != REPEAT_ONE && !peekNextLocked(&more);
        mutexUnlock(&g_lock);
        if (dry) {  // the radio hasn't come yet (a short track, or a slow network)
            g_auto_failed = 0;
            autoTick(true);
            while (g_auto_busy && g_generation == generation && g_running) svcSleepThread(20000000ull);
            if (g_generation != generation) return;
        }
        mutexLock(&g_lock);
        if (g_repeat == REPEAT_ONE || advanceLocked(false)) {
            g_command = CMD_LOAD;
            g_keep_tail = true;
        } else {
            g_status.state = PLAYER_STOPPED;
            g_status.ended = true;
        }
        mutexUnlock(&g_lock);
    } else if (ended < 0 && g_generation == generation) {
        setState(PLAYER_ERROR, "playback failed (download or seek)");
    }
}

static void playerMain(void *arg)
{
    (void)arg;
    while (g_running) {
        mutexLock(&g_lock);
        int cmd = g_command;
        g_command = CMD_NONE;
        g_decoding = cmd == CMD_LOAD;
        int index = g_index;
        u32 gen = g_generation;
        mutexUnlock(&g_lock);
        if (cmd == CMD_LOAD) {
            playIndex(index, gen);
            mutexLock(&g_lock);
            g_decoding = false;
            condvarWakeAll(&g_idle);
            mutexUnlock(&g_lock);
        }
        else {
            sleepTick();
            svcSleepThread(20000000ull);
        }
    }
}

// ---------------------------------------------------------------- API

bool playerInit(void)
{
    LINKED(return true);
    mutexInit(&g_lock);
    condvarInit(&g_idle);
    mutexInit(&g_tap_lock);
    for (int i = 0; i < 2; i++) {
        mutexInit(&g_src[i].ring.lock);
        condvarInit(&g_src[i].ring.cv);
        g_src[i].ring.data = malloc(RING_SIZE);
        g_src[i].gain = 1 << 15;
    }
    if (!g_src[0].ring.data) return false;
    if (!g_src[1].ring.data) LOG("player: no memory for a second track: gapless and crossfade are off");
    for (int i = 0; i < AUDIO_BUFFERS; i++) {
        g_buf_mem[i] = memalign(0x1000, BUFFER_ALLOC);
        if (!g_buf_mem[i]) return false;
        memset(g_buf_mem[i], 0, BUFFER_ALLOC);
    }
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
        LOG("player: audoutInitialize failed: 0x%x", rc);
        return false;
    }
    g_out_rate = audoutGetSampleRate();
    LOG("player: audout %u Hz, %u ch, format %d", g_out_rate, audoutGetChannelCount(), audoutGetPcmFormat());
    if (R_FAILED(rc = audoutStartAudioOut())) {
        LOG("player: audoutStartAudioOut failed: 0x%x", rc);
        audoutExit();
        return false;
    }
    g_running = true;
    if (R_FAILED(threadCreate(&g_thread, playerMain, NULL, NULL, 0x80000, 0x2B, -2)) ||
        R_FAILED(threadStart(&g_thread))) {
        g_running = false;
        LOG("player: thread failed");
        return false;
    }
    return true;
}

void playerExit(void)
{
    LINKED(linkClose(); return);
    if (g_running) {
        g_running = false;
        g_generation++;
        ringAbort(&g_src[0].ring);
        ringAbort(&g_src[1].ring);
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
    }
    autoJoin();
    prepCancel();
    audoutStopAudioOut();
    audoutExit();
    free(g_queue);
    free(g_order);
    free(g_uq);
    for (int i = 0; i < 2; i++) {
        sourceClose(&g_src[i]);
        tidalStreamFree(&g_src[i].stream);
        free(g_src[i].ring.data);
        free(g_src[i].fifo);
    }
    for (int i = 0; i < AUDIO_BUFFERS; i++) free(g_buf_mem[i]);
}

// Stops what plays now: the download ends and the decoder sees the new generation.
void playerUndoDrop(void);
static void interruptLocked(void)
{
    g_generation++;
    g_keep_tail = false;
    g_restored = false;
    // The track opened early keeps downloading (Next may start it at once), unless it is
    // playing already in a crossfade.
    ringAbort(&CUR->ring);
    if (g_fading) ringAbort(&NXT->ring);
}

void playerPlayList(const Item *items, int count, int start)
{
    LINKED(lcall(LF_PLAYLIST, start, 0, 0, 0, NULL, items, count, NULL); return);
    mutexLock(&g_lock);
    free(g_queue);
    g_list_gen++;
    g_auto_failed = 0;
    g_auto_hold[0] = 0;
    g_queue = malloc(sizeof(Item) * (size_t)(count > 0 ? count : 1));
    g_queue_count = 0;
    int new_start = 0;
    for (int i = 0; i < count && g_queue; i++) {
        if (items[i].kind != ITEM_TRACK) continue;
        if (i == start) new_start = g_queue_count;
        g_queue[g_queue_count++] = items[i];
    }
    buildOrderLocked(start < 0 ? -1 : new_start);
    gotoPosLocked(g_pos);  // plays from the context (the user's queue waits until after this track)
    g_status.context[0] = 0;
    g_command = CMD_LOAD;
    g_status.state = PLAYER_LOADING;
    g_status.ended = false;
    interruptLocked();
    mutexUnlock(&g_lock);
}

void playerToggle(void)
{
    LINKED(L0(LF_TOGGLE); return);
    mutexLock(&g_lock);
    if (g_restored) {  // the track from the last run opens now, at its place
        g_resume_at = g_status.position;
        g_command = CMD_LOAD;
        g_status.state = PLAYER_LOADING;
        g_status.ended = false;
        interruptLocked();
    } else if (g_status.state == PLAYER_PLAYING) g_status.state = PLAYER_PAUSED;
    else if (g_status.state == PLAYER_PAUSED) g_status.state = PLAYER_PLAYING;
    else if (g_status.state == PLAYER_STOPPED || g_status.state == PLAYER_ERROR) {
        // At the end of the list, tracks queued since then play first.
        if (g_status.state == PLAYER_STOPPED && g_uq_count) uqPopLocked();
        if (g_queue_count || g_play_uq) {
            g_command = CMD_LOAD;
            interruptLocked();
        }
    }
    mutexUnlock(&g_lock);
}

void playerNext(void)
{
    LINKED(L0(LF_NEXT); return);
    mutexLock(&g_lock);
    if (advanceLocked(true)) {
        g_command = CMD_LOAD;
        g_status.state = PLAYER_LOADING;
        g_status.ended = false;
        interruptLocked();
    }
    mutexUnlock(&g_lock);
}

void playerPrev(void)
{
    LINKED(L0(LF_PREV); return);
    mutexLock(&g_lock);
    if (g_status.position < 3.0 && g_play_uq && g_order_count) {
        // Back from a queued track: it goes back to the front of the queue, and the
        // context's track before it plays again.
        uqInsertLocked(&g_uq_item, 1, 0);
        gotoPosLocked(g_pos);
        g_command = CMD_LOAD;
        g_status.state = PLAYER_LOADING;
        g_status.ended = false;
        interruptLocked();
    } else if (g_queue_count || g_play_uq) {
        if (g_status.position < 3.0 && !g_play_uq && (g_pos > 0 || g_repeat == REPEAT_ALL)) {
            gotoPosLocked(g_pos > 0 ? g_pos - 1 : g_order_count - 1);
            g_command = CMD_LOAD;
            g_status.state = PLAYER_LOADING;
            g_status.ended = false;
            interruptLocked();
        } else if (g_status.state == PLAYER_PLAYING || g_status.state == PLAYER_PAUSED) {
            g_seek_to = 0;  // back to the start of this one
            g_status.position = 0;
        } else {
            g_command = CMD_LOAD;
            interruptLocked();
        }
    }
    mutexUnlock(&g_lock);
}

void playerStop(void)
{
    LINKED(L0(LF_STOP); return);
    mutexLock(&g_lock);
    g_command = CMD_NONE;
    g_status.state = PLAYER_STOPPED;
    interruptLocked();
    while (g_decoding) condvarWait(&g_idle, &g_lock);
    g_command = CMD_NONE;
    g_status.state = PLAYER_STOPPED;
    if (g_running) flushAudio();
    mutexUnlock(&g_lock);
}

void playerResetAccount(void)
{
    LINKED(g_link_reset = true; L0(LF_RESET); return);
    playerStop();
    prepCancel();  // (the player thread is idle now)
    playerUndoDrop();
    mutexLock(&g_lock);
    free(g_queue);
    free(g_order);
    free(g_uq);
    g_queue = g_uq = NULL;
    g_order = NULL;
    g_queue_count = g_order_count = g_uq_count = g_uq_cap = g_pos = g_index = 0;
    g_play_uq = false;
    g_list_gen++;
    g_sleep_at = 0;
    g_uq_item = (Item){0};
    g_status = (PlayerStatus){0};
    mutexUnlock(&g_lock);
    mutexLock(&g_tap_lock);
    g_tap_written = 0;
    mutexUnlock(&g_tap_lock);
}

void playerSeek(double seconds)
{
    LINKED(lcall(LF_SEEK, 0, 0, 0, seconds, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    if (g_status.state == PLAYER_PLAYING || g_status.state == PLAYER_PAUSED) {
        if (seconds < 0) seconds = 0;
        if (g_status.duration > 0 && seconds > g_status.duration - 1) seconds = g_status.duration - 1;
        g_seek_to = seconds;
        g_status.position = seconds;
        g_status.seeking = true;
    }
    mutexUnlock(&g_lock);
}

void playerSetQuality(const char *quality)
{
    LINKED(lcall(LF_QUALITY, 0, 0, 0, 0, quality, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    snprintf(g_quality, sizeof g_quality, "%s", quality);
    mutexUnlock(&g_lock);
}

void playerSetShuffle(bool on)
{
    LINKED(lcall(LF_SHUFFLE, on, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_shuffle = on;
    bool playing = g_status.state != PLAYER_STOPPED || g_status.track.id[0];
    bool uq = g_play_uq;
    buildOrderLocked(g_queue_count && playing ? g_index : -1);
    g_play_uq = uq;  // a queued track playing keeps playing; the context reshuffles behind it
    g_status.index = g_pos;
    mutexUnlock(&g_lock);
}

void playerSetGapless(bool on)
{
    LINKED(lcall(LF_GAPLESS, on, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_gapless = on;
    mutexUnlock(&g_lock);
}

void playerSetCrossfade(int seconds)
{
    LINKED(lcall(LF_XFADE, seconds, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_crossfade = seconds < 0 ? 0 : seconds > 12 ? 12 : seconds;
    mutexUnlock(&g_lock);
}

void playerSetRepeat(int mode)
{
    LINKED(lcall(LF_REPEAT, mode, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_repeat = mode;
    g_status.repeat = mode;
    mutexUnlock(&g_lock);
}

void playerSetAutoqueue(bool on)
{
    LINKED(lcall(LF_AUTOQ, on, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_autoqueue = on;
    g_auto_failed = 0;
    mutexUnlock(&g_lock);
}

void playerSleepFailed(void)
{
    mutexLock(&g_lock);
    g_status.sleep_failed++;
    mutexUnlock(&g_lock);
}

void playerSetSleep(int seconds)
{
    LINKED(lcall(LF_SLEEP, seconds, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_sleep_fade = seconds > 0 && seconds / 3.0 < SLEEP_FADE_S ? seconds / 3.0 : SLEEP_FADE_S;
    g_sleep_at = seconds > 0 ? armGetSystemTick() + armNsToTicks((u64)seconds * 1000000000ull) : 0;
    g_status.sleep_min = seconds > 0 ? (seconds + 59) / 60 : 0;
    mutexUnlock(&g_lock);
    LOG("player: sleep timer %d s", seconds);
}

void playerSetNormalise(int mode)
{
    LINKED(lcall(LF_NORM, mode, 0, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    g_norm = mode;
    CUR->gain = computeGain(&CUR->stream);  // takes effect on the track playing now
    mutexUnlock(&g_lock);
}

void playerSetContextName(const char *name)
{
    LINKED(lcall(LF_CONTEXT, 0, 0, 0, 0, name, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    snprintf(g_status.context, sizeof g_status.context, "%s", name ? name : "");
    mutexUnlock(&g_lock);
}

int playerQueueAdd(const Item *items, int count, bool next)
{
    LINKED(return lcall(LF_QADD, next, 0, 0, 0, NULL, items, count, NULL));
    Item *keep = malloc(sizeof(Item) * (size_t)(count > 0 ? count : 1));
    int n = 0;
    for (int i = 0; keep && i < count; i++)
        if (items[i].kind == ITEM_TRACK && items[i].available) keep[n++] = items[i];
    mutexLock(&g_lock);
    int added = keep ? uqInsertLocked(keep, n, next ? 0 : g_uq_count) : 0;
    mutexUnlock(&g_lock);
    free(keep);
    LOG("player: %d track(s) %s the queue (%d in it)", added, next ? "at the front of" : "added to", g_uq_count);
    return added;
}

// Tracks of the context still to come.
static int upcomingLocked(void)
{
    int n = g_order_count - g_pos - 1;
    return n > 0 && g_order ? n : 0;
}

// Changes when anything in the queue does (the background player sends it to the app then).
unsigned playerQueueHash(void)
{
    LINKED(return linkQueueSeq());
    mutexLock(&g_lock);
    unsigned h = 2166136261u;
#define MIX(v) (h = (h ^ (unsigned)(v)) * 16777619u)
    MIX(g_pos), MIX(g_order_count), MIX(g_queue_count), MIX(g_uq_count), MIX(g_play_uq);
    MIX((uintptr_t)g_queue), MIX((uintptr_t)g_uq);
    for (int i = g_pos + 1; g_order && i < g_order_count; i++) MIX(g_order[i]);
    for (int i = 0; i < g_uq_count; i++)
        for (const char *c = g_uq[i].id; *c; c++) MIX(*c);
    for (int i = g_pos + 1; g_order && g_queue && i < g_order_count && i < g_pos + 4; i++)
        for (const char *c = g_queue[g_order[i]].id; *c; c++) MIX(*c);
#undef MIX
    mutexUnlock(&g_lock);
    return h;
}

int playerQueueItems(int section, int offset, Item *out, int max)
{
    LINKED(return linkQueueItems(section, offset, out, max));
    mutexLock(&g_lock);
    int total = section == QUEUE_USER ? g_uq_count : upcomingLocked();
    for (int i = 0; i < max && offset + i < total; i++) {
        if (offset + i < 0) continue;
        out[i] = section == QUEUE_USER ? g_uq[offset + i] : g_queue[g_order[g_pos + 1 + offset + i]];
    }
    mutexUnlock(&g_lock);
    return total;
}

void playerQueueJump(int section, int index)
{
    LINKED(lcall(LF_QJUMP, section, index, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    bool go = false;
    if (section == QUEUE_USER && index >= 0 && index < g_uq_count) {
        uqRemoveLocked(0, index);  // the ones skipped over leave the queue, as in TIDAL
        uqPopLocked();
        go = true;
    } else if (section == QUEUE_CONTEXT && index >= 0 && index < upcomingLocked()) {
        gotoPosLocked(g_pos + 1 + index);
        go = true;
    }
    if (go) {
        g_command = CMD_LOAD;
        g_status.state = PLAYER_LOADING;
        g_status.ended = false;
        interruptLocked();
    }
    mutexUnlock(&g_lock);
}

static void queueRemoveLocked(int section, int index)
{
    if (section == QUEUE_USER) {
        uqRemoveLocked(index, 1);
    } else if (index >= 0 && index < upcomingLocked()) {
        // Out of the context itself, so it stays gone when shuffle is switched.
        int pos = g_pos + 1 + index, qi = g_order[pos];
        memmove(g_order + pos, g_order + pos + 1, sizeof(int) * (size_t)(g_order_count - pos - 1));
        g_order_count--;
        memmove(g_queue + qi, g_queue + qi + 1, sizeof(Item) * (size_t)(g_queue_count - qi - 1));
        g_queue_count--;
        for (int i = 0; i < g_order_count; i++)
            if (g_order[i] > qi) g_order[i]--;
        if (g_index > qi) g_index--;
        g_status.count = g_queue_count;
    }
}

// ---- Undo: the queue as it was before the last remove or clear.
static struct {
    bool have;
    Item *queue, *uq;
    int *order;
    int queue_count, order_count, uq_count, pos, index;
    bool play_uq;
    char track[64];  // what was playing; the undo is only good while it still is
} g_undo;

void playerUndoDrop(void)
{
    LINKED(L0(LF_UNDODROP); return);
    mutexLock(&g_lock);
    free(g_undo.queue);
    free(g_undo.uq);
    free(g_undo.order);
    memset(&g_undo, 0, sizeof g_undo);
    mutexUnlock(&g_lock);
}

static void undoSaveLocked(void)
{
    free(g_undo.queue);
    free(g_undo.uq);
    free(g_undo.order);
    memset(&g_undo, 0, sizeof g_undo);
    g_undo.queue = malloc(sizeof(Item) * (size_t)(g_queue_count + 1));
    g_undo.uq = malloc(sizeof(Item) * (size_t)(g_uq_count + 1));
    g_undo.order = malloc(sizeof(int) * (size_t)(g_order_count + 1));
    if (!g_undo.queue || !g_undo.uq || !g_undo.order) return;
    if (g_queue) memcpy(g_undo.queue, g_queue, sizeof(Item) * (size_t)g_queue_count);
    if (g_uq) memcpy(g_undo.uq, g_uq, sizeof(Item) * (size_t)g_uq_count);
    if (g_order) memcpy(g_undo.order, g_order, sizeof(int) * (size_t)g_order_count);
    g_undo.queue_count = g_queue_count;
    g_undo.order_count = g_order_count;
    g_undo.uq_count = g_uq_count;
    g_undo.pos = g_pos;
    g_undo.index = g_index;
    g_undo.play_uq = g_play_uq;
    snprintf(g_undo.track, sizeof g_undo.track, "%s", g_status.track.id);
    g_undo.have = true;
}

bool playerQueueUndo(void)
{
    LINKED(return L0(LF_QUNDO) != 0);
    mutexLock(&g_lock);
    bool ok = g_undo.have && strcmp(g_undo.track, g_status.track.id) == 0 && g_undo.play_uq == g_play_uq &&
              (g_play_uq || g_undo.index < g_undo.queue_count);
    if (ok && g_undo.uq_count > g_uq_cap) {
        Item *m = realloc(g_uq, sizeof(Item) * (size_t)g_undo.uq_count);
        if (m) g_uq = m, g_uq_cap = g_undo.uq_count;
        else ok = false;
    }
    if (ok) {
        free(g_queue);
        free(g_order);
        g_queue = g_undo.queue;
        g_order = g_undo.order;
        g_queue_count = g_undo.queue_count;
        g_order_count = g_undo.order_count;
        g_pos = g_undo.pos;
        g_index = g_undo.index;
        memcpy(g_uq, g_undo.uq, sizeof(Item) * (size_t)g_undo.uq_count);
        g_uq_count = g_undo.uq_count;
        free(g_undo.uq);
        memset(&g_undo, 0, sizeof g_undo);
        g_status.count = g_queue_count;
        uqStatusLocked();
    }
    mutexUnlock(&g_lock);
    LOG("player: undo %s", ok ? "done" : "not possible");
    return ok;
}

bool playerPeekNext(Item *out)
{
    LINKED(return lcall(LF_PEEK, 0, 0, 0, 0, NULL, NULL, 0, out) != 0);
    mutexLock(&g_lock);
    bool ok = peekNextLocked(out);
    mutexUnlock(&g_lock);
    return ok;
}

void playerQueueRemove(int section, int index)
{
    LINKED(lcall(LF_QREMOVE, section, index, 0, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    undoSaveLocked();
    queueRemoveLocked(section, index);
    mutexUnlock(&g_lock);
}

bool playerQueueRemoveTag(long long tag)
{
    LINKED(return lcall(LF_QREMOVETAG, 0, 0, 0, (double)tag, NULL, NULL, 0, NULL) != 0);  // (tags fit a double exactly)
    bool found = false;
    mutexLock(&g_lock);
    for (int i = 0; tag && i < g_uq_count && !found; i++)
        if (g_uq[i].updated == tag) {
            uqRemoveLocked(i, 1);
            found = true;
        }
    mutexUnlock(&g_lock);
    return found;
}

bool playerQueueNext(int section, int index, const char *id)
{
    LINKED(return lcall(LF_QNEXT, section, index, 0, 0, id, NULL, 0, NULL) != 0);
    mutexLock(&g_lock);
    bool moved = false;
    if (index >= 0 && section == QUEUE_USER && index < g_uq_count && !strcmp(g_uq[index].id, id)) {
        Item item = g_uq[index];
        memmove(g_uq + 1, g_uq, (size_t)index * sizeof(Item));
        g_uq[0] = item;
        moved = true;
    } else if (index >= 0 && section == QUEUE_CONTEXT && index < upcomingLocked()) {
        Item *item = &g_queue[g_order[g_pos + 1 + index]];
        if (!strcmp(item->id, id) && uqInsertLocked(item, 1, 0)) {
            queueRemoveLocked(section, index);
            moved = true;
        }
    }
    mutexUnlock(&g_lock);
    return moved;
}

void playerQueueMove(int section, int index, int dir)
{
    LINKED(lcall(LF_QMOVE, section, index, dir, 0, NULL, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    int to = index + dir;
    if (section == QUEUE_USER && index >= 0 && index < g_uq_count && to >= 0 && to < g_uq_count) {
        Item t = g_uq[index];
        g_uq[index] = g_uq[to];
        g_uq[to] = t;
    } else if (section == QUEUE_CONTEXT && index >= 0 && index < upcomingLocked() && to >= 0 &&
               to < upcomingLocked()) {
        int a = g_pos + 1 + index, b = g_pos + 1 + to;
        if (g_shuffle) {
            int t = g_order[a];
            g_order[a] = g_order[b];
            g_order[b] = t;
        } else {  // in list order: move the tracks themselves, so the order stays when shuffle is switched
            Item t = g_queue[g_order[a]];
            g_queue[g_order[a]] = g_queue[g_order[b]];
            g_queue[g_order[b]] = t;
        }
    }
    mutexUnlock(&g_lock);
}

void playerQueueClear(void)
{
    LINKED(L0(LF_QCLEAR); return);
    mutexLock(&g_lock);
    undoSaveLocked();
    uqRemoveLocked(0, g_uq_count);
    snprintf(g_auto_hold, sizeof g_auto_hold, "%s", g_status.track.id);
    g_list_gen++;  // (a radio on its way is not wanted)
    // The rest of the list too; the track playing carries on (a next track opened early
    // for gapless no longer matches, so it is dropped).
    int n = upcomingLocked();
    if (n > 0) {
        int keep = g_pos + 1;
        bool *gone = calloc((size_t)g_queue_count, sizeof(bool));
        if (gone) {
            for (int p = keep; p < g_order_count; p++) gone[g_order[p]] = true;
            int *map = malloc(sizeof(int) * (size_t)g_queue_count);
            int k = 0;
            for (int i = 0; map && i < g_queue_count; i++) {
                map[i] = gone[i] ? -1 : k;
                if (!gone[i]) g_queue[k++] = g_queue[i];
            }
            if (map) {
                for (int p = 0; p < keep; p++) g_order[p] = map[g_order[p]];
                g_order_count = keep;
                g_queue_count = k;
                if (!g_play_uq || g_index < g_queue_count) g_index = g_order[g_pos];
                g_status.count = g_queue_count;
            }
            free(map);
            free(gone);
        }
    }
    LOG("player: queue cleared (%d from the list)", n);
    mutexUnlock(&g_lock);
}

// ---------------------------------------------------------------- saved between runs

#define SAVE_MAGIC 0x51325753u  // "SW2Q"
typedef struct {
    u32 magic, version, item_size;
    int queue_count, order_count, pos, index, uq_count;
    bool play_uq, shuffle;
    double position;
    char context[128];
    Item uq_item, track;
} SaveHead;

void playerSave(const char *path)
{
    LINKED(lcall(LF_SAVE, 0, 0, 0, 0, path, NULL, 0, NULL); return);
    mutexLock(&g_lock);
    SaveHead h = {.magic = SAVE_MAGIC, .version = 1, .item_size = sizeof(Item)};
    h.queue_count = g_queue_count;
    h.order_count = g_order ? g_order_count : 0;
    h.pos = g_pos;
    h.index = g_index;
    h.uq_count = g_uq_count;
    h.play_uq = g_play_uq;
    h.shuffle = g_shuffle;
    h.position = g_status.position;
    snprintf(h.context, sizeof h.context, "%s", g_status.context);
    h.uq_item = g_uq_item;
    h.track = g_status.track;
    bool any = h.track.id[0] && (g_play_uq || g_queue_count);
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = any ? fopen(tmp, "wb") : NULL;
    bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 &&
              fwrite(g_queue, sizeof(Item), (size_t)h.queue_count, f) == (size_t)h.queue_count &&
              fwrite(g_order, sizeof(int), (size_t)h.order_count, f) == (size_t)h.order_count &&
              fwrite(g_uq, sizeof(Item), (size_t)h.uq_count, f) == (size_t)h.uq_count;
    mutexUnlock(&g_lock);
    if (f) ok = fclose(f) == 0 && ok;
    remove(path);
    if (ok) ok = rename(tmp, path) == 0;
    else remove(tmp);
    LOG("player: %s", !any ? "nothing to save" : ok ? "saved the queue" : "couldn't save the queue");
}

bool playerRestore(const char *path)
{
    LINKED(  // at start the plugin is already playing what it has: that stays
        PlayerStatus st; linkStatus(&st);
        if (!g_link_reset && (st.track.id[0] || st.count)) return true;
        g_link_reset = false;
        return lcall(LF_RESTORE, 0, 0, 0, 0, path, NULL, 0, NULL) != 0);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    SaveHead h;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == SAVE_MAGIC && h.version == 1 &&
              h.item_size == sizeof(Item) && h.queue_count >= 0 && h.queue_count < 100000 && h.uq_count >= 0 &&
              h.uq_count < 100000 && h.order_count >= 0 && h.order_count <= h.queue_count && h.track.id[0];
    Item *q = NULL, *uq = NULL;
    int *order = NULL;
    if (ok) {
        q = malloc(sizeof(Item) * (size_t)(h.queue_count + 1));
        order = malloc(sizeof(int) * (size_t)(h.queue_count + 1));
        uq = malloc(sizeof(Item) * (size_t)(h.uq_count + 1));
        ok = q && order && uq && fread(q, sizeof(Item), (size_t)h.queue_count, f) == (size_t)h.queue_count &&
             fread(order, sizeof(int), (size_t)h.order_count, f) == (size_t)h.order_count &&
             fread(uq, sizeof(Item), (size_t)h.uq_count, f) == (size_t)h.uq_count;
        for (int i = 0; ok && i < h.order_count; i++) ok = order[i] >= 0 && order[i] < h.queue_count;
        if (ok && !h.play_uq) ok = h.pos >= 0 && h.pos < h.order_count;
    }
    fclose(f);
    if (!ok) {
        free(q);
        free(order);
        free(uq);
        LOG("player: the saved queue couldn't be read");
        return false;
    }
    mutexLock(&g_lock);
    free(g_queue);
    free(g_order);
    free(g_uq);
    g_list_gen++;
    g_queue = q;
    g_queue_count = h.queue_count;
    g_order = order;
    g_order_count = h.order_count;
    g_pos = h.pos >= 0 && h.pos < h.order_count ? h.pos : 0;
    g_index = h.order_count ? g_order[g_pos] : 0;
    g_uq = uq;
    g_uq_count = g_uq_cap = h.uq_count;
    g_play_uq = h.play_uq;
    g_uq_item = h.uq_item;
    g_shuffle = h.shuffle;
    g_status.shuffle = g_shuffle;
    g_status.track = h.track;
    g_status.position = h.position > 0 ? h.position : 0;
    g_status.duration = h.track.duration;
    g_status.from_queue = g_play_uq;
    g_status.index = g_pos;
    g_status.count = g_queue_count;
    snprintf(g_status.context, sizeof g_status.context, "%s", h.context);
    uqStatusLocked();
    g_status.state = PLAYER_PAUSED;
    g_restored = true;
    mutexUnlock(&g_lock);
    LOG("player: restored the queue (%d + %d tracks) at %.0f s", h.queue_count, h.uq_count, h.position);
    return true;
}

void playerStatus(PlayerStatus *out)
{
    LINKED(linkStatus(out); return);
    mutexLock(&g_lock);
    *out = g_status;
    u64 now = armGetSystemTick();
    out->sleep_left = g_sleep_at > now ? (int)(armTicksToNs(g_sleep_at - now) / 1000000000ull) + 1 : 0;
    mutexUnlock(&g_lock);
}

// ---------------------------------------------------------------- audio capability probe

// Asks audout for other rates/channel counts on a throwaway session and logs what
// it gives back; also what audctl says about the output. For finding out whether
// hi-res can reach HDMI. Doesn't touch the session the player uses.
void playerProbeAudio(void)
{
    LINKED(return);
    char names[8 * 0x100] = {0};
    u32 count = 0;
    Result rc = audoutListAudioOuts(names, 8, &count);
    LOG("probe: audout devices rc=0x%x count=%u", rc, count);
    for (u32 i = 0; i < count && i < 8; i++) LOG("probe:   device '%s'", names + i * 0x100);
    static const u32 rates[] = {44100, 48000, 96000, 192000};
    static const u32 chans[] = {2, 6};
    Service *srv = audoutGetServiceSession();
    for (u32 d = 0; d < (count ? count : 1) && d < 2; d++)
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 2; c++) {
                char in_name[0x100] = {0}, out_name[0x100] = {0};
                if (count) snprintf(in_name, sizeof in_name, "%s", names + d * 0x100);
                const struct {
                    u32 sample_rate;
                    u32 channel_count;
                    u64 aruid;
                } in = {rates[r], chans[c] << 16, appletGetAppletResourceUserId()};
                struct {
                    u32 sample_rate, channel_count, pcm_format, state;
                } out = {0};
                Service tmp = {0};
                rc = serviceDispatchInOut(srv, 3, in, out,
                                          .buffer_attrs = {SfBufferAttr_HipcAutoSelect | SfBufferAttr_In,
                                                           SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out},
                                          .buffers = {{in_name, 0x100}, {out_name, 0x100}}, .in_send_pid = true,
                                          .in_num_handles = 1, .in_handles = {CUR_PROCESS_HANDLE},
                                          .out_num_objects = 1, .out_objects = &tmp);
                LOG("probe: open '%s' %u Hz %u ch -> rc=0x%x got %u Hz, ch 0x%x, format %u ('%s')", in_name, rates[r],
                    chans[c], rc, out.sample_rate, out.channel_count, out.pcm_format, out_name);
                if (R_SUCCEEDED(rc)) serviceClose(&tmp);
            }
    if (R_SUCCEEDED(audctlInitialize())) {
        AudioTarget t = 0;
        AudioOutputMode m = 0;
        Result r1 = audctlGetActiveOutputTarget(&t);
        Result r2 = audctlGetAudioOutputMode(&m, AudioTarget_Tv);
        LOG("probe: audctl active target %d (rc 0x%x), TV output mode %d (rc 0x%x)", t, r1, m, r2);
        Result r3 = audctlGetOutputModeSetting(&m, AudioTarget_Tv);
        LOG("probe: audctl TV output mode setting %d (rc 0x%x)", m, r3);
        audctlExit();
    } else {
        LOG("probe: audctl not available");
    }
}
