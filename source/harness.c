#define _GNU_SOURCE
// See harness.h. Everything here runs on one background thread, apart from the
// small functions the main loop calls each frame.
#include "harness.h"

#include <switch.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_CAP (1024 * 1024)
#define MAX_UPLOAD (128u * 1024 * 1024)
#define INPUT_QUEUE 64

static Mutex g_lock;
static char *g_log;          // ring of the last LOG_CAP bytes, linear (we shift)
static size_t g_log_len;     // bytes in g_log
static uint64_t g_log_base;  // absolute offset of g_log[0]
static FILE *g_log_file;
static char g_version[64];
static char g_address[32];

static Thread g_thread;
static volatile bool g_running;
static volatile bool g_quit;
static volatile bool g_reload;

// Remote input: a queue of (buttons, ms) presses, played one after the other
// with a released frame in between so every press is a fresh "down".
typedef struct { uint64_t keys; uint32_t ms; } Press;
static Press g_queue[INPUT_QUEUE];
static int g_q_head, g_q_count;
static uint64_t g_press_keys, g_press_end_tick, g_gap_until_tick;

static char g_text[512];
static bool g_text_pending;

// Screenshot hand-off: the server asks, the renderer copies on its next frame.
static volatile bool g_shot_wanted;
static uint8_t *g_shot;  // 24-bit BMP pixels (bottom-up BGR)
static int g_shot_w, g_shot_h;
static CondVar g_shot_cv;
static bool g_shot_ready;

static int g_listen = -1, g_beacon = -1;
#define MAX_ROUTES 4
static struct { char path[32]; HarnessRoute fn; } g_routes[MAX_ROUTES];

void harnessRoute(const char *path, HarnessRoute fn)
{
    for (int i = 0; i < MAX_ROUTES; i++)
        if (!g_routes[i].fn) {
            snprintf(g_routes[i].path, sizeof g_routes[i].path, "%s", path);
            g_routes[i].fn = fn;
            return;
        }
}
static char g_next_path[160];

// ---------------------------------------------------------------- logging

void harnessLog(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    if (n == 0 || line[n - 1] != '\n') line[n++] = '\n';
    line[n] = 0;

    u64 ms = armTicksToNs(armGetSystemTick()) / 1000000;
    char stamp[24];
    int sn = snprintf(stamp, sizeof stamp, "[%5llu.%03llu] ", (unsigned long long)(ms / 1000),
                      (unsigned long long)(ms % 1000));

    mutexLock(&g_lock);
    if (g_log) {
        size_t add = (size_t)sn + (size_t)n;
        if (g_log_len + add > LOG_CAP) {
            size_t drop = g_log_len + add - LOG_CAP + LOG_CAP / 4;
            if (drop > g_log_len) drop = g_log_len;
            memmove(g_log, g_log + drop, g_log_len - drop);
            g_log_len -= drop;
            g_log_base += drop;
        }
        memcpy(g_log + g_log_len, stamp, sn);
        memcpy(g_log + g_log_len + sn, line, n);
        g_log_len += add;
    }
    if (g_log_file) {
        fputs(stamp, g_log_file);
        fputs(line, g_log_file);
        fflush(g_log_file);
    }
    mutexUnlock(&g_lock);
}

// ---------------------------------------------------------------- input

static uint64_t keyByName(const char *s, size_t n)
{
    static const struct { const char *name; uint64_t bit; } keys[] = {
        {"A", HidNpadButton_A}, {"B", HidNpadButton_B}, {"X", HidNpadButton_X},
        {"Y", HidNpadButton_Y}, {"L", HidNpadButton_L}, {"R", HidNpadButton_R},
        {"ZL", HidNpadButton_ZL}, {"ZR", HidNpadButton_ZR}, {"PLUS", HidNpadButton_Plus},
        {"MINUS", HidNpadButton_Minus}, {"UP", HidNpadButton_Up}, {"DOWN", HidNpadButton_Down},
        {"LEFT", HidNpadButton_Left}, {"RIGHT", HidNpadButton_Right},
        {"LSTICK", HidNpadButton_StickL}, {"RSTICK", HidNpadButton_StickR},
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++)
        if (strlen(keys[i].name) == n && strncasecmp(keys[i].name, s, n) == 0) return keys[i].bit;
    return 0;
}

