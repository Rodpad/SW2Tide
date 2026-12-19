// The background player's side of the link to the app (source/link.h): while the app is
// open it sends us its player calls and we send back what is playing, the queue and the
// sound. One app at a time, on the console only (127.0.0.1).
#include <switch.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "../source/eq.h"
#include "../source/harness.h"
#include "../source/link.h"
#include "../source/player.h"
#include "core_link.h"

static Thread g_thread;
static volatile bool g_run;
static volatile int g_listen = -1, g_client = -1;
volatile bool g_link_up;        // an app is linked (the main loop closes the phone page for it)
volatile bool g_link_page_off;
volatile bool g_link_start;     // an app wants us to play while it is open  // the main loop has closed it

static bool sendAll(int fd, const void *p, size_t n)
{
    const char *b = p;
    while (n) {
        ssize_t w = send(fd, b, n, 0);
        if (w <= 0) return false;
        b += w, n -= (size_t)w;
    }
    return true;
}

static bool recvAll(int fd, void *p, size_t n)
{
    char *b = p;
    while (n) {
        ssize_t r = recv(fd, b, n, 0);
        if (r <= 0) return false;
        b += r, n -= (size_t)r;
    }
    return true;
}

static bool frame(int fd, uint32_t op, const void *p, size_t n)
{
    LinkHead h = {op, (uint32_t)n};
    return sendAll(fd, &h, sizeof h) && (!n || sendAll(fd, p, n));
}

static bool sendStatus(int fd)
{
    PlayerStatus st;
    playerStatus(&st);
    return frame(fd, LK_STATUS, &st, sizeof st);
}

// The whole queue (the user's, then what's next), when it has changed.
static uint32_t g_qhash;
static bool sendQueue(int fd, bool force)
{
    uint32_t h = playerQueueHash();
    if (!force && h == g_qhash) return true;
    int nu = playerQueueItems(QUEUE_USER, 0, NULL, 0), nc = playerQueueItems(QUEUE_CONTEXT, 0, NULL, 0);
    if (nu > 1000) nu = 1000;
    if (nc > 6000) nc = 6000;
    size_t len = 8 + (size_t)(nu + nc) * sizeof(Item);
    char *buf = malloc(len);
    if (!buf) return true;  // next time
    uint32_t n2[2] = {(uint32_t)nu, (uint32_t)nc};
    memcpy(buf, n2, 8);
    playerQueueItems(QUEUE_USER, 0, (Item *)(buf + 8), nu);
    playerQueueItems(QUEUE_CONTEXT, 0, (Item *)(buf + 8) + nu, nc);
    bool ok = frame(fd, LK_QUEUE, buf, len);
    free(buf);
    g_qhash = h;
    return ok;
}

static int g_want_n;
static u64 g_want_tick;
static bool sendSamples(int fd)
{
    static float f[4096];
    static struct {
        int32_t rate, n;
        int16_t s[4096];
    } m;
    int n = g_want_n > 4096 ? 4096 : g_want_n;
    m.rate = playerSamples(f, n);
    m.n = n;
    for (int i = 0; i < n; i++) {
        float v = f[i] < -1 ? -1 : f[i] > 1 ? 1 : f[i];
        m.s[i] = (int16_t)(v * 32767);
    }
    return frame(fd, LK_SAMPLES, &m, 8 + (size_t)n * 2);
}

