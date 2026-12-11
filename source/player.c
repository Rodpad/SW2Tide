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

#define RING_SIZE (16 * 1024 * 1024)
#define AUDIO_BUFFERS 4
#define BUFFER_FRAMES 3072
#define BUFFER_BYTES (BUFFER_FRAMES * 2 * sizeof(int16_t))
#define BUFFER_ALLOC ((BUFFER_BYTES + 0xfff) & ~0xfff)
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

static Ring g_ring;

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

static Thread g_fetch_thread;
static bool g_fetch_running;
static TidalStream g_stream;
static int g_fetch_first_media;  // DASH: first media segment to fetch (index into urls, >= 1)
static size_t g_url_written;     // bytes of the current URL received (for resuming)

static size_t onBody(char *p, size_t size, size_t n, void *user)
{
    (void)user;
    size_t done = ringWrite(&g_ring, (const uint8_t *)p, size * n);
    g_url_written += done;
    return done;
}

static int onProgress(void *user, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    int64_t *range_start = user;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    if (dltotal > 0 && g_stream.url_count == 1 && g_ring.file_size <= 0) {
        mutexLock(&g_ring.lock);
        g_ring.file_size = *range_start + (int64_t)dltotal;
        mutexUnlock(&g_ring.lock);
    }
    return g_ring.abort ? 1 : 0;
}

static bool fetchUrl(CURL *c, const char *url, int64_t offset)
{
    g_url_written = 0;
    for (int attempt = 0; attempt < 5 && !g_ring.abort; attempt++) {
        int64_t from = offset + (int64_t)g_url_written;
        char range[48];
        curl_easy_reset(c);
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 20L);
        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, onProgress);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &from);
        if (from > 0) {
            snprintf(range, sizeof range, "%lld-", (long long)from);
            curl_easy_setopt(c, CURLOPT_RANGE, range);
        }
        CURLcode rc = curl_easy_perform(c);
        if (rc == CURLE_OK) return true;
        if (g_ring.abort) return false;
        // Carries on from where it broke (HTTP range), so nothing is repeated.
        LOG("player: download broke at %lld (%s), resuming (try %d)", (long long)(offset + g_url_written),
            curl_easy_strerror(rc), attempt + 1);
        svcSleepThread(500000000ull);
    }
    return false;
}

static void fetchMain(void *arg)
{
    (void)arg;
    CURL *c = curl_easy_init();
    u64 t0 = armGetSystemTick();
    bool ok = c != NULL;
    if (ok && g_stream.url_count == 1) {
        ok = fetchUrl(c, g_stream.urls[0], g_ring.start);
    } else if (ok) {
        ok = fetchUrl(c, g_stream.urls[0], 0);  // init segment
        for (int i = g_fetch_first_media; ok && i < g_stream.url_count && !g_ring.abort; i++)
            ok = fetchUrl(c, g_stream.urls[i], 0);
    }
    if (c) curl_easy_cleanup(c);
    double s = armTicksToNs(armGetSystemTick() - t0) / 1e9;
    if (!g_ring.abort)
        LOG("player: downloaded %zu KB in %.1f s (%.0f KB/s)%s", g_ring.written / 1024, s,
            s > 0 ? g_ring.written / 1024.0 / s : 0, ok ? "" : " - FAILED");
    mutexLock(&g_ring.lock);
    g_ring.failed = !ok && !g_ring.abort;
    g_ring.eof = true;
    condvarWakeAll(&g_ring.cv);
    mutexUnlock(&g_ring.lock);
}

static void fetchStop(void)
{
    if (!g_fetch_running) return;
    mutexLock(&g_ring.lock);
    g_ring.abort = true;
    condvarWakeAll(&g_ring.cv);
    mutexUnlock(&g_ring.lock);
    threadWaitForExit(&g_fetch_thread);
    threadClose(&g_fetch_thread);
    g_fetch_running = false;
}

