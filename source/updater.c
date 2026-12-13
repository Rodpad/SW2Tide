// Self-update from SW2Tide's GitHub releases. A C port of SW2SNES's sw2ui/source/updater.cpp; see updater.h.
#include "updater.h"

#include <curl/curl.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "harness.h"

static char g_repo[64], g_asset[64], g_version[32], g_self[256];
static Mutex g_mu;
static UpdStatus g_st;  // guarded by g_mu
static char g_url[512];  // the checked release's file (check -> download)
static uint64_t g_asset_size;
static char g_checked[32];  // the last checked release's version (for a download after a reset)
static volatile bool g_cancel;
static Thread g_thread;
static bool g_made;
static int g_job;  // 1 check, 2 download

static void setPhase(UpdPhase p, const char *msg)
{
    mutexLock(&g_mu);
    g_st.phase = p;
    snprintf(g_st.message, sizeof g_st.message, "%s", msg ? msg : "");
    mutexUnlock(&g_mu);
}

UpdStatus updStatus(void)
{
    mutexLock(&g_mu);
    UpdStatus s = g_st;
    mutexUnlock(&g_mu);
    return s;
}

void updConfigure(const char *repo, const char *asset, const char *version, const char *self_path)
{
    snprintf(g_repo, sizeof g_repo, "%s", repo);
    snprintf(g_asset, sizeof g_asset, "%s", asset);
    snprintf(g_version, sizeof g_version, "%s", version);
    snprintf(g_self, sizeof g_self, "%s", self_path);
}
const char *updSelfPath(void) { return g_self; }

void updReset(void)
{
    UpdPhase p = updStatus().phase;
    if (g_made && (p == UPD_CHECKING || p == UPD_DOWNLOADING)) return;
    mutexLock(&g_mu);
    memset(&g_st, 0, sizeof g_st);
    mutexUnlock(&g_mu);
}

// ---- versions ----
// "v0.8" and "0.8" are the same; "v1.7.0-experimental.6" = "1.7.0-exp.6"; a release beats its previews.
typedef struct { int n[3]; int pre; } Ver;  // pre: -1 a release, else the preview number
static Ver parse(const char *v)
{
    Ver r = {{0, 0, 0}, -1};
    if (*v == 'v' || *v == 'V') v++;
    sscanf(v, "%d.%d.%d", &r.n[0], &r.n[1], &r.n[2]);
    const char *dash = strchr(v, '-');
    if (dash) {
        const char *dot = strrchr(v, '.');
        r.pre = dot && dot > dash ? atoi(dot + 1) : 0;
    }
    return r;
}
int updCompareVersions(const char *a, const char *b)
{
    Ver x = parse(a), y = parse(b);
    for (int i = 0; i < 3; i++)
        if (x.n[i] != y.n[i]) return x.n[i] < y.n[i] ? -1 : 1;
    if (x.pre == y.pre) return 0;
    if (x.pre < 0) return 1;
    if (y.pre < 0) return -1;
    return x.pre < y.pre ? -1 : 1;
}
// As players read them: "0.8" stays "0.8" (no ".0" added), "1.2.3", "1.7.0 Preview 6".
void updFriendly(const char *v, char *out, int size)
{
    Ver x = parse(v);
    if (x.n[2]) snprintf(out, size, "%d.%d.%d", x.n[0], x.n[1], x.n[2]);
    else snprintf(out, size, "%d.%d", x.n[0], x.n[1]);
    if (x.pre >= 0) snprintf(out + strlen(out), size - strlen(out), " Preview %d", x.pre);
}
static void asAppVersion(const char *tag, char *out, int size)  // "v0.8" -> "0.8", "v1.0-experimental.2" -> "1.0-exp.2"
{
    Ver x = parse(tag);
    if (x.n[2]) snprintf(out, size, "%d.%d.%d", x.n[0], x.n[1], x.n[2]);
    else snprintf(out, size, "%d.%d", x.n[0], x.n[1]);
    if (x.pre >= 0) snprintf(out + strlen(out), size - strlen(out), "-exp.%d", x.pre);
}