static int doCall(const LinkCall *c, const Item *items, Item *ret)
{
    switch (c->fn) {
    case LF_PLAYLIST: playerPlayList(items, (int)c->nitems, c->a); break;
    case LF_TOGGLE: playerToggle(); break;
    case LF_NEXT: playerNext(); break;
    case LF_PREV: playerPrev(); break;
    case LF_STOP: playerStop(); break;
    case LF_RESET: playerResetAccount(); coreAccountChanged(); break;
    case LF_SEEK: playerSeek(c->t); break;
    case LF_QUALITY: playerSetQuality(c->s); break;
    case LF_SHUFFLE: {
        PlayerStatus st;  // (the app sets it again as it starts: that must not reshuffle)
        playerStatus(&st);
        if (st.shuffle != (c->a != 0)) playerSetShuffle(c->a != 0);
        break;
    }
    case LF_GAPLESS: playerSetGapless(c->a != 0); break;
    case LF_XFADE: playerSetCrossfade(c->a); break;
    case LF_REPEAT: playerSetRepeat(c->a); break;
    case LF_NORM: playerSetNormalise(c->a); break;
    case LF_AUTOQ: playerSetAutoqueue(c->a != 0); break;
    case LF_SLEEP: playerSetSleep(c->a); break;
    case LF_CONTEXT: playerSetContextName(c->s); break;
    case LF_QADD: return playerQueueAdd(items, (int)c->nitems, c->a != 0);
    case LF_QJUMP: playerQueueJump(c->a, c->b); break;
    case LF_UNDODROP: playerUndoDrop(); break;
    case LF_QUNDO: return playerQueueUndo();
    case LF_PEEK: return playerPeekNext(ret);
    case LF_QREMOVE: playerQueueRemove(c->a, c->b); break;
    case LF_QREMOVETAG: return playerQueueRemoveTag((long long)c->t);
    case LF_QNEXT: return playerQueueNext(c->a, c->b, c->s);
    case LF_QMOVE: playerQueueMove(c->a, c->b, c->c); break;
    case LF_QCLEAR: playerQueueClear(); break;
    case LF_SAVE: playerSave(c->s); break;
    case LF_RESTORE: return playerRestore(c->s);
    case LF_EQ: {
        float db[EQ_BANDS];
        for (int i = 0; i < EQ_BANDS; i++) db[i] = c->f[i];
        eqSet(db, c->a != 0);
        break;
    }
    default: break;
    }
    return 0;
}

static void serve(int fd)
{
    LinkHead h;
    LinkHello hi;
    if (!recvAll(fd, &h, sizeof h) || h.op != LK_HELLO || h.len != sizeof hi || !recvAll(fd, &hi, sizeof hi)) return;
    LinkHello me = {LINK_PROTO, sizeof(Item), sizeof(PlayerStatus), APP_VERSION};
    // Not playing yet (just loaded, the app open): the app hasn't taken the audio (it links
    // first), so start now for it.
    if (!coreActive() && hi.proto == LINK_PROTO) {
        g_link_start = true;
        for (int i = 0; i < 300 && !coreActive(); i++) svcSleepThread(20000000ULL);
        g_link_start = false;
    }
    if (!coreActive()) me.proto = 0;  // still not: the app plays itself
    if (!coreActive() || hi.proto != LINK_PROTO || hi.item_size != sizeof(Item) || hi.status_size != sizeof(PlayerStatus)) {
        LOG("link: app %s doesn't match us (active %d, proto %u/%u, item %u/%u, status %u/%u)", hi.version, coreActive(),
            hi.proto, LINK_PROTO, hi.item_size, (unsigned)sizeof(Item), hi.status_size, (unsigned)sizeof(PlayerStatus));
        frame(fd, LK_WELCOME, &me, sizeof me);  // it sees the mismatch and hands over the old way
        return;
    }
    // The phone page moves to the app (it has the screens): ours closes first.
    g_link_page_off = false;
    g_link_up = true;
    for (int i = 0; i < 40 && !g_link_page_off; i++) svcSleepThread(25000000ULL);
    LOG("link: app %s linked", hi.version);
    g_want_n = 0;
    if (!frame(fd, LK_WELCOME, &me, sizeof me) || !sendStatus(fd) || !sendQueue(fd, true)) return;
    char *buf = NULL;
    size_t cap = 0;
    u64 last_st = 0, last_q = 0, last_s = 0;
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        int r = poll(&p, 1, 8);
        if (r < 0) break;
        if (r > 0) {
            if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (!recvAll(fd, &h, sizeof h) || h.op != LK_CALL || h.len < sizeof(LinkCall) || h.len > 16u << 20) break;
            if (h.len > cap) {
                free(buf);
                cap = h.len + 4096;
                buf = malloc(cap);
                if (!buf) break;
            }
            if (!recvAll(fd, buf, h.len)) break;
            LinkCall c;
            memcpy(&c, buf, sizeof c);
            c.s[sizeof c.s - 1] = 0;
            if (sizeof c + (size_t)c.nitems * sizeof(Item) != h.len) break;
            if (c.fn == LF_SAMPLES) {
                g_want_n = c.a;
                g_want_tick = armGetSystemTick();
                continue;
            }
            LinkRet ret = {.seq = c.seq};
            ret.ret = doCall(&c, (const Item *)(buf + sizeof c), &ret.item);
            // What changed goes first, so the app shows it as soon as the call returns.
            if (!sendStatus(fd) || !sendQueue(fd, false) || !frame(fd, LK_RET, &ret, sizeof ret)) break;
            continue;
        }
        u64 now = armGetSystemTick();
        if (armTicksToNs(now - last_st) >= 33000000ULL) {
            last_st = now;
            if (!sendStatus(fd)) break;
        }
        if (armTicksToNs(now - last_q) >= 100000000ULL) {
            last_q = now;
            if (!sendQueue(fd, false)) break;
        }
        if (g_want_n > 0 && armTicksToNs(now - g_want_tick) < 1000000000ULL && armTicksToNs(now - last_s) >= 16000000ULL) {
            last_s = now;
            if (!sendSamples(fd)) break;
        }
    }
    free(buf);
}