// A scripted touch: /touch?path=x,y,ms;x,y,ms;... (screen pixels, 1280x720). The finger moves in a
// straight line to each point over its ms, and lifts after the last.
#define TOUCH_PTS 32
static struct { int x, y, ms; } g_tp[TOUCH_PTS];
static int g_tp_n;
static u64 g_tp_t0;
bool harnessTouch(int *x, int *y)
{
    mutexLock(&g_lock);
    bool on = false;
    if (g_tp_n) {
        u64 ms = armTicksToNs(armGetSystemTick() - g_tp_t0) / 1000000ull, at = 0;
        for (int i = 0; i < g_tp_n; i++) {
            if (ms < at + (u64)g_tp[i].ms) {
                int px = i ? g_tp[i - 1].x : g_tp[0].x, py = i ? g_tp[i - 1].y : g_tp[0].y;
                float f = g_tp[i].ms ? (float)(ms - at) / g_tp[i].ms : 1.f;
                *x = px + (int)((g_tp[i].x - px) * f);
                *y = py + (int)((g_tp[i].y - py) * f);
                on = true;
                break;
            }
            at += (u64)g_tp[i].ms;
        }
        if (!on) g_tp_n = 0;
    }
    mutexUnlock(&g_lock);
    return on;
}

static void replyText(int fd, int status, const char *text);
static bool queryParam(const char *query, const char *name, char *out, size_t size);
static void handleTouchPath(int fd, const char *query)
{
    char path[600] = "";
    queryParam(query, "path", path, sizeof path);
    mutexLock(&g_lock);
    g_tp_n = 0;
    for (char *p = path; *p && g_tp_n < TOUCH_PTS;) {
        int x, y, ms, used = 0;
        if (sscanf(p, "%d,%d,%d%n", &x, &y, &ms, &used) != 3) break;
        g_tp[g_tp_n++] = (typeof(g_tp[0])){x, y, ms};
        p += used;
        if (*p == ';') p++;
    }
    g_tp_t0 = armGetSystemTick();
    mutexUnlock(&g_lock);
    replyText(fd, 200, g_tp_n ? "ok\n" : "path=x,y,ms;x,y,ms\n");
}

uint64_t harnessHeldButtons(void)
{
    u64 now = armGetSystemTick();
    uint64_t held = 0;
    mutexLock(&g_lock);
    if (g_press_keys) {
        if (now < g_press_end_tick) {
            held = g_press_keys;
        } else {
            g_press_keys = 0;
            g_gap_until_tick = now + armNsToTicks(40000000ull);  // ~2 frames released
        }
    } else if (g_q_count && now >= g_gap_until_tick) {
        Press p = g_queue[g_q_head];
        g_q_head = (g_q_head + 1) % INPUT_QUEUE;
        g_q_count--;
        g_press_keys = p.keys;
        g_press_end_tick = now + armNsToTicks((u64)p.ms * 1000000ull);
        held = p.keys;
    }
    mutexUnlock(&g_lock);
    return held;
}

bool harnessTakeText(char *out, size_t size)
{
    bool got = false;
    mutexLock(&g_lock);
    if (g_text_pending) {
        snprintf(out, size, "%s", g_text);
        g_text_pending = false;
        got = true;
    }
    mutexUnlock(&g_lock);
    return got;
}

// ---------------------------------------------------------------- screenshot

void harnessFrame(const uint32_t *rgba, int width, int height, int stride_px)
{
    if (!DEV_BUILD || !g_shot_wanted) return;
    uint8_t *px = malloc((size_t)width * height * 3);
    if (px) {
        for (int y = 0; y < height; y++) {
            const uint32_t *src = rgba + (size_t)(height - 1 - y) * stride_px;
            uint8_t *dst = px + (size_t)y * width * 3;
            for (int x = 0; x < width; x++) {
                uint32_t c = src[x];  // RGBA8888 little endian: R in the low byte
                dst[3 * x + 0] = (c >> 16) & 0xff;
                dst[3 * x + 1] = (c >> 8) & 0xff;
                dst[3 * x + 2] = c & 0xff;
            }
        }
    }
    mutexLock(&g_lock);
    free(g_shot);
    g_shot = px;
    g_shot_w = width;
    g_shot_h = height;
    g_shot_ready = true;
    g_shot_wanted = false;
    condvarWakeAll(&g_shot_cv);
    mutexUnlock(&g_lock);
}

