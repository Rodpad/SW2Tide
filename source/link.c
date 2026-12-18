// The app's side of the link to the background player (see link.h).
#include "link.h"

#include <switch.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "harness.h"

static int g_fd = -1;
static volatile bool g_on;
static Mutex g_send_lock, g_lock;
static CondVar g_ret_cv;
static Thread g_reader;
static uint32_t g_seq, g_ret_seq;
static LinkRet g_ret;
// What the plugin last told us.
static PlayerStatus g_st;
static u64 g_st_tick;
static unsigned g_q_seq;
static Item *g_q;  // the user's queue, then what's next from the list
static int g_nu, g_nc;
#define SAMPLES_MAX 4096
static float g_samp[SAMPLES_MAX];
static int g_samp_n, g_samp_rate = 48000;
static u64 g_want_tick;
static int g_want_n;

static bool sendAll(const void *p, size_t n)
{
    const char *b = p;
    while (n) {
        ssize_t w = send(g_fd, b, n, 0);
        if (w <= 0) return false;
        b += w, n -= (size_t)w;
    }
    return true;
}

static bool recvAll(void *p, size_t n)
{
    char *b = p;
    while (n) {
        ssize_t r = recv(g_fd, b, n, 0);
        if (r <= 0) return false;
        b += r, n -= (size_t)r;
    }
    return true;
}

static void lost(const char *why)
{
    if (!g_on) return;
    g_on = false;
    LOG("link: lost the background player (%s)", why);
    mutexLock(&g_lock);
    g_st.state = PLAYER_ERROR;
    snprintf(g_st.error, sizeof g_st.error, "The background player stopped");
    condvarWakeAll(&g_ret_cv);
    mutexUnlock(&g_lock);
}

static void readerMain(void *arg)
{
    (void)arg;
    char *buf = NULL;
    size_t cap = 0;
    while (g_on) {
        LinkHead h;
        if (!recvAll(&h, sizeof h)) break;
        if (h.len > 16u << 20) break;
        if (h.len > cap) {
            free(buf);
            cap = h.len + 4096;
            buf = malloc(cap);
            if (!buf) break;
        }
        if (h.len && !recvAll(buf, h.len)) break;
        if (h.op == LK_STATUS && h.len == sizeof(PlayerStatus)) {
            mutexLock(&g_lock);
            memcpy(&g_st, buf, sizeof g_st);
            g_st_tick = armGetSystemTick();
            mutexUnlock(&g_lock);
        } else if (h.op == LK_QUEUE && h.len >= 8) {
            uint32_t nu, nc;
            memcpy(&nu, buf, 4);
            memcpy(&nc, buf + 4, 4);
            if (8 + (size_t)(nu + nc) * sizeof(Item) != h.len) continue;
            Item *q = malloc((nu + nc ? nu + nc : 1) * sizeof(Item));
            if (!q) continue;
            memcpy(q, buf + 8, (nu + nc) * sizeof(Item));
            mutexLock(&g_lock);
            free(g_q);
            g_q = q, g_nu = (int)nu, g_nc = (int)nc;
            g_q_seq++;
            mutexUnlock(&g_lock);
        } else if (h.op == LK_SAMPLES && h.len >= 8) {
            int32_t rate, n;
            memcpy(&rate, buf, 4);
            memcpy(&n, buf + 4, 4);
            if (n < 0 || n > SAMPLES_MAX || 8 + (size_t)n * 2 != h.len) continue;
            const int16_t *s = (const int16_t *)(buf + 8);
            mutexLock(&g_lock);
            for (int i = 0; i < n; i++) g_samp[i] = s[i] / 32767.f;
            g_samp_n = n, g_samp_rate = rate;
            mutexUnlock(&g_lock);
        } else if (h.op == LK_RET && h.len == sizeof(LinkRet)) {
            mutexLock(&g_lock);
            memcpy(&g_ret, buf, sizeof g_ret);
            g_ret_seq = g_ret.seq;
            condvarWakeAll(&g_ret_cv);
            mutexUnlock(&g_lock);
        }
    }
    free(buf);
    lost("closed");
}

bool linkOn(void) { return g_on; }

bool linkConnect(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LINK_PORT)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        close(s);
        return false;
    }
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = {3, 0};  // the hello only; the reader blocks after
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    g_fd = s;
    LinkHello hi = {LINK_PROTO, sizeof(Item), sizeof(PlayerStatus), APP_VERSION};
    LinkHead h = {LK_HELLO, sizeof hi};
    LinkHello back = {0};
    bool ok = sendAll(&h, sizeof h) && sendAll(&hi, sizeof hi) && recvAll(&h, sizeof h) && h.op == LK_WELCOME &&
              h.len == sizeof back && recvAll(&back, sizeof back) && back.proto == LINK_PROTO &&
              back.item_size == sizeof(Item) && back.status_size == sizeof(PlayerStatus);
    if (!ok) {
        LOG("link: the background player didn't take the link (version %s)", back.version);
        close(s);
        g_fd = -1;
        return false;
    }
    tv.tv_sec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    mutexInit(&g_send_lock);
    mutexInit(&g_lock);
    condvarInit(&g_ret_cv);
    g_on = true;
    if (R_FAILED(threadCreate(&g_reader, readerMain, NULL, NULL, 0x10000, 0x2B, -2)) || R_FAILED(threadStart(&g_reader))) {
        g_on = false;
        close(s);
        g_fd = -1;
        return false;
    }
    LOG("link: the background player plays (its version %s)", back.version);
    // Its state arrives with the first frames: wait for them, so the app starts showing it.
    for (int i = 0; i < 50 && !g_st_tick; i++) svcSleepThread(10000000ULL);
    return true;
}