static int openListen(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LINK_PORT)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 1) != 0) {
        LOG("link: can't listen on %d", LINK_PORT);
        close(s);
        return -1;
    }
    return s;
}

static void linkMain(void *arg)
{
    (void)arg;
    u64 last_loop = armGetSystemTick(), next_ip = 0;
    bool had_ip = true;
    while (g_run) {
        // Sleep kills a listening socket for good: a new one after it (as remote.c).
        u64 now = armGetSystemTick();
        bool renew = armTicksToNs(now - last_loop) > 5000000000ULL;
        last_loop = now;
        if (now >= next_ip) {
            u32 ip = 0;
            bool have = R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip;
            if (have && !had_ip) renew = true;
            had_ip = have;
            next_ip = now + armNsToTicks(2000000000ULL);
        }
        if (g_listen >= 0 && !renew) {
            struct pollfd p = {g_listen, POLLIN, 0};
            int r = poll(&p, 1, 250);
            if (r == 0) continue;
            renew = r < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL));
        }
        if (!g_run) break;
        if (renew || g_listen < 0) {
            if (g_listen >= 0) close(g_listen);
            g_listen = openListen();
            if (g_listen < 0) svcSleepThread(500000000ULL);
            continue;
        }
        int c = accept(g_listen, NULL, NULL);
        if (c < 0) {
            svcSleepThread(200000000ULL);
            continue;
        }
        struct timeval tv = {5, 0};  // an app that's gone without a word can't hold us
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        g_client = c;
        serve(c);
        g_client = -1;
        close(c);
        last_loop = armGetSystemTick();
        if (g_link_up) LOG("link: app gone; carrying on");
        g_link_up = false;
    }
}

bool coreLinkStart(void)
{
    int s = openListen();
    if (s < 0) return false;
    g_listen = s;
    g_run = true;
    if (R_FAILED(threadCreate(&g_thread, linkMain, NULL, NULL, 0x10000, 0x2C, -2)) || R_FAILED(threadStart(&g_thread))) {
        g_run = false;
        close(s);
        g_listen = -1;
        return false;
    }
    return true;
}

void coreLinkStop(void)
{
    if (!g_run) return;
    g_run = false;
    if (g_client >= 0) shutdown(g_client, SHUT_RDWR);
    threadWaitForExit(&g_thread);  // (it looks at g_run every 250 ms)
    threadClose(&g_thread);
    if (g_listen >= 0) close(g_listen);
    g_listen = -1;
    g_link_up = false;
}
