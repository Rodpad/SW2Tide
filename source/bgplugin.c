#include "bgplugin.h"

#include <switch.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"

#define WRAPPER_DST "sdmc:/kaihen/plugins/sw2tide.nso"
#define CORE_DIR APP_DIR "/plugin"
#define CORE_DST CORE_DIR "/sw2tide-core.nro"
#define STAMP CORE_DIR "/installed.txt"  // the app version whose core this is
#define WRAPPER_SRC "romfs:/plugin/sw2tide-plugin.nso"
#define CORE_SRC "romfs:/plugin/sw2tide-core.nro"

static bool exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

bool bgInstalled(void) { return exists(WRAPPER_DST); }

// One HTTP request to the plugin on localhost; true if it answered 200 with want in the
// reply (port 80 can be some other web server's).
static bool ask(int port, const char *req, const char *want)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    struct timeval tv = {1, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0;
    if (ok) {
        char buf[512];
        ok = send(s, req, strlen(req), 0) > 0;
        size_t got = 0;
        while (ok && got < sizeof buf - 1) {  // the head and the body can come apart
            ssize_t n = recv(s, buf + got, sizeof buf - 1 - got, 0);
            if (n <= 0) break;
            got += (size_t)n;
            buf[got] = 0;
            if (strstr(buf, want)) break;
        }
        buf[got] = 0;
        ok = ok && strstr(buf, " 200 ") && strstr(buf, want);
    }
    close(s);
    return ok;
}

bool bgHandOver(void)
{
    if (!bgInstalled()) return false;
    static const int ports[] = {80, 8433, 8080};  // (8080: plugins up to 0.90)
    for (int i = 0; i < 3; i++) {
        if (!ask(ports[i], "GET /api/x/info HTTP/1.0\r\n\r\n", "\"plugin\"")) continue;  // not the plugin there
        LOG("bgplugin: handing over from the background player (port %d)", ports[i]);
        ask(ports[i], "POST /api/x/pause HTTP/1.0\r\nContent-Length: 0\r\n\r\n", " 200 ");
        u64 t0 = armGetSystemTick();
        while (armTicksToNs(armGetSystemTick() - t0) < 4000000000ULL) {
            svcSleepThread(40000000ULL);
            if (!ask(ports[i], "GET /api/x/info HTTP/1.0\r\n\r\n", "\"plugin\"")) break;
        }
        svcSleepThread(100000000ULL);  // a moment for the system to release its audio
        LOG("bgplugin: handed over after %.1f s", armTicksToNs(armGetSystemTick() - t0) / 1e9);
        return true;
    }
    return false;
}

static bool copyFile(const char *src, const char *dst, char *err, int err_size)
{
    char tmp[160];
    snprintf(tmp, sizeof tmp, "%s.new", dst);
    FILE *in = fopen(src, "rb");
    if (!in) return snprintf(err, err_size, "This build has no plugin (%s)", src), false;
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return snprintf(err, err_size, "Can't write %s", tmp), false;
    }
    static char buf[1 << 16];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) ok = false;
    fclose(in);
    if (fclose(out) != 0) ok = false;
    if (ok) {
        remove(dst);
        ok = rename(tmp, dst) == 0;
    }
    if (!ok) remove(tmp), snprintf(err, err_size, "Couldn't write %s", dst);
    return ok;
}

static bool sameFile(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    bool same = fa && fb;
    static char ba[1 << 15], bb[1 << 15];
    while (same) {
        size_t na = fread(ba, 1, sizeof ba, fa), nb = fread(bb, 1, sizeof bb, fb);
        if (na != nb || memcmp(ba, bb, na)) same = false;
        if (!na) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return same;
}

static void writeStamp(const char *version)
{
    FILE *f = fopen(STAMP, "w");
    if (f) fprintf(f, "%s\n", version), fclose(f);
}

static bool stampIs(const char *version)
{
    char got[96] = "";
    FILE *f = fopen(STAMP, "r");
    if (f) {
        if (!fgets(got, sizeof got, f)) got[0] = 0;
        fclose(f);
    }
    got[strcspn(got, "\r\n")] = 0;
    return !strcmp(got, version);
}

int bgSync(const char *version)
{
    if (!bgInstalled() || !exists(CORE_SRC)) return 0;
    char err[160];
    int r = 0;
    if (!stampIs(version) || !exists(CORE_DST)) {
        if (!copyFile(CORE_SRC, CORE_DST, err, sizeof err)) {
            LOG("bgplugin: core update failed: %s", err);
            return -1;
        }
        writeStamp(version);
        FILE *f = fopen(APP_DIR "/plugin-restart", "w");  // the wrapper loads the new core
        if (f) fclose(f);
        LOG("bgplugin: core updated to %s", version);
        r = 1;
    }
    if (!sameFile(WRAPPER_SRC, WRAPPER_DST)) {
        if (copyFile(WRAPPER_SRC, WRAPPER_DST, err, sizeof err)) LOG("bgplugin: wrapper updated (runs after a restart)"), r = 1;
        else LOG("bgplugin: wrapper update failed: %s", err);
    }
    return r;
}

bool bgInstall(const char *version, char *err, int err_size)
{
    mkdir("sdmc:/kaihen", 0777);
    mkdir("sdmc:/kaihen/plugins", 0777);
    mkdir(CORE_DIR, 0777);
    if (!copyFile(CORE_SRC, CORE_DST, err, err_size)) return false;
    writeStamp(version);
    remove(APP_DIR "/plugin-guard");  // a fresh install is tried at the next boot
    remove(APP_DIR "/plugin-stop");
    FILE *f = fopen(APP_DIR "/plugin-restart", "w");  // a wrapper waiting after a crash loads it now
    if (f) fclose(f);
    if (!copyFile(WRAPPER_SRC, WRAPPER_DST, err, err_size)) return false;
    LOG("bgplugin: installed %s (starts after a console restart)", version);
    return true;
}

bool bgUninstall(char *err, int err_size)
{
    FILE *f = fopen(APP_DIR "/plugin-stop", "w");  // a running one stops at its next check
    if (f) fclose(f);
    if (remove(WRAPPER_DST) != 0 && bgInstalled()) return snprintf(err, err_size, "Couldn't remove %s", WRAPPER_DST), false;
    remove(CORE_DST);
    remove(STAMP);
    LOG("bgplugin: uninstalled");
    return true;
}