// ---- HTTPS ----
static int abortIfCancelled(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)u, (void)a, (void)b, (void)c, (void)d;
    return g_cancel ? 1 : 0;
}
typedef struct { char *p; size_t n; } Buf;
static size_t toBuf(char *p, size_t sz, size_t n, void *ud)
{
    Buf *b = ud;
    size_t add = sz * n;
    char *d = realloc(b->p, b->n + add + 1);
    if (!d) return 0;
    memcpy(d + b->n, p, add);
    b->p = d;
    b->n += add;
    d[b->n] = 0;
    return add;
}
static size_t toFile(char *p, size_t sz, size_t n, void *ud)
{
    size_t w = fwrite(p, 1, sz * n, (FILE *)ud);
    mutexLock(&g_mu);
    g_st.got += w;
    mutexUnlock(&g_mu);
    return w;
}
static CURL *handle(void)
{
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);  // release files redirect to GitHub's file storage
    curl_easy_setopt(c, CURLOPT_USERAGENT, "SW2Tide-updater");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);  // gives up when stalled (under 1 KB/s for 30 s)
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, abortIfCancelled);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    return c;
}

// ---- the thread ----
static void doCheck(void)
{
    char url[160], err[CURL_ERROR_SIZE] = "";
    snprintf(url, sizeof url, "https://api.github.com/repos/%s/releases/latest", g_repo);
    Buf body = {0};
    long code = -1;
    CURL *c = handle();
    if (c) {
        struct curl_slist *h = curl_slist_append(NULL, "Accept: application/vnd.github+json");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, toBuf);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, err);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
        CURLcode r = curl_easy_perform(c);
        if (r == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        else if (!err[0]) snprintf(err, sizeof err, "%s", curl_easy_strerror(r));
        curl_slist_free_all(h);
        curl_easy_cleanup(c);
    } else snprintf(err, sizeof err, "could not start a download");
    char msg[160];
    if (g_cancel) { free(body.p); setPhase(UPD_IDLE, NULL); return; }
    if (code == 404) { free(body.p); setPhase(UPD_FAILED, "There is no released version yet."); return; }
    if (code != 200) {
        if (code < 0) snprintf(msg, sizeof msg, "Could not reach GitHub (%s). Check the internet connection.", err);
        else snprintf(msg, sizeof msg, "GitHub answered %ld. Try again later.", code);
        free(body.p);
        setPhase(UPD_FAILED, msg);
        return;
    }
    json_t *j = body.p ? json_loads(body.p, 0, NULL) : NULL;
    free(body.p);
    if (!j) { setPhase(UPD_FAILED, "GitHub's answer could not be read."); return; }
    const char *tag = json_string_value(json_object_get(j, "tag_name"));
    if (!tag) { json_decref(j); setPhase(UPD_FAILED, "No version was found."); return; }
    g_url[0] = 0;
    uint64_t size = 0;
    json_t *assets = json_object_get(j, "assets"), *a;
    size_t i;
    json_array_foreach(assets, i, a) {
        const char *n = json_string_value(json_object_get(a, "name"));
        const char *u = json_string_value(json_object_get(a, "browser_download_url"));
        if (n && u && strcmp(n, g_asset) == 0) {
            snprintf(g_url, sizeof g_url, "%s", u);
            size = (uint64_t)json_integer_value(json_object_get(a, "size"));
            break;
        }
    }
    g_asset_size = size;
    mutexLock(&g_mu);
    asAppVersion(tag, g_st.latest, sizeof g_st.latest);
    snprintf(g_checked, sizeof g_checked, "%s", g_st.latest);
    g_st.compare = updCompareVersions(g_st.latest, g_version);
    g_st.has_asset = g_url[0] && size > 0;
    g_st.size = size;
    g_st.got = 0;
    g_st.phase = UPD_CHECKED;
    g_st.message[0] = 0;
    mutexUnlock(&g_mu);
    json_decref(j);
}

static bool looksLikeNro(const char *path, uint64_t size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char magic[4] = {0};
    bool ok = fseek(f, 0x10, SEEK_SET) == 0 && fread(magic, 1, 4, f) == 4 && !memcmp(magic, "NRO0", 4) &&
              fseek(f, 0, SEEK_END) == 0 && (uint64_t)ftell(f) == size;
    fclose(f);
    return ok;
}