static bool fetchStart(int64_t offset, int first_media)
{
    fetchStop();
    ringReset(&g_ring, offset);
    g_fetch_first_media = first_media < 1 ? 1 : first_media;
    if (R_FAILED(threadCreate(&g_fetch_thread, fetchMain, NULL, NULL, 0x40000, 0x2C, -2))) return false;
    if (R_FAILED(threadStart(&g_fetch_thread))) {
        threadClose(&g_fetch_thread);
        return false;
    }
    g_fetch_running = true;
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
static volatile int32_t g_gain = 1 << 15;  // normalisation gain, 1.0 = 1 << 15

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

static void computeGain(const TidalStream *st)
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
    g_gain = (int32_t)(g * 32768.f + 0.5f);
    if (have) LOG("player: normalise %s %.2f dB (peak %.3f) -> x%.3f", g_norm == NORM_ALBUM ? "album" : "track", db, peak, g);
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

static void applyGain(int16_t *pcm, size_t frames)
{
    int32_t g = g_gain;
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

static int64_t g_io_pos;  // file offset the decoder has read up to

static int ioRead(void *opaque, uint8_t *buf, int size)
{
    (void)opaque;
    int n = ringRead(&g_ring, buf, size);
    g_io_pos += n;
    return n > 0 ? n : AVERROR_EOF;
}

static int64_t ioSeek(void *opaque, int64_t offset, int whence)
{
    (void)opaque;
    int64_t size = g_ring.file_size;
    if (whence & AVSEEK_SIZE) return size > 0 ? size : -1;
    whence &= ~AVSEEK_FORCE;
    int64_t to = whence == SEEK_SET ? offset : whence == SEEK_CUR ? g_io_pos + offset
               : whence == SEEK_END && size > 0 ? size + offset : -1;
    if (to < 0 || (size > 0 && to > size)) return -1;
    if (to == g_io_pos) return to;
    // A short hop forward inside what is already downloaded: skip, no new request.
    if (to > g_io_pos && to - g_io_pos <= (int64_t)g_ring.size) {
        int64_t skip = to - g_io_pos;
        while (skip > 0) {
            int n = ringRead(&g_ring, NULL, skip > (1 << 20) ? (1 << 20) : (int)skip);
            if (n <= 0) break;
            skip -= n;
            g_io_pos += n;
        }
        if (g_io_pos == to) return to;
    }
    if (!fetchStart(to, 1)) return -1;
    g_io_pos = to;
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

static bool decoderOpen(Decoder *d, char *err, size_t err_size)
{
    memset(d, 0, sizeof *d);
    bool single = g_stream.url_count == 1;
    g_io_pos = g_ring.start;
    d->fmt = avformat_alloc_context();
    uint8_t *iobuf = av_malloc(64 * 1024);
    d->io = avio_alloc_context(iobuf, 64 * 1024, 0, NULL, ioRead, NULL, single ? ioSeek : NULL);
    if (!d->fmt || !d->io) {
        snprintf(err, err_size, "out of memory");
        return false;
    }
    d->io->seekable = single ? AVIO_SEEKABLE_NORMAL : 0;
    d->fmt->pb = d->io;
    d->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    const char *codec = g_stream.codec;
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

    mutexLock(&g_lock);
    AVStream *st = d->fmt->streams[d->stream];
    bool aac = par->codec_id == AV_CODEC_ID_AAC;
    snprintf(g_status.codec, sizeof g_status.codec, "%s",
             par->codec_id == AV_CODEC_ID_FLAC ? "FLAC" : aac ? "AAC" : avcodec_get_name(par->codec_id));
    int bits = par->bits_per_raw_sample ? par->bits_per_raw_sample : g_stream.bit_depth;
    int rate = par->sample_rate ? par->sample_rate : g_stream.sample_rate;
    char khz[16];
    snprintf(khz, sizeof khz, rate % 1000 ? "%.1f" : "%.0f", rate / 1000.0);
    if (aac || !bits) {
        long kbps = par->bit_rate ? (long)(par->bit_rate / 1000) : d->fmt->bit_rate ? (long)(d->fmt->bit_rate / 1000) : 0;
        if (kbps) snprintf(g_status.format, sizeof g_status.format, "%ld kbps / %s kHz", kbps, khz);
        else snprintf(g_status.format, sizeof g_status.format, "%s kHz", khz);
    } else {
        snprintf(g_status.format, sizeof g_status.format, "%d-bit / %s kHz", bits, khz);
    }
    snprintf(g_status.quality, sizeof g_status.quality, "%s", g_stream.quality);
    if (st->duration > 0 && st->time_base.den) g_status.duration = st->duration * av_q2d(st->time_base);
    mutexUnlock(&g_lock);
    LOG("player: decoding %s %s (%d ch)", g_status.codec, g_status.format, d->dec->ch_layout.nb_channels);
    return true;
}

// Seeks the open decoder; for DASH it reopens at the right segment.
// base_s receives the time playback restarts from.
static bool doSeek(Decoder *d, double target, double *base_s)
{
    flushAudio();
    if (g_stream.url_count == 1) {
        AVStream *st = d->fmt->streams[d->stream];
        int64_t ts = (int64_t)(target / av_q2d(st->time_base));
        int rc = av_seek_frame(d->fmt, d->stream, ts, AVSEEK_FLAG_BACKWARD);
        if (rc < 0) {
            LOG("player: seek to %.1f failed: %s", target, av_err2str(rc));
            return false;
        }
        avcodec_flush_buffers(d->dec);
        *base_s = -1;  // taken from the next frame's timestamp
        return true;
    }
    // DASH: the segment that holds target.
    int segs = g_stream.url_count - 1, k = 0;
    while (g_stream.seg_start && k + 1 < segs && g_stream.seg_start[k + 1] <= target) k++;
    decoderClose(d);
    if (!fetchStart(0, k + 1)) return false;
    char err[256];
    if (!decoderOpen(d, err, sizeof err)) {
        LOG("player: reopen after seek: %s", err);
        return false;
    }
    *base_s = g_stream.seg_start ? g_stream.seg_start[k] : 0;
    return true;
}

// Decodes until the stream ends or what should play changes.
// Returns 1 if the track ended by itself, 0 if interrupted, -1 on error.
static int decodeTrack(Decoder *d, u32 generation)
{
    double base_s = 0;  // time of the first frame since the last (re)start
    u64 frames_out = 0;
    bool take_pts = false;
    for (;;) {
        if (g_generation != generation || !g_running) return 0;
        mutexLock(&g_lock);
        bool paused = g_status.state == PLAYER_PAUSED;
        double seek = g_seek_to;
        g_seek_to = -1;
        mutexUnlock(&g_lock);
        if (seek >= 0) {
            LOG("player: seek to %.1f s", seek);
            double b = 0;
            if (!doSeek(d, seek, &b)) return -1;
            if (b < 0) {
                take_pts = true;
                base_s = seek;
            } else {
                base_s = b;
                take_pts = false;
            }
            frames_out = 0;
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
            if (take_pts) {
                int64_t pts = d->frame->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE) base_s = pts * av_q2d(d->fmt->streams[d->stream]->time_base);
                take_pts = false;
            }
            int want = (int)swr_get_out_samples(d->swr, d->frame->nb_samples);
            if (want > d->out_cap) {
                free(d->out);
                d->out = malloc((size_t)want * 2 * sizeof(int16_t));
                d->out_cap = d->out ? want : 0;
            }
            uint8_t *outp = (uint8_t *)d->out;
            int got = swr_convert(d->swr, &outp, d->out_cap, (const uint8_t **)d->frame->extended_data,
                                  d->frame->nb_samples);
            if (got > 0) {
                eqProcess(d->out, (size_t)got, g_out_rate);
                applyGain(d->out, (size_t)got);
                meterFeed(d->out, (size_t)got);
                writePcm(d->out, (size_t)got);
                frames_out += (u64)got;
                u64 ahead = framesAhead();
                double heard = base_s + (frames_out > ahead ? (double)(frames_out - ahead) : 0) / g_out_rate;
                mutexLock(&g_lock);
                if (g_seek_to < 0) g_status.position = heard;
                if (g_ring.file_size > 0)
                    g_status.buffered_pct = (int)((g_ring.start + (int64_t)g_ring.written) * 100 / g_ring.file_size);
                else if (g_stream.url_count > 1)
                    g_status.buffered_pct = 100;  // segments: not tracked
                mutexUnlock(&g_lock);
            }
            av_frame_unref(d->frame);
            if (g_generation != generation) return 0;
        }
        if (rc < 0) {
            if (rc != AVERROR_EOF) LOG("player: read_frame: %s", av_err2str(rc));
            submitFill();
            return g_ring.failed ? -1 : 1;
        }
    }
}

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
    g_status.error[0] = 0;
    g_seek_to = -1;
    char quality[24];
    snprintf(quality, sizeof quality, "%s", g_quality);
    mutexUnlock(&g_lock);

    LOG("player: [%s%d/%d] %s - %s", g_play_uq ? "queue, " : "", index + 1, g_queue_count, track.title, track.subtitle);
    flushAudio();
    tidalStreamFree(&g_stream);
    g_ring.file_size = 0;
    if (!tidalStreamInfo(track.id, quality, &g_stream)) {
        setState(PLAYER_ERROR, g_stream.error);
        return;
    }
    if (g_generation != generation) return;
    mutexLock(&g_lock);
    computeGain(&g_stream);
    mutexUnlock(&g_lock);
    meterReset();
    if (!fetchStart(0, 1)) {
        setState(PLAYER_ERROR, "could not start the download");
        return;
    }
    Decoder d;
    char err[256] = "";
    if (!decoderOpen(&d, err, sizeof err)) {
        LOG("player: %s", err);
        decoderClose(&d);
        fetchStop();
        setState(PLAYER_ERROR, err);
        return;
    }
    mutexLock(&g_lock);
    if (g_status.state == PLAYER_LOADING) g_status.state = PLAYER_PLAYING;
    mutexUnlock(&g_lock);
    int ended = decodeTrack(&d, generation);
    decoderClose(&d);
    fetchStop();
    if (ended == 1 && g_generation == generation) {
        LOG("player: track ended at %.1f s", g_status.position);
        mutexLock(&g_lock);
        if (g_repeat == REPEAT_ONE || advanceLocked(false)) {
            g_command = CMD_LOAD;
        } else {
            g_status.state = PLAYER_STOPPED;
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
        int index = g_index;
        u32 gen = g_generation;
        mutexUnlock(&g_lock);
        if (cmd == CMD_LOAD) playIndex(index, gen);
        else svcSleepThread(20000000ull);
    }
}

// ---------------------------------------------------------------- API

bool playerInit(void)
{
    mutexInit(&g_lock);
    mutexInit(&g_tap_lock);
    mutexInit(&g_ring.lock);
    condvarInit(&g_ring.cv);
    g_ring.data = malloc(RING_SIZE);
    if (!g_ring.data) return false;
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
    if (g_running) {
        g_running = false;
        g_generation++;
        mutexLock(&g_ring.lock);
        g_ring.abort = true;
        condvarWakeAll(&g_ring.cv);
        mutexUnlock(&g_ring.lock);
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
    }
    fetchStop();
    audoutStopAudioOut();
    audoutExit();
    tidalStreamFree(&g_stream);
    free(g_queue);
    free(g_order);
    free(g_uq);
    free(g_ring.data);
    for (int i = 0; i < AUDIO_BUFFERS; i++) free(g_buf_mem[i]);
}

// Stops what plays now: the download ends and the decoder sees the new generation.
static void interruptLocked(void)
{
    g_generation++;
    mutexLock(&g_ring.lock);
    g_ring.abort = true;
    condvarWakeAll(&g_ring.cv);
    mutexUnlock(&g_ring.lock);
}

void playerPlayList(const Item *items, int count, int start)
{
    mutexLock(&g_lock);
    free(g_queue);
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
    interruptLocked();
    mutexUnlock(&g_lock);
}

void playerToggle(void)
{
    mutexLock(&g_lock);
    if (g_status.state == PLAYER_PLAYING) g_status.state = PLAYER_PAUSED;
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
    mutexLock(&g_lock);
    if (advanceLocked(true)) {
        g_command = CMD_LOAD;
        g_status.state = PLAYER_LOADING;
        interruptLocked();
    }
    mutexUnlock(&g_lock);
}

void playerPrev(void)
{
    mutexLock(&g_lock);
    if (g_status.position < 3.0 && g_play_uq && g_order_count) {
        // Back from a queued track: it goes back to the front of the queue, and the
        // context's track before it plays again.
        uqInsertLocked(&g_uq_item, 1, 0);
        gotoPosLocked(g_pos);
        g_command = CMD_LOAD;
        g_status.state = PLAYER_LOADING;
        interruptLocked();
    } else if (g_queue_count || g_play_uq) {
        if (g_status.position < 3.0 && !g_play_uq && (g_pos > 0 || g_repeat == REPEAT_ALL)) {
            gotoPosLocked(g_pos > 0 ? g_pos - 1 : g_order_count - 1);
            g_command = CMD_LOAD;
            g_status.state = PLAYER_LOADING;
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
    mutexLock(&g_lock);
    g_status.state = PLAYER_STOPPED;
    interruptLocked();
    mutexUnlock(&g_lock);
}

void playerSeek(double seconds)
{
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
    mutexLock(&g_lock);
    snprintf(g_quality, sizeof g_quality, "%s", quality);
    mutexUnlock(&g_lock);
}

void playerSetShuffle(bool on)
{
    mutexLock(&g_lock);
    g_shuffle = on;
    bool playing = g_status.state != PLAYER_STOPPED || g_status.track.id[0];
    bool uq = g_play_uq;
    buildOrderLocked(g_queue_count && playing ? g_index : -1);
    g_play_uq = uq;  // a queued track playing keeps playing; the context reshuffles behind it
    g_status.index = g_pos;
    mutexUnlock(&g_lock);
}

void playerSetRepeat(int mode)
{
    mutexLock(&g_lock);
    g_repeat = mode;
    g_status.repeat = mode;
    mutexUnlock(&g_lock);
}

void playerSetNormalise(int mode)
{
    mutexLock(&g_lock);
    g_norm = mode;
    computeGain(&g_stream);  // takes effect on the track playing now
    mutexUnlock(&g_lock);
}

void playerSetContextName(const char *name)
{
    mutexLock(&g_lock);
    snprintf(g_status.context, sizeof g_status.context, "%s", name ? name : "");
    mutexUnlock(&g_lock);
}

int playerQueueAdd(const Item *items, int count, bool next)
{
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

int playerQueueItems(int section, int offset, Item *out, int max)
{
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
        interruptLocked();
    }
    mutexUnlock(&g_lock);
}

void playerQueueRemove(int section, int index)
{
    mutexLock(&g_lock);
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
    mutexUnlock(&g_lock);
}

void playerQueueMove(int section, int index, int dir)
{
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
    mutexLock(&g_lock);
    uqRemoveLocked(0, g_uq_count);
    mutexUnlock(&g_lock);
}

void playerStatus(PlayerStatus *out)
{
    mutexLock(&g_lock);
    *out = g_status;
    mutexUnlock(&g_lock);
}

// ---------------------------------------------------------------- audio capability probe

// Asks audout for other rates/channel counts on a throwaway session and logs what
// it gives back; also what audctl says about the output. For finding out whether
// hi-res can reach HDMI. Doesn't touch the session the player uses.
void playerProbeAudio(void)
{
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