// ---------------------------------------------------------------- http

static bool sendAll(int fd, const void *data, size_t len)
{
    const char *p = data;
    while (len) {
        ssize_t n = send(fd, p, len > 65536 ? 65536 : len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static void reply(int fd, int code, const char *type, const void *body, size_t len, const char *extra)
{
    char head[512];
    const char *msg = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 400 ? "Bad Request" : "Error";
    int n = snprintf(head, sizeof head,
                     "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%sConnection: close\r\n\r\n",
                     code, msg, type, len, extra ? extra : "");
    sendAll(fd, head, n);
    if (len) sendAll(fd, body, len);
}

static void replyText(int fd, int code, const char *text)
{
    reply(fd, code, "text/plain", text, strlen(text), NULL);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Finds name=value in a query string and URL-decodes it into out.
static bool queryParam(const char *query, const char *name, char *out, size_t size)
{
    size_t nl = strlen(name);
    const char *p = query;
    while (p && *p) {
        if (strncmp(p, name, nl) == 0 && p[nl] == '=') {
            p += nl + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < size) {
                if (*p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
                    out[o++] = (char)(hexval(p[1]) * 16 + hexval(p[2]));
                    p += 3;
                } else if (*p == '+') {
                    out[o++] = ' ';
                    p++;
                } else {
                    out[o++] = *p++;
                }
            }
            out[o] = 0;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

bool harnessFormValue(const char *form, const char *name, char *out, size_t size)
{
    return queryParam(form, name, out, size);
}

static void handleLog(int fd, const char *query)
{
    char v[32];
    uint64_t from = queryParam(query, "from", v, sizeof v) ? strtoull(v, NULL, 10) : 0;
    mutexLock(&g_lock);
    uint64_t end = g_log_base + g_log_len;
    if (from < g_log_base) from = g_log_base;
    if (from > end) from = end;
    size_t n = (size_t)(end - from);
    char *copy = malloc(n ? n : 1);
    if (copy) memcpy(copy, g_log + (from - g_log_base), n);
    mutexUnlock(&g_lock);
    char extra[64];
    snprintf(extra, sizeof extra, "X-Log-End: %llu\r\n", (unsigned long long)end);
    reply(fd, 200, "text/plain; charset=utf-8", copy, copy ? n : 0, extra);
    free(copy);
}

static void handleShot(int fd)
{
    mutexLock(&g_lock);
    g_shot_ready = false;
    g_shot_wanted = true;
    u64 deadline = armGetSystemTick() + armNsToTicks(2000000000ull);
    while (!g_shot_ready && armGetSystemTick() < deadline)
        condvarWaitTimeout(&g_shot_cv, &g_lock, 100000000ull);
    uint8_t *px = g_shot;
    int w = g_shot_w, h = g_shot_h;
    g_shot = NULL;
    bool ok = g_shot_ready && px;
    g_shot_wanted = false;
    mutexUnlock(&g_lock);
    if (!ok) {
        free(px);
        replyText(fd, 500, "no frame drawn within 2 s\n");
        return;
    }
    size_t row = (size_t)w * 3;  // 1280*3 is a multiple of 4: no padding
    size_t img = row * h;
    uint8_t hdr[54] = {'B', 'M'};
    uint32_t file = 54 + (uint32_t)img;
    memcpy(hdr + 2, &file, 4);
    uint32_t off = 54, dib = 40, sz = (uint32_t)img;
    int32_t iw = w, ih = h;
    uint16_t planes = 1, bpp = 24;
    memcpy(hdr + 10, &off, 4);
    memcpy(hdr + 14, &dib, 4);
    memcpy(hdr + 18, &iw, 4);
    memcpy(hdr + 22, &ih, 4);
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &sz, 4);
    char head[160];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.0 200 OK\r\nContent-Type: image/bmp\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                     file);
    sendAll(fd, head, n);
    sendAll(fd, hdr, sizeof hdr);
    sendAll(fd, px, img);
    free(px);
}

static void handleInput(int fd, const char *query)
{
    char keys[128] = "", msv[16] = "";
    queryParam(query, "keys", keys, sizeof keys);
    uint32_t ms = queryParam(query, "ms", msv, sizeof msv) ? (uint32_t)atoi(msv) : 120;
    if (ms < 20) ms = 20;
    if (ms > 10000) ms = 10000;
    // keys: "A", "A+DOWN" (together), "DOWN,DOWN,A" (one after another)
    int queued = 0;
    const char *p = keys;
    while (*p) {
        uint64_t combo = 0;
        while (*p && *p != ',') {
            const char *s = p;
            while (*p && *p != ',' && *p != '+' && *p != ' ') p++;
            uint64_t k = keyByName(s, (size_t)(p - s));
            if (!k) {
                char err[160];
                snprintf(err, sizeof err, "unknown key in \"%s\"\n", keys);
                replyText(fd, 400, err);
                return;
            }
            combo |= k;
            if (*p == '+' || *p == ' ') p++;
        }
        if (*p == ',') p++;
        mutexLock(&g_lock);
        if (combo && g_q_count < INPUT_QUEUE) {
            g_queue[(g_q_head + g_q_count) % INPUT_QUEUE] = (Press){combo, ms};
            g_q_count++;
            queued++;
        }
        mutexUnlock(&g_lock);
    }
    char ok[64];
    snprintf(ok, sizeof ok, "queued %d\n", queued);
    replyText(fd, 200, ok);
}

// Reads the body straight onto the SD card, then swaps it in.
static void handleReload(int fd, const char *already, size_t already_len, size_t content_length)
{
    if (content_length < 1024 || content_length > MAX_UPLOAD) {
        replyText(fd, 400, "need the .nro as the body (Content-Length)\n");
        return;
    }
    // Two slots, so the file being written is never the one that is running.
    const char *running = (envGetArgv() && strstr(envGetArgv(), "dev-a.nro")) ? "a" : "b";
    snprintf(g_next_path, sizeof g_next_path, APP_DIR "/dev-%s.nro", running[0] == 'a' ? "b" : "a");
    const char *tmp = APP_DIR "/incoming.part";
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        LOG("harness: cannot create %s (errno %d)", tmp, errno);
        replyText(fd, 500, "cannot write " APP_DIR "\n");
        return;
    }
    size_t got = 0;
    bool ok = true;
    if (already_len) {
        size_t n = already_len > content_length ? content_length : already_len;
        ok = fwrite(already, 1, n, f) == n;
        got = n;
    }
    char *buf = malloc(256 * 1024);
    while (ok && buf && got < content_length) {
        size_t want = content_length - got;
        if (want > 256 * 1024) want = 256 * 1024;
        ssize_t n = recv(fd, buf, want, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            ok = false;
            break;
        }
        ok = fwrite(buf, 1, (size_t)n, f) == (size_t)n;
        got += (size_t)n;
    }
    free(buf);
    if (fclose(f) != 0) ok = false;
    if (!ok || got != content_length) {
        LOG("harness: upload incomplete (%zu of %zu, errno %d)", got, content_length, errno);
        unlink(tmp);
        replyText(fd, 500, "upload incomplete\n");
        return;
    }
    // Check it is an NRO: "NRO0" at 0x10.
    f = fopen(tmp, "rb");
    char magic[4] = {0};
    if (f) {
        fseek(f, 0x10, SEEK_SET);
        if (fread(magic, 1, 4, f) != 4) magic[0] = 0;
        fclose(f);
    }
    if (memcmp(magic, "NRO0", 4) != 0) {
        unlink(tmp);
        replyText(fd, 400, "not an NRO\n");
        return;
    }
    unlink(g_next_path);
    if (rename(tmp, g_next_path) != 0) {
        LOG("harness: rename to %s failed (errno %d)", g_next_path, errno);
        replyText(fd, 500, "rename failed\n");
        return;
    }
    LOG("harness: new build received (%zu bytes), restarting into it", content_length);
    replyText(fd, 200, "reloading\n");
    g_reload = true;
    g_quit = true;
}

static void handleClient(int fd)
{
    // A short receive timeout so a stuck client can't hold the server.
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    char req[8192];
    size_t len = 0;
    char *end = NULL;
    while (len < sizeof req - 1) {
        ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (n <= 0) return;
        len += (size_t)n;
        req[len] = 0;
        if ((end = strstr(req, "\r\n\r\n"))) break;
    }
    if (!end) return;
    *end = 0;
    const char *body = end + 4;
    size_t body_len = len - (size_t)(body - req);

    char method[8] = "", target[1024] = "";
    if (sscanf(req, "%7s %1023s", method, target) != 2) return;
    size_t content_length = 0;
    const char *cl = strcasestr(req, "\r\nContent-Length:");
    if (cl) content_length = strtoull(cl + 17, NULL, 10);

    char *query = strchr(target, '?');
    if (query) *query++ = 0;
    else query = "";

    if (strcmp(target, "/ping") == 0) {
        char out[160];
        snprintf(out, sizeof out, "sw2tide %s\n", g_version);
        replyText(fd, 200, out);
    } else if (strcmp(target, "/log") == 0) {
        handleLog(fd, query);
    } else if (strcmp(target, "/shot") == 0) {
        handleShot(fd);
    } else if (strcmp(target, "/touch") == 0) {
        handleTouchPath(fd, query);
    } else if (strcmp(target, "/input") == 0) {
        handleInput(fd, query);
    } else if (strcmp(target, "/text") == 0) {
        mutexLock(&g_lock);
        g_text_pending = queryParam(query, "s", g_text, sizeof g_text);
        mutexUnlock(&g_lock);
        replyText(fd, 200, "ok\n");
    } else if (strcmp(target, "/reload") == 0 && strcmp(method, "POST") == 0) {
        handleReload(fd, body, body_len, content_length);
    } else if (strcmp(target, "/exit") == 0) {
        replyText(fd, 200, "exiting\n");
        g_quit = true;
    } else {
        for (int i = 0; i < MAX_ROUTES; i++) {
            if (!g_routes[i].fn || strcmp(g_routes[i].path, target) != 0) continue;
            // Read the rest of a small body (forms).
            char *form = calloc(1, 16384);
            char *out = calloc(1, 16384);
            if (!form || !out) {
                free(form);
                free(out);
                return;
            }
            size_t have = body_len < 16383 ? body_len : 16383;
            memcpy(form, body, have);
            if (content_length > 16383) content_length = 16383;
            while (have < content_length) {
                ssize_t n = recv(fd, form + have, content_length - have, 0);
                if (n <= 0) break;
                have += (size_t)n;
            }
            form[have] = 0;
            g_routes[i].fn(method, query, form, out, 16384);
            reply(fd, 200, strncmp(out, "<!DOCTYPE", 9) == 0 ? "text/html; charset=utf-8" : "text/plain", out,
                  strlen(out), NULL);
            free(form);
            free(out);
            return;
        }
        replyText(fd, 404, "endpoints: /ping /log?from=N /shot /input?keys=A&ms=120 /text?s= /reload /exit\n");
    }
}

static void sendBeacon(void)
{
    if (g_beacon < 0) return;
    char msg[96];
    int n = snprintf(msg, sizeof msg, "SW2TIDE %s %d %s", g_address, HARNESS_HTTP_PORT, g_version);
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(HARNESS_BEACON_PORT);
    to.sin_addr.s_addr = INADDR_BROADCAST;
    sendto(g_beacon, msg, n, 0, (struct sockaddr *)&to, sizeof to);
}

static void updateAddress(void)
{
    u32 ip = 0;
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip) {
        struct in_addr a = {.s_addr = ip};
        snprintf(g_address, sizeof g_address, "%s", inet_ntoa(a));
    } else {
        g_address[0] = 0;
    }
}

static void dropSockets(void)
{
    if (g_listen >= 0) close(g_listen);
    if (g_beacon >= 0) close(g_beacon);
    g_listen = g_beacon = -1;
}

static void serverMain(void *arg)
{
    (void)arg;
    u64 next_beacon = 0, last_loop = armGetSystemTick();
    while (g_running) {
        // Sleep kills the sockets for good: new ones after it (as remote.c).
        u64 t = armGetSystemTick();
        if (armTicksToNs(t - last_loop) > 5000000000ull) dropSockets();
        last_loop = t;
        if (g_listen < 0) {
            int s = socket(AF_INET, SOCK_STREAM, 0);
            if (s >= 0) {
                int one = 1;
                setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
                struct sockaddr_in a = {0};
                a.sin_family = AF_INET;
                a.sin_port = htons(HARNESS_HTTP_PORT);
                // A release is reachable from this console only, and only to be seen (below).
                a.sin_addr.s_addr = DEV_BUILD ? INADDR_ANY : htonl(INADDR_LOOPBACK);
                if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 && listen(s, 4) == 0) {
                    g_listen = s;
                    if (DEV_BUILD) LOG("harness: listening on port %d", HARNESS_HTTP_PORT);
                } else {
                    close(s);
                }
            }
            if (g_listen < 0) {
                svcSleepThread(1000000000ull);
                continue;
            }
        }
        if (DEV_BUILD && g_beacon < 0) {
            int b = socket(AF_INET, SOCK_DGRAM, 0);
            if (b >= 0) {
                int one = 1;
                setsockopt(b, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
                g_beacon = b;
            }
        }
        u64 now = armGetSystemTick();
        if (now >= next_beacon) {
            bool had = g_address[0] != 0;
            updateAddress();
            if (!had && g_address[0]) {  // the network is back
                dropSockets();
                next_beacon = now + armNsToTicks(1000000000ull);
                continue;
            }
            sendBeacon();
            next_beacon = now + armNsToTicks(2000000000ull);
        }
        struct pollfd p = {g_listen, POLLIN, 0};
        int pr = poll(&p, 1, 250);
        if (pr < 0 || (pr > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
            dropSockets();
            svcSleepThread(200000000ull);
            continue;
        }
        if (pr > 0 && (p.revents & POLLIN)) {
            int c = accept(g_listen, NULL, NULL);
            if (c >= 0) {
                // Release: the background player asking "is the app open?". The connection
                // is its answer; nothing is read and nothing is run.
                if (DEV_BUILD) handleClient(c);
                shutdown(c, SHUT_RDWR);
                close(c);
            }
        }
    }
}

// ---------------------------------------------------------------- lifecycle

void harnessInit(const char *version)
{
    mutexInit(&g_lock);
    condvarInit(&g_shot_cv);
    snprintf(g_version, sizeof g_version, "%s", version);
    g_log = malloc(LOG_CAP);
    mkdir("sdmc:/switch", 0777);
    mkdir(APP_DIR, 0777);
    rename(APP_DIR "/log.txt", APP_DIR "/log-previous.txt");
    g_log_file = fopen(APP_DIR "/log.txt", "w");
    LOG("sw2tide %s starting", version);

    g_running = true;
    if (R_FAILED(threadCreate(&g_thread, serverMain, NULL, NULL, 0x10000, 0x2C, -2)) ||
        R_FAILED(threadStart(&g_thread))) {
        g_running = false;
        LOG("harness: could not start its thread");
    }
}

void harnessExit(void)
{
    if (g_running) {
        g_running = false;
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
    }
    if (g_listen >= 0) close(g_listen);
    if (g_beacon >= 0) close(g_beacon);
    g_listen = g_beacon = -1;
    mutexLock(&g_lock);
    if (g_log_file) fclose(g_log_file);
    g_log_file = NULL;
    free(g_shot);
    g_shot = NULL;
    mutexUnlock(&g_lock);
}

bool harnessQuitRequested(void) { return g_quit; }

void harnessApplyNextLoad(void)
{
    if (!g_reload) return;
    if (!envHasNextLoad()) return;
    envSetNextLoad(g_next_path, g_next_path);
}

const char *harnessAddress(void) { return g_address; }