static void doDownload(void)
{
    char part[300], done[300], msg[160], err[CURL_ERROR_SIZE] = "";
    snprintf(part, sizeof part, "%s.update.part", g_self);
    snprintf(done, sizeof done, "%s.update", g_self);
    remove(part);
    FILE *f = fopen(part, "wb");
    if (!f) { setPhase(UPD_FAILED, "Could not write to the SD card."); return; }
    mutexLock(&g_mu);
    g_st.got = 0;
    g_st.size = g_asset_size;
    mutexUnlock(&g_mu);
    long code = -1;
    CURL *c = handle();
    if (c) {
        curl_easy_setopt(c, CURLOPT_URL, g_url);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, toFile);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, err);
        CURLcode r = curl_easy_perform(c);
        if (r == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        else if (!err[0]) snprintf(err, sizeof err, "%s", curl_easy_strerror(r));
        curl_easy_cleanup(c);
    }
    bool written = fclose(f) == 0;
    if (g_cancel) { remove(part); setPhase(UPD_IDLE, NULL); return; }
    if (code != 200 || !written || !looksLikeNro(part, g_asset_size)) {
        remove(part);
        if (code == 200) snprintf(msg, sizeof msg, "The download was incomplete. Try again.");
        else if (code < 0) snprintf(msg, sizeof msg, "The download failed (%s).", err);
        else snprintf(msg, sizeof msg, "GitHub answered %ld.", code);
        setPhase(UPD_FAILED, msg);
        return;
    }
    remove(done);
    if (rename(part, done) != 0) { remove(part); setPhase(UPD_FAILED, "Could not save the download."); return; }
    setPhase(UPD_DOWNLOADED, NULL);
}

static void threadMain(void *arg)
{
    (void)arg;
    if (g_job == 1) doCheck();
    else doDownload();
}

static bool startJob(int job, UpdPhase p)
{
    if (g_made) {
        UpdPhase now = updStatus().phase;
        if (now == UPD_CHECKING || now == UPD_DOWNLOADING) return false;
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
        g_made = false;
    }
    g_job = job;
    setPhase(p, NULL);
    Result rc = threadCreate(&g_thread, threadMain, NULL, NULL, 256 * 1024, 0x2C, -2);
    if (R_SUCCEEDED(rc)) rc = threadStart(&g_thread);
    if (R_FAILED(rc)) {
        setPhase(UPD_FAILED, "Could not start the update.");
        return true;
    }
    g_made = true;
    return true;
}
bool updCheck(void) { return startJob(1, UPD_CHECKING); }
bool updDownload(void)
{
    if (!g_url[0]) return false;
    mutexLock(&g_mu);
    snprintf(g_st.latest, sizeof g_st.latest, "%s", g_checked);
    mutexUnlock(&g_mu);
    return startJob(2, UPD_DOWNLOADING);
}

void updAbort(void)
{
    if (g_made) {
        g_cancel = true;
        threadWaitForExit(&g_thread);
        threadClose(&g_thread);
        g_made = false;
        g_cancel = false;
    }
    mutexLock(&g_mu);
    memset(&g_st, 0, sizeof g_st);
    mutexUnlock(&g_mu);
}
void updStop(void)
{
    if (!g_made) return;
    g_cancel = true;
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    g_made = false;
    g_cancel = false;
}

// ---- install ----
bool updInstall(char *err, int err_size)
{
    char update[300], old[300];
    snprintf(update, sizeof update, "%s.update", g_self);
    snprintf(old, sizeof old, "%s.old", g_self);
    if (!looksLikeNro(update, g_asset_size)) { snprintf(err, err_size, "The downloaded file is missing or damaged."); return false; }
    remove(old);
    if (rename(g_self, old) != 0) { snprintf(err, err_size, "The app's file could not be replaced."); return false; }
    if (rename(update, g_self) != 0) {
        rename(old, g_self);  // puts the running version back
        snprintf(err, err_size, "The new version could not be put in place.");
        return false;
    }
    return true;
}
void updCleanup(void)
{
    if (!g_self[0]) return;
    char p[300];
    snprintf(p, sizeof p, "%s.old", g_self);
    remove(p);
    snprintf(p, sizeof p, "%s.update.part", g_self);
    remove(p);
}