void linkClose(void)
{
    if (g_fd < 0) return;
    bool was = g_on;
    g_on = false;
    shutdown(g_fd, SHUT_RDWR);
    if (was || g_reader.handle) {
        threadWaitForExit(&g_reader);
        threadClose(&g_reader);
    }
    close(g_fd);
    g_fd = -1;
    LOG("link: closed; the background player carries on");
}

// Each frame, when the app started linked: a link lost to sleep is made again. The plugin
// kept the queue and the music; it only lost sight of us.
void linkTick(void)
{
    static u64 seen, seen_at, next_try;
    u64 now = armGetSystemTick();
    if (g_on) {  // frames come ~30 times a second: silence means a dead socket
        if (g_st_tick != seen || !seen_at) seen = g_st_tick, seen_at = now;
        else if (armTicksToNs(now - seen_at) > 8000000000ULL) {
            LOG("link: silent for 8 s");
            seen_at = 0;
            shutdown(g_fd, SHUT_RDWR);  // the reader ends, and we link again below
            lost("silent");
        }
        return;
    }
    if (now < next_try) return;
    next_try = now + armNsToTicks(1500000000ULL);
    linkClose();  // the old socket and reader
    if (linkConnect()) LOG("link: back");
    seen_at = 0;
}

int linkCall(const LinkCall *c0, const Item *items, Item *ret_item)
{
    if (!g_on) return 0;
    LinkCall c = *c0;
    bool answer = c.fn != LF_SAMPLES;
    mutexLock(&g_send_lock);
    c.seq = ++g_seq;
    LinkHead h = {LK_CALL, (uint32_t)(sizeof c + c.nitems * sizeof(Item))};
    bool ok = sendAll(&h, sizeof h) && sendAll(&c, sizeof c) && (!c.nitems || sendAll(items, c.nitems * sizeof(Item)));
    mutexUnlock(&g_send_lock);
    if (!ok) {
        lost("send");
        return 0;
    }
    if (!answer) return 0;
    // The plugin answers once it has done it (and sent what changed): the app sees it at once.
    mutexLock(&g_lock);
    u64 t0 = armGetSystemTick();
    while (g_on && g_ret_seq != c.seq && armTicksToNs(armGetSystemTick() - t0) < 3000000000ULL)
        condvarWaitTimeout(&g_ret_cv, &g_lock, 100000000ULL);
    bool got = g_ret_seq == c.seq;
    int r = got ? g_ret.ret : 0;
    if (got && ret_item) *ret_item = g_ret.item;
    mutexUnlock(&g_lock);
    if (!got) LOG("link: no answer to call %u", c.fn);
    return r;
}

void linkStatus(PlayerStatus *out)
{
    mutexLock(&g_lock);
    *out = g_st;
    u64 at = g_st_tick;
    mutexUnlock(&g_lock);
    // Frames come ~30 times a second: the position moves on smoothly between them.
    if (out->state == PLAYER_PLAYING && !out->seeking && at) {
        double dt = armTicksToNs(armGetSystemTick() - at) / 1e9;
        if (dt > 0.5) dt = 0.5;
        out->position += dt;
        if (out->duration > 0 && out->position > out->duration) out->position = out->duration;
    }
}

unsigned linkQueueSeq(void) { return g_q_seq; }

int linkQueueItems(int section, int offset, Item *out, int max)
{
    mutexLock(&g_lock);
    int total = section == QUEUE_USER ? g_nu : g_nc;
    const Item *base = g_q ? (section == QUEUE_USER ? g_q : g_q + g_nu) : NULL;
    for (int i = 0; base && i < max && offset + i < total; i++)
        if (offset + i >= 0) out[i] = base[offset + i];
    mutexUnlock(&g_lock);
    return total;
}

int linkSamples(float *out, int n)
{
    if (n > SAMPLES_MAX) n = SAMPLES_MAX;
    u64 now = armGetSystemTick();
    if (n > g_want_n || armTicksToNs(now - g_want_tick) > 500000000ULL) {  // still wanted
        g_want_tick = now;
        g_want_n = n > g_want_n ? n : g_want_n;
        LinkCall c = {.fn = LF_SAMPLES, .a = g_want_n};
        linkCall(&c, NULL, NULL);
    }
    mutexLock(&g_lock);
    int have = g_samp_n, rate = g_samp_rate;
    for (int i = 0; i < n; i++) {
        int k = have - n + i;
        out[i] = k >= 0 ? g_samp[k] : 0.f;
    }
    mutexUnlock(&g_lock);
    return rate;
}
