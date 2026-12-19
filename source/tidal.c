#define _GNU_SOURCE
#include "tidal.h"

#include <switch.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <dirent.h>

#include "harness.h"
#include "net.h"

#define AUTH_URL "https://auth.tidal.com/v1/oauth2"
#define API_URL "https://api.tidal.com/v1/"
#define SESSION_FILE APP_DIR "/session.json"
#define SCOPE "r_usr+w_usr+w_sub"

// The "limited input device" client that tidalapi (python-tidal) uses for
// link logins. TIDAL may retire it; then this is the place to change.
static const char CLIENT_ID[] = "fX2JxdmntZWK0ixT";
static const char CLIENT_SECRET[] = "1Nn9AfDAjxrgJFJbKNWLeAyKGVGmINuXPPLHVXAvxAg=";

// The device client tiddl uses: a one-code sign-in that streams FLAC and hi-res.
static const char LOSSLESS_CLIENT_ID[] = "4N3n6Q1x95LL5K7p";
static const char LOSSLESS_CLIENT_SECRET[] = "oKOXfJW371cX6xaZ0PyhgGNBdNLlBZd4AKKYougMjik=";
enum { CLIENT_DEVICE_AAC = 0, CLIENT_DEVICE_LOSSLESS = 1, CLIENT_PKCE = 2 };

// The browser (PKCE) client: the one that gets FLAC and hi-res streams.
static const char PKCE_CLIENT_ID[] = "6BDSRdpK9hqEBTgU";
static const char PKCE_CLIENT_SECRET[] = "xeuPmY7nbpZ9IIbLAcQ93shka1VNheUAqN6IcszjTG8=";
#define PKCE_REDIRECT "https://tidal.com/android/login/auth"
static char g_verifier[64], g_unique[24];

typedef struct {
    int client;
    char access[2048];
    char refresh[2048];
    long long expires_at;  // unix seconds
    long long user_id;
    char country[8];
    char user_name[96];
    char display[96];  // the profile name and picture, for the account list (Switch user)
    char pic[320];
} Session;
static Session S;

static Mutex g_lock;

// ---------------------------------------------------------------- helpers

static const char *jstr(json_t *o, const char *key)
{
    const char *s = json_string_value(json_object_get(o, key));
    return s ? s : "";
}

static long long jint(json_t *o, const char *key)
{
    json_t *v = json_object_get(o, key);
    if (json_is_integer(v)) return json_integer_value(v);
    if (json_is_real(v)) return (long long)json_real_value(v);
    if (json_is_string(v)) return atoll(json_string_value(v));
    return 0;
}

void itemListFree(ItemList *l)
{
    free(l->items);
    l->items = NULL;
    l->count = l->total = 0;
}

void tidalStreamFree(TidalStream *s)
{
    for (int i = 0; i < s->url_count; i++) free(s->urls[i]);
    free(s->urls);
    free(s->seg_start);
    s->seg_start = NULL;
    s->urls = NULL;
    s->url_count = 0;
}

static Item *addItem(ItemList *l)
{
    Item *n = realloc(l->items, sizeof(Item) * (size_t)(l->count + 1));
    if (!n) return NULL;
    l->items = n;
    Item *it = &l->items[l->count++];
    memset(it, 0, sizeof *it);
    it->available = true;
    return it;
}

static void saveSession(void)
{
    json_t *o = json_pack("{s:s, s:s, s:I, s:I, s:s, s:s, s:i}", "access", S.access, "refresh", S.refresh,
                          "expires_at", (json_int_t)S.expires_at, "user_id", (json_int_t)S.user_id,
                          "country", S.country, "user_name", S.user_name, "client", S.client);
    if (o) {
        char path[192];
        snprintf(path, sizeof path, APP_DIR "/session-%lld.json", S.user_id);
        if (S.display[0]) json_object_set_new(o, "display", json_string(S.display));
        if (S.pic[0]) json_object_set_new(o, "pic", json_string(S.pic));
        // Keep the active session readable by earlier builds as well.
        json_object_set_new(o, "active_user", json_integer(S.user_id));
        if (json_dump_file(o, path, JSON_COMPACT) || json_dump_file(o, SESSION_FILE, JSON_COMPACT))
            LOG("tidal: could not save the session");
        json_decref(o);
    }
}

// Fills user id and country from GET sessions.
static bool loadSessionInfo(void)
{
    NetResponse r;
    bool ok = netRequest("GET", API_URL "sessions", NULL, S.access, &r) && r.status == 200;
    if (ok) {
        json_t *o = json_loads(r.data, 0, NULL);
        if (o) {
            S.user_id = jint(o, "userId");
            snprintf(S.country, sizeof S.country, "%s", jstr(o, "countryCode"));
            json_decref(o);
        } else {
            ok = false;
        }
    }
    if (!ok) LOG("tidal: GET sessions -> %ld %.200s", r.status, r.data ? r.data : "");
    netResponseFree(&r);
    if (ok) {
        char url[256];
        snprintf(url, sizeof url, API_URL "users/%lld?countryCode=%s", S.user_id, S.country);
        if (netRequest("GET", url, NULL, S.access, &r) && r.status == 200) {
            json_t *o = json_loads(r.data, 0, NULL);
            const char *name = jstr(o, "firstName");
            if (!*name) name = jstr(o, "username");
            snprintf(S.user_name, sizeof S.user_name, "%s", name);
            json_decref(o);
        }
        netResponseFree(&r);
    }
    return ok;
}

static bool authPost(int client, const char *path, const char *form_tail, NetResponse *r);

static bool takeToken(json_t *o)
{
    const char *access = jstr(o, "access_token");
    if (!*access) return false;
    snprintf(S.access, sizeof S.access, "%s", access);
    const char *refresh = jstr(o, "refresh_token");
    if (*refresh) snprintf(S.refresh, sizeof S.refresh, "%s", refresh);
    S.expires_at = (long long)time(NULL) + jint(o, "expires_in");
    json_t *user = json_object_get(o, "user");
    if (user) {
        S.user_id = jint(user, "userId");
        const char *cc = jstr(user, "countryCode");
        if (*cc) snprintf(S.country, sizeof S.country, "%s", cc);
    }
    return true;
}

static long g_refresh_status;  // the last refresh's HTTP status (400/401: signed out by TIDAL)
static bool refreshToken(void)
{
    if (!S.refresh[0]) return false;
    char tail[2600] = "grant_type=refresh_token&scope=" SCOPE "&refresh_token=";
    netUrlEncode(tail, sizeof tail, S.refresh);
    NetResponse r;
    bool ok = authPost(S.client, "/token", tail, &r) && r.status == 200;
    if (ok) {
        json_t *o = json_loads(r.data, 0, NULL);
        ok = o && takeToken(o);
        json_decref(o);
    }
    g_refresh_status = r.status;
    LOG("tidal: token refresh -> %ld%s", r.status, ok ? "" : " (failed)");
    if (!ok) LOG("tidal: %.300s", r.data ? r.data : "");
    netResponseFree(&r);
    if (ok) saveSession();
    return ok;
}

// GET api.tidal.com/v1/<path>; path may have a query already. Refreshes the
// token once on 401. Returns parsed JSON or NULL (error in err).
static json_t *api(const char *path, char *err, size_t err_size)
{
    char token[2048], url[1024];
    mutexLock(&g_lock);
    if (S.expires_at && time(NULL) > S.expires_at - 60) refreshToken();
    snprintf(token, sizeof token, "%s", S.access);
    snprintf(url, sizeof url, "%s%s%scountryCode=%s", strncmp(path, "http", 4) == 0 ? "" : API_URL, path,
             strchr(path, '?') ? "&" : "?", S.country[0] ? S.country : "US");
    mutexUnlock(&g_lock);
    json_t *out = NULL;
    for (int attempt = 0; attempt < 3; attempt++) {
        NetResponse r;
        // The v2 endpoints want to know which app version is asking.
        bool sent = strstr(url, "/v2/") ? netRequestHeader("GET", url, NULL, token, "x-tidal-client-version: 2.171.1", &r)
                                        : netRequest("GET", url, NULL, token, &r);
        if (sent && r.status == 401 && attempt == 0) {
            netResponseFree(&r);
            mutexLock(&g_lock);
            // Another thread may have refreshed already.
            bool ok = strcmp(token, S.access) != 0 || refreshToken();
            snprintf(token, sizeof token, "%s", S.access);
            mutexUnlock(&g_lock);
            if (ok) continue;
            snprintf(err, err_size, "Signed out by TIDAL: sign in again");
            return NULL;
        }
        if (sent && r.status == 429 && attempt < 2) {  // rate limited: wait a moment
            netResponseFree(&r);
            svcSleepThread(800000000ull);
            continue;
        }
        if (sent && r.status == 200) {
            json_error_t je;
            out = json_loads(r.data, 0, &je);
            if (!out) snprintf(err, err_size, "bad JSON from %s: %s", path, je.text);
        } else {
            json_t *e = sent ? json_loads(r.data, 0, NULL) : NULL;
            const char *msg = e ? jstr(e, "userMessage") : "";
            snprintf(err, err_size, "%s: %.180s", sent ? "TIDAL said" : "network",
                     sent ? (*msg ? msg : "error") : r.error);
            if (sent) snprintf(err + strlen(err), err_size - strlen(err), " (HTTP %ld)", r.status);
            LOG("tidal: GET %s -> %ld %.300s", path, r.status, r.data ? r.data : "");
            json_decref(e);
        }
        netResponseFree(&r);
        break;
    }
    return out;
}

// ---------------------------------------------------------------- session

static Mutex g_mix_lock;  // guards the mix artwork table (below)

static bool loadSession(void);
bool tidalInit(void)
{
    mutexInit(&g_lock);
    mutexInit(&g_mix_lock);
    return loadSession();
}

// The app signed in someone else (the background player, linked to it): their session.
bool tidalReload(void)
{
    mutexLock(&g_lock);
    memset(&S, 0, sizeof S);
    bool ok = loadSession();
    mutexUnlock(&g_lock);
    return ok;
}

static bool loadSession(void)
{
    json_t *o = json_load_file(SESSION_FILE, 0, NULL);
    long long active = jint(o, "active_user");
    if (active > 0) {
        char path[192];
        snprintf(path, sizeof path, APP_DIR "/session-%lld.json", active);
        json_t *profile = json_load_file(path, 0, NULL);
        if (profile && jint(profile, "user_id") == active && *jstr(profile, "refresh")) {
            json_decref(o);
            o = profile;
        } else {
            json_decref(profile);
            if (jint(o, "user_id") != active) {
                json_decref(o);
                return false;
            }
        }
    }
    if (!o) return false;
    snprintf(S.access, sizeof S.access, "%s", jstr(o, "access"));
    snprintf(S.refresh, sizeof S.refresh, "%s", jstr(o, "refresh"));
    S.expires_at = jint(o, "expires_at");
    S.user_id = jint(o, "user_id");
    snprintf(S.country, sizeof S.country, "%s", jstr(o, "country"));
    snprintf(S.user_name, sizeof S.user_name, "%s", jstr(o, "user_name"));
    snprintf(S.display, sizeof S.display, "%s", jstr(o, "display"));
    snprintf(S.pic, sizeof S.pic, "%s", jstr(o, "pic"));
    S.client = jint(o, "pkce") ? CLIENT_PKCE : (int)jint(o, "client");
    json_decref(o);
    if (!active && S.user_id && S.refresh[0]) saveSession();
    LOG("tidal: saved session for user %lld (%s)", S.user_id, S.country);
    return S.refresh[0] && S.user_id;
}

bool tidalIsLossless(void) { return S.client != CLIENT_DEVICE_AAC; }

static void creds(int client, const char **id, const char **secret)
{
    *id = client == CLIENT_PKCE ? PKCE_CLIENT_ID : client == CLIENT_DEVICE_LOSSLESS ? LOSSLESS_CLIENT_ID : CLIENT_ID;
    *secret = client == CLIENT_PKCE         ? PKCE_CLIENT_SECRET
              : client == CLIENT_DEVICE_LOSSLESS ? LOSSLESS_CLIENT_SECRET
                                                 : CLIENT_SECRET;
}

// POST to auth.tidal.com with the client's id and secret both in the form and as
// basic auth (some clients want one, some the other).
static bool authPost(int client, const char *path, const char *form_tail, NetResponse *r)
{
    const char *id, *secret;
    creds(client, &id, &secret);
    char form[4096] = "client_id=";
    netUrlEncode(form, sizeof form, id);
    strncat(form, "&client_secret=", sizeof form - strlen(form) - 1);
    netUrlEncode(form, sizeof form, secret);
    strncat(form, "&", sizeof form - strlen(form) - 1);
    strncat(form, form_tail, sizeof form - strlen(form) - 1);
    char userpwd[160];
    snprintf(userpwd, sizeof userpwd, "%s:%s", id, secret);
    char url[128];
    snprintf(url, sizeof url, AUTH_URL "%s", path);
    return netRequestBasic("POST", url, form, userpwd, r);
}

static void base64Url(const uint8_t *in, size_t n, char *out)
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = a[(v >> 18) & 63];
        out[o++] = a[(v >> 12) & 63];
        if (i + 1 < n) out[o++] = a[(v >> 6) & 63];
        if (i + 2 < n) out[o++] = a[v & 63];
    }
    out[o] = 0;
}

void tidalPkceUrl(char *out, int out_size)
{
    uint8_t rnd[32], hash[32], key[8];
    randomGet(rnd, sizeof rnd);
    randomGet(key, sizeof key);
    base64Url(rnd, sizeof rnd, g_verifier);
    snprintf(g_unique, sizeof g_unique, "%02x%02x%02x%02x%02x%02x%02x%02x", key[0], key[1], key[2], key[3], key[4],
             key[5], key[6], key[7]);
    sha256CalculateHash(hash, g_verifier, strlen(g_verifier));
    char challenge[64];
    base64Url(hash, sizeof hash, challenge);
    snprintf(out, out_size,
             "https://login.tidal.com/authorize?response_type=code&redirect_uri=https%%3A%%2F%%2Ftidal.com%%2Fandroid%%2Flogin%%2Fauth"
             "&client_id=%s&lang=EN&appMode=android&client_unique_key=%s&code_challenge=%s"
             "&code_challenge_method=S256&restrict_signup=true",
             PKCE_CLIENT_ID, g_unique, challenge);
}

bool tidalPkceFinish(const char *redirect_url, char *err, int err_size)
{
    const char *c = strstr(redirect_url, "code=");
    if (!c || !g_verifier[0]) {
        snprintf(err, err_size, "That address has no sign-in code in it (it should contain \"code=\").");
        return false;
    }
    c += 5;
    char code[1024];
    size_t n = strcspn(c, "&# \r\n");
    if (n >= sizeof code) n = sizeof code - 1;
    memcpy(code, c, n);
    code[n] = 0;
    char form[3000] = "grant_type=authorization_code&client_id=";
    netUrlEncode(form, sizeof form, PKCE_CLIENT_ID);
    strncat(form, "&redirect_uri=", sizeof form - strlen(form) - 1);
    netUrlEncode(form, sizeof form, PKCE_REDIRECT);
    strncat(form, "&scope=" SCOPE "&code_verifier=", sizeof form - strlen(form) - 1);
    netUrlEncode(form, sizeof form, g_verifier);
    strncat(form, "&client_unique_key=", sizeof form - strlen(form) - 1);
    netUrlEncode(form, sizeof form, g_unique);
    strncat(form, "&code=", sizeof form - strlen(form) - 1);
    strncat(form, code, sizeof form - strlen(form) - 1);  // already URL-safe as it came in the URL
    NetResponse r;
    bool ok = netRequest("POST", AUTH_URL "/token", form, NULL, &r) && r.status == 200;
    json_t *o = ok ? json_loads(r.data, 0, NULL) : NULL;
    mutexLock(&g_lock);
    if (o && takeToken(o)) {
        S.client = CLIENT_PKCE;
        ok = loadSessionInfo();
        if (!ok) snprintf(err, err_size, "Signed in, but the account details didn't load");
    } else {
        json_t *e = r.data ? json_loads(r.data, 0, NULL) : NULL;
        const char *msg = e ? jstr(e, "error_description") : "";
        snprintf(err, err_size, "TIDAL refused the code (HTTP %ld) %s", r.status, msg);
        json_decref(e);
        ok = false;
    }
    mutexUnlock(&g_lock);
    LOG("tidal: lossless sign-in %s (HTTP %ld)%s%.200s", ok ? "OK" : "failed", r.status, ok ? "" : " ",
        ok ? "" : (r.data ? r.data : ""));
    json_decref(o);
    netResponseFree(&r);
    if (ok) {
        saveSession();
        g_verifier[0] = 0;  // single use
    }
    return ok;
}

bool tidalSignedIn(void) { return S.refresh[0] && S.user_id; }
long long tidalUserId(void) { return S.user_id; }
const char *tidalUserName(void) { return S.user_name; }

// A picture value: a full URL, or an image id like a cover's.
static void pictureUrl(const char *v, char *out, int out_size)
{
    if (!v || !*v || *out) return;
    if (strncmp(v, "http", 4) == 0) snprintf(out, out_size, "%s", v);
    else if (strlen(v) >= 32) tidalCoverUrl(v, 320, out, out_size);  // (210 is refused: 403)
}

static char g_user_pic[512];  // the last profile picture found (the phone page shows it)
const char *tidalUserPicture(void) { return S.pic[0] ? S.pic : g_user_pic; }
bool tidalLoadProfile(char *name, int name_size, char *pic, int pic_size)
{
    char err[256], path[200];
    name[0] = pic[0] = 0;
    mutexLock(&g_lock);
    long long id = S.user_id;
    mutexUnlock(&g_lock);
    if (!id) return false;
    // The public profile (name and picture people see on shared playlists).
    snprintf(path, sizeof path, "https://api.tidal.com/v2/profiles/%lld", id);
    json_t *o = api(path, err, sizeof err);
    if (o) {
        snprintf(name, name_size, "%s", jstr(o, "name"));
        json_t *p = json_object_get(o, "picture");
        if (json_is_string(p)) pictureUrl(json_string_value(p), pic, pic_size);
        else if (json_is_object(p)) pictureUrl(jstr(p, "url"), pic, pic_size);
        pictureUrl(jstr(o, "profilePicture"), pic, pic_size);
        pictureUrl(jstr(o, "imageUrl"), pic, pic_size);
        json_decref(o);
    }
    snprintf(path, sizeof path, "users/%lld", id);
    o = api(path, err, sizeof err);
    if (o) {
        static const char *keys[] = {"nickname", "fullName", "firstName"};
        for (int i = 0; i < 3 && !name[0]; i++) snprintf(name, name_size, "%s", jstr(o, keys[i]));
        pictureUrl(jstr(o, "picture"), pic, pic_size);
        json_decref(o);
    }
    if (!name[0]) {
        snprintf(path, sizeof path, "https://api.tidal.com/v2/user-playlists/%lld/public?limit=1", id);
        o = api(path, err, sizeof err);
        if (o) {
            json_t *pr = json_object_get(o, "profile");
            snprintf(name, name_size, "%s", jstr(pr, "name"));
            json_decref(o);
        }
    }
    LOG("tidal: profile name '%s', picture %s", name, pic[0] ? pic : "(none)");
    snprintf(g_user_pic, sizeof g_user_pic, "%s", pic);
    mutexLock(&g_lock);
    if (S.user_id == id && name[0] && (strcmp(S.display, name) || strcmp(S.pic, pic))) {
        snprintf(S.display, sizeof S.display, "%s", name);
        snprintf(S.pic, sizeof S.pic, "%s", pic);
        saveSession();  // remembered for the account list
    }
    mutexUnlock(&g_lock);
    if (name[0]) {
        mutexLock(&g_lock);
        snprintf(S.user_name, sizeof S.user_name, "%s", name);
        saveSession();
        mutexUnlock(&g_lock);
    }
    return name[0] != 0;
}

// Accounts signed in here before and never signed out (their session-<id>.json), but the
// current one; Switch user offers them without signing in again.
int tidalAccounts(TidalAccount *out, int max)
{
    DIR *d = opendir(APP_DIR);
    if (!d) return 0;
    int n = 0;
    long long me = tidalUserId();
    struct dirent *e;
    while (n < max && (e = readdir(d))) {
        long long id = 0;
        char tail[8] = "";
        if (sscanf(e->d_name, "session-%lld.%5s", &id, tail) != 2 || strcmp(tail, "json") || id <= 0 || id == me) continue;
        char path[192];
        snprintf(path, sizeof path, APP_DIR "/session-%lld.json", id);
        json_t *o = json_load_file(path, 0, NULL);
        if (o && jint(o, "user_id") == id && *jstr(o, "refresh")) {
            TidalAccount *a = &out[n++];
            memset(a, 0, sizeof *a);
            a->id = id;
            const char *nm = *jstr(o, "display") ? jstr(o, "display") : jstr(o, "user_name");
            snprintf(a->name, sizeof a->name, "%s", *nm ? nm : "TIDAL account");
            snprintf(a->pic, sizeof a->pic, "%s", jstr(o, "pic"));
        }
        json_decref(o);
    }
    closedir(d);
    return n;
}

// Makes a remembered account the signed-in one (its saved tokens; no sign-in), once its
// sign-in is checked with TIDAL. 1: switched; -1: TIDAL signed it out (sign in again);
// 0: couldn't (no network...). Otherwise the current account stays exactly as it was.
int tidalSwitchTo(long long id)
{
    char path[192];
    snprintf(path, sizeof path, APP_DIR "/session-%lld.json", id);
    json_t *o = json_load_file(path, 0, NULL);
    bool ok = o && jint(o, "user_id") == id && *jstr(o, "refresh");
    json_decref(o);
    if (!ok) return 0;
    mutexLock(&g_lock);
    Session previous = S;
    int result = 0;
    memset(&S, 0, sizeof S);
    json_t *cur = json_load_file(path, 0, NULL);
    if (cur) json_object_set_new(cur, "active_user", json_integer(id)), json_dump_file(cur, SESSION_FILE, JSON_COMPACT);
    json_decref(cur);
    g_refresh_status = 0;
    ok = loadSession() && S.user_id == id && refreshToken();
    if (ok) result = 1;
    else if (g_refresh_status == 400 || g_refresh_status == 401) result = -1;
    if (!ok) {
        S = previous;
        saveSession();  // back as it was
    }
    mutexUnlock(&g_lock);
    LOG("tidal: switch to user %lld: %s", id, result > 0 ? "ok" : result < 0 ? "signed out by TIDAL" : "failed");
    return result;
}

void tidalSignOut(void)
{
    char path[192];
    snprintf(path, sizeof path, APP_DIR "/session-%lld.json", S.user_id);
    remove(path);
    remove(SESSION_FILE);
    memset(&S, 0, sizeof S);
}

bool tidalLoginStart(TidalLogin *out)
{
    memset(out, 0, sizeof *out);
    char form[256] = "client_id=";
    netUrlEncode(form, sizeof form, LOSSLESS_CLIENT_ID);
    strncat(form, "&scope=" SCOPE, sizeof form - strlen(form) - 1);
    NetResponse r;
    bool ok = netRequest("POST", AUTH_URL "/device_authorization", form, NULL, &r) && r.status == 200;
    json_t *o = ok ? json_loads(r.data, 0, NULL) : NULL;
    if (o) {
        snprintf(out->device_code, sizeof out->device_code, "%s", jstr(o, "deviceCode"));
        snprintf(out->user_code, sizeof out->user_code, "%s", jstr(o, "userCode"));
        const char *full = jstr(o, "verificationUriComplete");
        snprintf(out->url, sizeof out->url, "%s", *full ? full : jstr(o, "verificationUri"));
        out->interval = (int)jint(o, "interval");
        out->expires_in = (int)jint(o, "expiresIn");
        if (out->interval < 2) out->interval = 2;
        json_decref(o);
        ok = out->device_code[0] != 0;
    } else {
        ok = false;
    }
    if (!ok) {
        snprintf(out->error, sizeof out->error, "Could not start sign-in (HTTP %ld) %.150s", r.status, r.error);
        LOG("tidal: device_authorization -> %ld %.300s", r.status, r.data ? r.data : "");
    } else {
        LOG("tidal: sign in at https://%s (code %s, %d s)", out->url, out->user_code, out->expires_in);
    }
    netResponseFree(&r);
    return ok;
}

int tidalLoginPoll(TidalLogin *login)
{
    char tail[512] = "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code&scope=" SCOPE "&device_code=";
    netUrlEncode(tail, sizeof tail, login->device_code);
    NetResponse r;
    bool sent = authPost(CLIENT_DEVICE_LOSSLESS, "/token", tail, &r);
    int result = 0;
    json_t *o = sent ? json_loads(r.data, 0, NULL) : NULL;
    if (sent && r.status == 200 && o) {
        mutexLock(&g_lock);
        Session previous = S;
        S = (Session){.client = CLIENT_DEVICE_LOSSLESS};
        bool info = takeToken(o) && S.refresh[0] && loadSessionInfo() && S.user_id > 0;
        if (info) {
            saveSession();
            LOG("tidal: signed in as user %lld (%s)", S.user_id, S.country);
            result = 1;
        } else {
            S = previous;
            snprintf(login->error, sizeof login->error, "Signed in, but the account details didn't load");
            result = -1;
        }
        mutexUnlock(&g_lock);
    } else if (o) {
        const char *e = jstr(o, "error");
        if (strcmp(e, "authorization_pending") == 0 || strcmp(e, "slow_down") == 0) {
            result = 0;
        } else {
            bool expired = strcmp(e, "expired_token") == 0;
            snprintf(login->error, sizeof login->error, "%s",
                     expired ? "The code expired. Press A for a new one." : *e ? e : "Sign-in failed");
            LOG("tidal: token poll -> %ld %.300s", r.status, r.data);
            result = expired ? -2 : -1;
        }
    }
    json_decref(o);
    netResponseFree(&r);
    return result;
}

// ---------------------------------------------------------------- lists

static void artistNames(json_t *o, char *out, size_t size)
{
    out[0] = 0;
    json_t *arr = json_object_get(o, "artists");
    size_t n = json_array_size(arr);
    for (size_t i = 0; i < n && i < 3; i++) {
        if (i) strncat(out, ", ", size - strlen(out) - 1);
        strncat(out, jstr(json_array_get(arr, i), "name"), size - strlen(out) - 1);
    }
    if (!out[0]) snprintf(out, size, "%s", jstr(json_object_get(o, "artist"), "name"));
}

static void artistId(json_t *o, char *out, size_t size)
{
    long long id = jint(json_array_get(json_object_get(o, "artists"), 0), "id");
    if (!id) id = jint(json_object_get(o, "artist"), "id");
    if (id) snprintf(out, size, "%lld", id);
    else out[0] = 0;
}

// "2023-05-01T12:34:56.000+0000" -> 20230501123456 (0 if absent)
static long long dateNum(const char *s)
{
    long long v = 0;
    int digits = 0;
    for (; *s && digits < 14; s++) {
        if (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s - '0');
            digits++;
        } else if (*s == '.' || *s == '+' || *s == 'Z') {
            break;
        }
    }
    while (digits > 0 && digits < 14) {
        v *= 10;
        digits++;
    }
    return v;
}

// e: the list entry (may hold "created" when the object is wrapped), o: the object itself
typedef void (*Reader)(json_t *e, json_t *o, ItemList *out);

static void readTrack(json_t *e, json_t *t, ItemList *out)
{
    if (!json_is_object(t)) return;
    Item *it = addItem(out);
    if (!it) return;
    it->kind = ITEM_TRACK;
    it->order = out->count - 1;
    snprintf(it->id, sizeof it->id, "%lld", jint(t, "id"));
    const char *version = jstr(t, "version");
    if (*version) snprintf(it->title, sizeof it->title, "%s (%s)", jstr(t, "title"), version);
    else snprintf(it->title, sizeof it->title, "%s", jstr(t, "title"));
    artistNames(t, it->artist, sizeof it->artist);
    artistId(t, it->artist_id, sizeof it->artist_id);
    json_t *album = json_object_get(t, "album");
    snprintf(it->album, sizeof it->album, "%s", jstr(album, "title"));
    if (jint(album, "id")) snprintf(it->album_id, sizeof it->album_id, "%lld", jint(album, "id"));
    snprintf(it->subtitle, sizeof it->subtitle, "%s  ·  %s", it->artist, it->album);
    snprintf(it->cover, sizeof it->cover, "%s", jstr(album, "cover"));
    it->duration = (int)jint(t, "duration");
    it->track_no = (int)jint(t, "trackNumber");
    it->disc = (short)jint(t, "volumeNumber");
    it->popularity = (short)jint(t, "popularity");
    it->explicit_lyrics = json_is_true(json_object_get(t, "explicit"));
    json_t *st = json_object_get(t, "streamReady");
    it->available = !json_is_false(st) && !json_is_false(json_object_get(t, "allowStreaming"));
    it->added = dateNum(jstr(e, "created"));
    if (!it->added) it->added = dateNum(jstr(t, "dateAdded"));
    it->released = (int)(dateNum(jstr(album, "releaseDate")) / 1000000);
    if (!it->released) it->released = (int)(dateNum(jstr(t, "streamStartDate")) / 1000000);
}

static void readAlbum(json_t *e, json_t *a, ItemList *out)
{
    if (!json_is_object(a)) return;
    Item *it = addItem(out);
    if (!it) return;
    it->kind = ITEM_ALBUM;
    it->order = out->count - 1;
    snprintf(it->id, sizeof it->id, "%lld", jint(a, "id"));
    snprintf(it->title, sizeof it->title, "%s", jstr(a, "title"));
    snprintf(it->album, sizeof it->album, "%s", it->title);
    snprintf(it->album_id, sizeof it->album_id, "%s", it->id);
    artistNames(a, it->artist, sizeof it->artist);
    artistId(a, it->artist_id, sizeof it->artist_id);
    const char *date = jstr(a, "releaseDate");
    snprintf(it->subtitle, sizeof it->subtitle, "%s%s%.4s  ·  %lld tracks", it->artist, *date ? "  ·  " : "", date,
             jint(a, "numberOfTracks"));
    snprintf(it->cover, sizeof it->cover, "%s", jstr(a, "cover"));
    it->released = (int)(dateNum(date) / 1000000);
    it->duration = (int)jint(a, "duration");
    it->added = dateNum(jstr(e, "created"));
    it->popularity = (short)jint(a, "popularity");
}

static void readPlaylist(json_t *e, json_t *p, ItemList *out)
{
    if (!json_is_object(p)) return;
    Item *it = addItem(out);
    if (!it) return;
    it->kind = ITEM_PLAYLIST;
    it->order = out->count - 1;
    snprintf(it->id, sizeof it->id, "%s", jstr(p, "uuid"));
    snprintf(it->title, sizeof it->title, "%s", jstr(p, "title"));
    const char *by = jstr(json_object_get(p, "creator"), "name");
    snprintf(it->artist, sizeof it->artist, "%s", by);
    snprintf(it->subtitle, sizeof it->subtitle, "%lld tracks%s%s", jint(p, "numberOfTracks"), *by ? "  ·  by " : "",
             by);
    const char *img = jstr(p, "squareImage");
    snprintf(it->cover, sizeof it->cover, "%s", *img ? img : jstr(p, "image"));
    it->duration = (int)jint(p, "duration");
    it->updated = dateNum(jstr(p, "lastItemAddedAt"));
    long long lu = dateNum(jstr(p, "lastUpdated"));
    if (lu > it->updated) it->updated = lu;
    it->added = dateNum(jstr(e, "created"));
    if (!it->added) it->added = dateNum(jstr(p, "created"));
    if (!it->updated) it->updated = it->added;
    it->popularity = (short)jint(p, "popularity");
}

static TidalProgress g_progress;
static __thread bool t_quiet;  // this thread's lists don't report progress (the action thread)
static void *g_progress_ctx;

void tidalSetProgress(TidalProgress fn, void *ctx)
{
    g_progress = fn;
    g_progress_ctx = ctx;
}

static void readPage(json_t *o, const char *unwrap, Reader read, ItemList *out)
{
    json_t *items = json_object_get(o, "items");
    size_t n = json_array_size(items);
    for (size_t i = 0; i < n; i++) {
        json_t *e = json_array_get(items, i);
        read(e, unwrap ? json_object_get(e, unwrap) : e, out);
    }
}

#define FETCHERS 4

typedef struct {
    const char *path;
    int page_size, pages;
    json_t **got;     // per page: the response, once fetched
    char *failed;     // per page: 1 if it failed
    int next;         // next page to claim
    Mutex lock;
    char error[256];
} PageJob;

static void pageMain(void *arg)
{
    PageJob *j = arg;
    for (;;) {
        mutexLock(&j->lock);
        int i = j->next < j->pages && !j->error[0] ? j->next++ : -1;
        mutexUnlock(&j->lock);
        if (i < 0) return;
        char p[512], err[256] = "";
        snprintf(p, sizeof p, "%s%slimit=%d&offset=%d", j->path, strchr(j->path, '?') ? "&" : "?", j->page_size,
                 i * j->page_size);
        json_t *o = api(p, err, sizeof err);
        mutexLock(&j->lock);
        if (o) j->got[i] = o;
        else {
            j->failed[i] = 1;
            if (!j->error[0]) snprintf(j->error, sizeof j->error, "%s", err);
        }
        mutexUnlock(&j->lock);
    }
}

// Pages through path (which must take limit/offset) up to max items: the first
// page, then the rest FETCHERS at a time, merged in order as they arrive.
// unwrap: the key under each "items" entry that holds the object, or NULL.
static bool listAll(const char *path, const char *unwrap, Reader read, int max, int page_size, ItemList *out)
{
    memset(out, 0, sizeof *out);
    char p[512];
    snprintf(p, sizeof p, "%s%slimit=%d&offset=0", path, strchr(path, '?') ? "&" : "?", page_size);
    json_t *o = api(p, out->error, sizeof out->error);
    if (!o && page_size > 50 && strstr(out->error, "page size")) {
        page_size = 50;
        out->error[0] = 0;
        snprintf(p, sizeof p, "%s%slimit=%d&offset=0", path, strchr(path, '?') ? "&" : "?", page_size);
        o = api(p, out->error, sizeof out->error);
    }
    if (!o) return false;
    out->total = (int)jint(o, "totalNumberOfItems");
    int first = (int)json_array_size(json_object_get(o, "items"));
    // The server's own page size. A page can hold fewer than that: the total counts tracks TIDAL
    // leaves out (no longer available), and asking again from there repeats the last ones.
    int served = (int)jint(o, "limit");
    if (served <= 0) served = first;
    readPage(o, unwrap, read, out);
    json_decref(o);
    if (g_progress && !t_quiet) g_progress(out, g_progress_ctx);
    int want = out->total < max ? out->total : max;
    if (first == 0 || first >= want || served >= want) return true;
    if (served < page_size) page_size = served;

    PageJob j = {.path = path, .page_size = page_size};
    j.pages = (want + page_size - 1) / page_size;
    j.next = 1;
    j.got = calloc((size_t)j.pages, sizeof(json_t *));
    j.failed = calloc((size_t)j.pages, 1);
    mutexInit(&j.lock);
    Thread th[FETCHERS];
    int started = 0;
    for (int i = 0; i < FETCHERS && i < j.pages - 1; i++) {
        if (R_FAILED(threadCreate(&th[started], pageMain, &j, NULL, 0x40000, 0x2C, -2))) break;
        if (R_FAILED(threadStart(&th[started]))) {
            threadClose(&th[started]);
            break;
        }
        started++;
    }
    if (!started) pageMain(&j);  // no threads: fetch here

    u64 t0 = armGetSystemTick();
    for (int i = 1; i < j.pages;) {
        mutexLock(&j.lock);
        json_t *pg = j.got[i];
        bool bad = j.failed[i];
        j.got[i] = NULL;
        mutexUnlock(&j.lock);
        if (bad) break;
        if (!pg) {
            svcSleepThread(15000000ull);
            continue;
        }
        size_t n = json_array_size(json_object_get(pg, "items"));
        readPage(pg, unwrap, read, out);
        json_decref(pg);
        if (g_progress && !t_quiet) g_progress(out, g_progress_ctx);
        i++;
        if (n == 0) break;
    }
    mutexLock(&j.lock);
    j.next = j.pages;  // stop anyone still going
    mutexUnlock(&j.lock);
    for (int i = 0; i < started; i++) {
        threadWaitForExit(&th[i]);
        threadClose(&th[i]);
    }
    for (int i = 0; i < j.pages; i++) json_decref(j.got[i]);
    if (j.error[0] && out->count < want) snprintf(out->error, sizeof out->error, "%s", j.error);
    free(j.got);
    free(j.failed);
    LOG("tidal: %s: %d of %d in %d pages, %.1f s", path, out->count, out->total, j.pages,
        armTicksToNs(armGetSystemTick() - t0) / 1e9);
    return true;
}

bool tidalFavoriteTracks(ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "users/%lld/favorites/tracks?order=DATE&orderDirection=DESC", S.user_id);
    return listAll(p, "item", readTrack, 5000, 100, out);
}

bool tidalFavoriteAlbums(ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "users/%lld/favorites/albums?order=DATE&orderDirection=DESC", S.user_id);
    return listAll(p, "item", readAlbum, 2000, 100, out);
}

bool tidalPlaylists(ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "users/%lld/playlistsAndFavoritePlaylists?order=DATE&orderDirection=DESC", S.user_id);
    return listAll(p, "playlist", readPlaylist, 1000, 50, out);
}

bool tidalAlbumTracks(const char *album_id, ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "albums/%s/tracks", album_id);
    return listAll(p, NULL, readTrack, 500, 100, out);
}

bool tidalPlaylistTracks(const char *uuid, ItemList *out)
{
    char p[160];
    snprintf(p, sizeof p, "playlists/%s/tracks", uuid);
    return listAll(p, NULL, readTrack, 10000, 100, out);
}

static void readArtist(json_t *e, json_t *a, ItemList *out)
{
    (void)e;
    if (!json_is_object(a)) return;
    Item *it = addItem(out);
    if (!it) return;
    it->kind = ITEM_ARTIST;
    it->order = out->count - 1;
    it->available = true;
    snprintf(it->id, sizeof it->id, "%lld", jint(a, "id"));
    snprintf(it->title, sizeof it->title, "%s", jstr(a, "name"));
    snprintf(it->artist, sizeof it->artist, "%s", it->title);
    snprintf(it->cover, sizeof it->cover, "%s", jstr(a, "picture"));
    // No photo: TIDAL names one of their album covers to show instead.
    if (!it->cover[0]) snprintf(it->cover, sizeof it->cover, "%s", jstr(a, "selectedAlbumCoverFallback"));
    snprintf(it->subtitle, sizeof it->subtitle, "Artist");
    it->popularity = (short)jint(a, "popularity");
}

// Reads up to max items of the list at path (one request) into out, appending.
static int appendList(const char *path, Reader read, int max, ItemList *out, long long *total)
{
    char err[256];
    json_t *o = api(path, err, sizeof err);
    if (!o) {
        if (!out->count) snprintf(out->error, sizeof out->error, "%s", err);
        return 0;
    }
    json_t *items = json_object_get(o, "items");
    int n = 0;
    for (size_t i = 0; i < json_array_size(items) && n < max; i++, n++) {
        json_t *e = json_array_get(items, i);
        json_t *inner = json_object_get(e, "item");
        read(e, inner ? inner : e, out);
    }
    if (total) *total = jint(o, "totalNumberOfItems");
    json_decref(o);
    return n;
}

// An artist's album, with what kind of release it is kept in disc (0 album, 1 EP, 2 single) for a moment.
static void readAlbumTyped(json_t *e, json_t *a, ItemList *out)
{
    int before = out->count;
    readAlbum(e, a, out);
    if (out->count == before) return;
    const char *type = jstr(a, "type");
    out->items[out->count - 1].disc = !strcmp(type, "EP") ? 1 : !strcmp(type, "SINGLE") ? 2 : 0;
}

static void artistHeader(ItemList *out, const char *title, const char *id)
{
    Item *it = addItem(out);
    if (!it) return;
    it->kind = ITEM_HEADER;
    it->order = out->count - 1;
    snprintf(it->title, sizeof it->title, "%s", title);
    snprintf(it->id, sizeof it->id, "%s", id);
}

static void pageRowsWanted(const char *path, const char *want, ItemList *out);

int tidalArtistsOf(ItemKind kind, const char *id, ArtistRef out[ARTISTS_MAX])
{
    static struct { ItemKind kind; char id[24]; int n; ArtistRef a[ARTISTS_MAX]; } seen[24];
    static int next;
    static Mutex lock;
    if ((kind != ITEM_TRACK && kind != ITEM_ALBUM) || !id[0]) return 0;
    mutexLock(&lock);
    for (int i = 0; i < 24; i++)
        if (seen[i].n && seen[i].kind == kind && !strcmp(seen[i].id, id)) {
            int n = seen[i].n;
            memcpy(out, seen[i].a, sizeof seen[i].a);
            mutexUnlock(&lock);
            return n;
        }
    mutexUnlock(&lock);
    char p[96], err[256] = "";
    snprintf(p, sizeof p, "%s/%s", kind == ITEM_ALBUM ? "albums" : "tracks", id);
    json_t *o = api(p, err, sizeof err), *arr = json_object_get(o, "artists");
    int n = 0;
    memset(out, 0, sizeof(ArtistRef) * ARTISTS_MAX);
    for (size_t i = 0; i < json_array_size(arr) && n < ARTISTS_MAX; i++) {
        json_t *a = json_array_get(arr, i);
        if (!jint(a, "id") || !*jstr(a, "name")) continue;
        snprintf(out[n].id, sizeof out[n].id, "%lld", jint(a, "id"));
        snprintf(out[n].name, sizeof out[n].name, "%s", jstr(a, "name"));
        snprintf(out[n].cover, sizeof out[n].cover, "%s", jstr(a, "picture"));
        n++;
    }
    json_decref(o);
    LOG("tidal: %s has %d artists %s", p, n, err);
    if (!n) return 0;
    mutexLock(&lock);
    seen[next].kind = kind, seen[next].n = n;
    snprintf(seen[next].id, sizeof seen[next].id, "%s", id);
    memcpy(seen[next].a, out, sizeof seen[next].a);
    next = (next + 1) % 24;
    mutexUnlock(&lock);
    return n;
}

bool tidalArtist(const char *artist_id, ItemList *out)
{
    memset(out, 0, sizeof *out);
    char p[160];
    ItemList top = {0}, rel = {0};
    long long total = 0;
    snprintf(p, sizeof p, "artists/%s/toptracks?limit=10", artist_id);
    appendList(p, readTrack, 10, &top, &total);
    snprintf(p, sizeof p, "artists/%s/albums?limit=100", artist_id);
    appendList(p, readAlbumTyped, 100, &rel, NULL);
    snprintf(p, sizeof p, "artists/%s/albums?filter=EPSANDSINGLES&limit=100", artist_id);
    appendList(p, readAlbumTyped, 100, &rel, NULL);
    // The artist's picture (or the album cover TIDAL shows instead), for the page's header.
    char pic[64] = "", err[256];
    snprintf(p, sizeof p, "artists/%s", artist_id);
    json_t *ao = api(p, err, sizeof err);
    snprintf(pic, sizeof pic, "%s", jstr(ao, "picture"));
    if (!pic[0]) snprintf(pic, sizeof pic, "%s", jstr(ao, "selectedAlbumCoverFallback"));
    json_decref(ao);
    if (!top.count && !rel.count) snprintf(out->error, sizeof out->error, "%s", top.error[0] ? top.error : rel.error);
    // Top tracks whose album came without its cover: the artist's own copy of that album, else ask.
    for (int i = 0; i < top.count; i++) {
        Item *t = &top.items[i];
        for (int k = 0; !t->cover[0] && k < rel.count; k++)
            if (rel.items[k].cover[0] && (!strcmp(rel.items[k].id, t->album_id) || !strcasecmp(rel.items[k].title, t->album)))
                snprintf(t->cover, sizeof t->cover, "%s", rel.items[k].cover);
        if (!t->cover[0] && t->album_id[0]) {
            char err[256];
            snprintf(p, sizeof p, "albums/%s", t->album_id);
            json_t *a = api(p, err, sizeof err);
            snprintf(t->cover, sizeof t->cover, "%s", jstr(a, "cover"));
            json_decref(a);
        }
        if (!t->cover[0]) LOG("tidal: top track %s (album %s) has no cover", t->id, t->album_id);
    }
    // Rows: Top tracks (then "More top tracks"), Albums & EPs, Singles.
    if (top.count) {
        artistHeader(out, "Top tracks", "top");
        for (int i = 0; i < top.count; i++) {
            Item *it = addItem(out);
            if (it) *it = top.items[i], it->order = out->count - 1;
        }
        if (total > top.count) {
            Item *it = addItem(out);
            if (it) {
                it->kind = ITEM_MENU;
                it->order = out->count - 1;
                it->available = true;
                snprintf(it->id, sizeof it->id, "%s", artist_id);
                snprintf(it->title, sizeof it->title, "More top tracks");
                snprintf(it->subtitle, sizeof it->subtitle, "%lld in all", total);
            }
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        bool any = false;
        for (int i = 0; i < rel.count; i++) {
            Item r = rel.items[i];
            if ((r.disc == 2) != (pass == 1)) continue;
            // TIDAL lists each version (explicit, clean, Dolby Atmos...): show a title once per year.
            bool dup = false;
            for (int k = 0; k < i && !dup; k++)
                dup = (rel.items[k].disc == 2) == (pass == 1) && rel.items[k].released / 10000 == r.released / 10000 &&
                      strcasecmp(rel.items[k].title, r.title) == 0;
            if (dup) continue;
            if (!any) artistHeader(out, pass ? "Singles" : "Albums & EPs", pass ? "singles" : "albums"), any = true;
            int year = r.released / 10000;
            if (year) snprintf(r.subtitle, sizeof r.subtitle, "%d%s", year, r.disc == 1 ? "  ·  EP" : "");
            else snprintf(r.subtitle, sizeof r.subtitle, "%s", r.disc == 1 ? "EP" : r.disc == 2 ? "Single" : "Album");
            r.disc = 0;
            Item *it = addItem(out);
            if (it) *it = r, it->order = out->count - 1;
        }
    }
    itemListFree(&top);
    itemListFree(&rel);
    snprintf(p, sizeof p, "pages/artist?artistId=%s&deviceType=PHONE&locale=en_GB", artist_id);
    pageRowsWanted(p, "Appears On|Related Artists", out);
    for (int i = 0; i < out->count; i++)  // the TIDAL app's name for the row
        if (out->items[i].kind == ITEM_HEADER && strcasecmp(out->items[i].title, "Related Artists") == 0)
            snprintf(out->items[i].title, sizeof out->items[i].title, "Fans also like");
    bool fans = false;
    for (int i = 0; i < out->count && !fans; i++)
        fans = out->items[i].kind == ITEM_HEADER && strcasecmp(out->items[i].title, "Fans also like") == 0;
    if (!fans) {  // the page had no such row: TIDAL's similar artists instead
        ItemList sim = {0};
        snprintf(p, sizeof p, "artists/%s/similar?limit=20", artist_id);
        appendList(p, readArtist, 20, &sim, NULL);
        LOG("tidal: artist %s: no Fans also like row, %d similar", artist_id, sim.count);
        if (sim.count) artistHeader(out, "Fans also like", "similar");
        for (int i = 0; i < sim.count; i++) {
            Item *it = addItem(out);
            if (it) *it = sim.items[i], it->order = out->count - 1;
        }
        itemListFree(&sim);
    }
    if (out->count && out->items[0].kind == ITEM_HEADER) snprintf(out->items[0].cover, sizeof out->items[0].cover, "%s", pic);
    out->total = out->count;
    return out->count > 0;
}

bool tidalLyrics(const char *track_id, char **plain, char **synced, char *err, size_t err_size)
{
    char p[96];
    *plain = *synced = NULL;
    snprintf(p, sizeof p, "tracks/%s/lyrics", track_id);
    json_t *o = api(p, err, err_size);
    if (!o) return false;
    const char *l = jstr(o, "lyrics"), *sub = jstr(o, "subtitles");
    if (*l) *plain = strdup(l);
    if (*sub) *synced = strdup(sub);
    LOG("tidal: lyrics %s: %zu chars, synced %zu chars (%s)", track_id, strlen(l), strlen(sub), jstr(o, "lyricsProvider"));
    json_decref(o);
    return true;
}

// Appends to a growing string; false when out of memory.
static bool textAdd(char **buf, size_t *len, size_t *cap, const char *s, size_t n)
{
    if (*len + n + 1 > *cap) {
        size_t c = (*len + n + 1) * 2 + 256;
        char *m = realloc(*buf, c);
        if (!m) return false;
        *buf = m;
        *cap = c;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = 0;
    return true;
}

char *tidalArtistBio(const char *artist_id, char *err, int err_size)
{
    char p[128];
    snprintf(p, sizeof p, "artists/%s/bio", artist_id);
    json_t *o = api(p, err, (size_t)err_size);
    if (!o) return NULL;
    const char *t = jstr(o, "text");
    if (!*t) t = jstr(o, "summary");
    char *out = NULL;
    size_t len = 0, cap = 0;
    // TIDAL's markup: [wimpLink ...]name[/wimpLink] links and <br/> line breaks. Keep the words.
    for (const char *c = t; *c;) {
        if (*c == '[') {
            const char *e = strchr(c, ']');
            if (e) {
                c = e + 1;
                continue;
            }
        }
        if (*c == '<') {
            const char *e = strchr(c, '>');
            if (e) {
                if (!strncasecmp(c, "<br", 3) || !strncasecmp(c, "<p", 2)) textAdd(&out, &len, &cap, "\n", 1);
                c = e + 1;
                continue;
            }
        }
        if (!strncmp(c, "&amp;", 5)) textAdd(&out, &len, &cap, "&", 1), c += 5;
        else if (!strncmp(c, "&quot;", 6)) textAdd(&out, &len, &cap, "\"", 1), c += 6;
        else if (!strncmp(c, "&#39;", 5)) textAdd(&out, &len, &cap, "'", 1), c += 5;
        else textAdd(&out, &len, &cap, c, 1), c++;
    }
    if (out && *jstr(o, "source")) {
        textAdd(&out, &len, &cap, "\n\n", 2);
        char src[96];
        snprintf(src, sizeof src, "Source: %s", jstr(o, "source"));
        textAdd(&out, &len, &cap, src, strlen(src));
    }
    json_decref(o);
    if (!out) snprintf(err, (size_t)err_size, "There's no bio for this artist.");
    return out;
}

// One credit type's names, joined with commas.
static void creditNames(json_t *credit, char *out, size_t size)
{
    out[0] = 0;
    json_t *cs = json_object_get(credit, "contributors");
    for (size_t i = 0; i < json_array_size(cs); i++) {
        const char *n = jstr(json_array_get(cs, i), "name");
        if (!*n) continue;
        size_t l = strlen(out);
        snprintf(out + l, size - l, "%s%s", l ? ", " : "", n);
    }
}

int tidalAlbumYear(const char *album_id)
{
    char p[64], err[128];
    snprintf(p, sizeof p, "albums/%s", album_id);
    json_t *o = api(p, err, sizeof err);
    if (!o) return 0;
    int y = (int)(dateNum(jstr(o, "releaseDate")) / 10000000000LL);
    json_decref(o);
    return y > 1000 && y < 3000 ? y : 0;
}

char *tidalAlbumCredits(const char *album_id, char *err, int err_size)
{
    char p[160];
    snprintf(p, sizeof p, "albums/%s/items/credits?replace=true&includeContributors=true&limit=100", album_id);
    json_t *o = api(p, err, (size_t)err_size);
    if (!o) return NULL;
    char *out = NULL;
    size_t len = 0, cap = 0;
    // The whole album first: each role once, with everyone who did it on any track.
    enum { ROLES = 48 };
    struct { char type[64]; char names[600]; } *roles = calloc(ROLES, sizeof *roles);
    int nroles = 0;
    json_t *items = json_object_get(o, "items");
    for (size_t i = 0; roles && i < json_array_size(items); i++) {
        json_t *cr = json_object_get(json_array_get(items, i), "credits");
        for (size_t k = 0; k < json_array_size(cr); k++) {
            json_t *c = json_array_get(cr, k);
            const char *type = jstr(c, "type");
            if (!*type) continue;
            int r = 0;
            while (r < nroles && strcmp(roles[r].type, type)) r++;
            if (r == nroles) {
                if (nroles == ROLES) continue;
                snprintf(roles[nroles++].type, sizeof roles[0].type, "%s", type);
            }
            json_t *cs = json_object_get(c, "contributors");
            for (size_t m = 0; m < json_array_size(cs); m++) {
                const char *n = jstr(json_array_get(cs, m), "name");
                char *nm = roles[r].names;
                if (!*n) continue;
                // Already listed? (whole names only)
                bool dup = false;
                for (char *f = strstr(nm, n); f && !dup; f = strstr(f + 1, n)) {
                    char after = f[strlen(n)];
                    dup = (f == nm || (f - nm >= 2 && f[-2] == ',')) && (after == 0 || after == ',');
                }
                size_t l = strlen(nm);
                if (!dup) snprintf(nm + l, sizeof roles[0].names - l, "%s%s", l ? ", " : "", n);
            }
        }
    }
    char line[900];
    if (nroles) textAdd(&out, &len, &cap, "\x01" "Album\n", 7);
    for (int r = 0; r < nroles; r++) {
        int n = snprintf(line, sizeof line, "%s\t%s\n", roles[r].type, roles[r].names);
        textAdd(&out, &len, &cap, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1));
    }
    free(roles);
    // Then track by track.
    for (size_t i = 0; i < json_array_size(items); i++) {
        json_t *e = json_array_get(items, i), *t = json_object_get(e, "item");
        json_t *cr = json_object_get(e, "credits");
        if (!json_array_size(cr)) continue;
        int n = snprintf(line, sizeof line, "\n\x01%lld. %s\n", jint(t, "trackNumber"), jstr(t, "title"));
        textAdd(&out, &len, &cap, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1));
        for (size_t k = 0; k < json_array_size(cr); k++) {
            json_t *c = json_array_get(cr, k);
            char names[700];
            creditNames(c, names, sizeof names);
            n = snprintf(line, sizeof line, "%s\t%s\n", jstr(c, "type"), names);
            textAdd(&out, &len, &cap, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1));
        }
    }
    json_decref(o);
    if (!out) snprintf(err, (size_t)err_size, "TIDAL has no credits for this album.");
    return out;
}

bool tidalTrackRadio(const char *track_id, ItemList *out)
{
    char p[160];
    snprintf(p, sizeof p, "tracks/%s/radio", track_id);
    if (listAll(p, NULL, readTrack, 100, 100, out) && out->count) return true;
    // Newer accounts: the track's own mix ("TRACK_MIX") is its radio.
    char err[256] = "";
    snprintf(p, sizeof p, "tracks/%s", track_id);
    json_t *t = api(p, err, sizeof err);
    char mix[64];
    snprintf(mix, sizeof mix, "%s", jstr(json_object_get(t, "mixes"), "TRACK_MIX"));
    json_decref(t);
    LOG("tidal: track radio %s: v1 radio %s, mix '%s'", track_id, out->error, mix);
    if (!mix[0]) return false;
    itemListFree(out);
    memset(out, 0, sizeof *out);
    return tidalMixTracks(mix, out);
}

bool tidalArtistRadio(const char *artist_id, ItemList *out)
{
    char p[160];
    snprintf(p, sizeof p, "artists/%s/radio", artist_id);
    if (listAll(p, NULL, readTrack, 100, 100, out) && out->count) return true;
    // Newer accounts: the artist's own mix ("ARTIST_MIX") is its radio.
    char err[256] = "", mix[64];
    snprintf(p, sizeof p, "artists/%s", artist_id);
    json_t *a = api(p, err, sizeof err);
    snprintf(mix, sizeof mix, "%s", jstr(json_object_get(a, "mixes"), "ARTIST_MIX"));
    json_decref(a);
    LOG("tidal: artist radio %s: v1 radio %s, mix '%s'", artist_id, out->error, mix);
    if (!mix[0]) {
        snprintf(out->error, sizeof out->error, "TIDAL has no radio for this artist.");
        return false;
    }
    itemListFree(out);
    memset(out, 0, sizeof *out);
    return tidalMixTracks(mix, out);
}

bool tidalArtistTopTracks(const char *artist_id, ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "artists/%s/toptracks", artist_id);
    return listAll(p, NULL, readTrack, 300, 50, out);
}

bool tidalSearch(const char *query, int types, ItemList *out)
{
    memset(out, 0, sizeof *out);
    if (!(types & SEARCH_ALL)) types = SEARCH_ALL;
    static const char *const NAMES[] = {"ARTISTS", "ALBUMS", "TRACKS", "PLAYLISTS"};
    char p[600] = "search?types=";
    int kinds = 0;
    for (int g = 0; g < 4; g++)
        if (types & (1 << g)) snprintf(p + strlen(p), sizeof p - strlen(p), "%s%s", kinds++ ? "," : "", NAMES[g]);
    strcat(p, kinds == 1 ? "&limit=50&query=" : "&limit=30&query=");
    netUrlEncode(p, sizeof p, query);
    json_t *o = api(p, out->error, sizeof out->error);
    if (!o) return false;
    // Best matches of each kind: a few artists, then albums, tracks, playlists.
    static const struct { const char *key; Reader read; int max; } groups[] = {
        {"artists", readArtist, 4}, {"albums", readAlbum, 8}, {"tracks", readTrack, 30}, {"playlists", readPlaylist, 6}};
    for (int g = 0; g < 4; g++) {
        if (!(types & (1 << g))) continue;
        json_t *items = json_object_get(json_object_get(o, groups[g].key), "items");
        int max = kinds == 1 ? 50 : groups[g].max;  // one kind alone: as many as came
        for (size_t i = 0; i < json_array_size(items) && (int)i < max; i++) {
            json_t *e = json_array_get(items, i);
            groups[g].read(e, e, out);
        }
    }
    out->total = out->count;
    json_decref(o);
    return true;
}

static void readMix(json_t *e, json_t *m, ItemList *out);
static void readRecentItem(json_t *e, ItemList *out)
{
    json_t *o = json_object_get(e, "data");
    if (!json_is_object(o)) o = json_object_get(e, "item");
    if (!json_is_object(o)) o = e;
    const char *type = jstr(e, "type");
    if (!*type) type = jstr(o, "type");
    if (strcasestr(type, "MIX")) readMix(e, o, out);  // for the Last played sort of My Mixes & Radio
    else if (*jstr(o, "uuid")) readPlaylist(e, o, out);
    else if (strcasestr(type, "TRACK") || json_object_get(o, "trackNumber")) readTrack(e, o, out);
    else if (strcasestr(type, "ALBUM") || json_object_get(o, "numberOfTracks")) readAlbum(e, o, out);
}

// Looks through any JSON for lists whose title says "recently played" (the home
// feed's layout changes, so this doesn't rely on it).
static void findRecent(json_t *j, ItemList *out, int depth)
{
    if (depth > 8) return;
    if (json_is_array(j)) {
        for (size_t i = 0; i < json_array_size(j); i++) findRecent(json_array_get(j, i), out, depth + 1);
        return;
    }
    if (!json_is_object(j)) return;
    const char *title = jstr(j, "title"), *type = jstr(j, "type");
    json_t *items = json_object_get(j, "items");
    if (!json_is_array(items)) items = json_object_get(json_object_get(j, "pagedList"), "items");
    if (json_is_array(items) && (*title || *type)) {
        bool recent = strcasestr(title, "recently played") || strcasestr(title, "jump back") ||
                      strcasestr(type, "RECENTLY") || strcasestr(type, "CONTINUE");
        json_t *first = json_array_get(items, 0);
        json_t *fd = json_object_get(first, "data");
        LOG("tidal: home list '%.60s' (%s, id %.40s), %d items, first: %s '%.40s'%s", title, type, jstr(j, "moduleId"),
            (int)json_array_size(items), jstr(first, "type"), jstr(fd ? fd : first, "title"),
            recent ? " <- recently played" : "");
        if (recent) {
            // The home screen shows a few; "view all" has the full list.
            const char *all = jstr(j, "viewAll");
            LOG("tidal: recently played list, view all: %.200s", all);
            if (*all && out->count == 0) {
                char p[600], err[256] = "";
                snprintf(p, sizeof p, "https://api.tidal.com/v2/%s%slimit=50&deviceType=PHONE&platform=ANDROID&locale=en_GB",
                         all, strchr(all, '?') ? "&" : "?");
                json_t *more = api(p, err, sizeof err);
                json_t *mi = json_object_get(more, "items");
                for (size_t i = 0; i < json_array_size(mi); i++) readRecentItem(json_array_get(mi, i), out);
                LOG("tidal: view all -> %d items %s", out->count, err);
                json_decref(more);
            }
            if (out->count == 0)
                for (size_t i = 0; i < json_array_size(items); i++) readRecentItem(json_array_get(items, i), out);
            return;
        }
    }
    const char *k;
    json_t *v;
    json_object_foreach(j, k, v)
    {
        if (json_is_array(v) || json_is_object(v)) findRecent(v, out, depth + 1);
    }
}



// ---------------------------------------------------------------- mixes, artists, home

// Mix artwork comes as full image URLs (with a token), too long for Item.cover, so a mix's
// cover is "mx-<id>" and tidalCoverUrl looks the URLs up here.
#define MIX_IMAGES 192
static struct {
    char id[48];
    char url[3][640];  // small, medium, large
} g_mix_img[MIX_IMAGES];
static int g_mix_img_next;

static void mixImageSet(const char *id, const char *small, const char *medium, const char *large)
{
    mutexLock(&g_mix_lock);
    int slot = -1;
    for (int i = 0; i < MIX_IMAGES && slot < 0; i++)
        if (strcmp(g_mix_img[i].id, id) == 0) slot = i;
    if (slot < 0) slot = g_mix_img_next++ % MIX_IMAGES;
    snprintf(g_mix_img[slot].id, sizeof g_mix_img[slot].id, "%s", id);
    const char *u[3] = {small, medium, large};
    for (int k = 0; k < 3; k++) snprintf(g_mix_img[slot].url[k], sizeof g_mix_img[slot].url[k], "%s", u[k] ? u[k] : "");
    mutexUnlock(&g_mix_lock);
}

static bool mixImageUrl(const char *id, int size, char *out, int out_size)
{
    bool ok = false;
    mutexLock(&g_mix_lock);
    for (int i = 0; i < MIX_IMAGES && !ok; i++) {
        if (strcmp(g_mix_img[i].id, id) != 0) continue;
        int want = size <= 320 ? 0 : size <= 640 ? 1 : 2;
        // The size asked for, else the nearest one there is.
        static const int order[3][3] = {{0, 1, 2}, {1, 2, 0}, {2, 1, 0}};
        for (int k = 0; k < 3 && !ok; k++) {
            const char *u = g_mix_img[i].url[order[want][k]];
            if (*u) snprintf(out, out_size, "%s", u), ok = true;
        }
    }
    mutexUnlock(&g_mix_lock);
    return ok;
}

static const char *textInfo(json_t *o, const char *info, const char *plain)
{
    const char *t = jstr(json_object_get(o, info), "text");
    return *t ? t : jstr(o, plain);
}

// A mix, from either API: v1 pages ("title", "subTitle", "images": {SMALL: {url}}) or the
// v2 feed ("titleTextInfo", "mixImages": [{size, url}]).
static void readMix(json_t *e, json_t *m, ItemList *out)
{
    (void)e;
    if (!json_is_object(m) || !*jstr(m, "id")) return;
    Item *it = addItem(out);
    if (!it) return;
    it->kind = ITEM_MIX;
    it->order = out->count - 1;
    it->available = true;
    snprintf(it->id, sizeof it->id, "%s", jstr(m, "id"));
    snprintf(it->title, sizeof it->title, "%s", textInfo(m, "titleTextInfo", "title"));
    snprintf(it->subtitle, sizeof it->subtitle, "%s", textInfo(m, "subtitleTextInfo", "subTitle"));
    if (!it->subtitle[0]) snprintf(it->subtitle, sizeof it->subtitle, "%s", textInfo(m, "subTitleTextInfo", "subTitle"));
    if (!it->title[0]) snprintf(it->title, sizeof it->title, "%s", *it->subtitle ? it->subtitle : "Mix");
    const char *url[3] = {"", "", ""};
    json_t *imgs = json_object_get(m, "images");
    if (json_is_object(imgs)) {
        url[0] = jstr(json_object_get(imgs, "SMALL"), "url");
        url[1] = jstr(json_object_get(imgs, "MEDIUM"), "url");
        url[2] = jstr(json_object_get(imgs, "LARGE"), "url");
    }
    json_t *mi = json_object_get(m, "mixImages");
    for (size_t i = 0; i < json_array_size(mi); i++) {
        json_t *x = json_array_get(mi, i);
        const char *sz = jstr(x, "size");
        int k = strcmp(sz, "SMALL") == 0 ? 0 : strcmp(sz, "MEDIUM") == 0 ? 1 : strcmp(sz, "LARGE") == 0 ? 2 : -1;
        if (k >= 0) url[k] = jstr(x, "url");
    }
    if (*url[0] || *url[1] || *url[2]) {
        snprintf(it->cover, sizeof it->cover, "mx-%.58s", it->id);
        mixImageSet(it->cover, url[0], url[1], url[2]);
    }
}

// Finds v1 page modules (rows -> modules -> pagedList.items) and reads their items.
static void readPageModules(json_t *page, const char *module_type, Reader read, ItemList *out)
{
    json_t *rows = json_object_get(page, "rows");
    for (size_t r = 0; r < json_array_size(rows); r++) {
        json_t *mods = json_object_get(json_array_get(rows, r), "modules");
        for (size_t m = 0; m < json_array_size(mods); m++) {
            json_t *mod = json_array_get(mods, m);
            if (module_type && strcmp(jstr(mod, "type"), module_type) != 0) continue;
            json_t *items = json_object_get(json_object_get(mod, "pagedList"), "items");
            for (size_t i = 0; i < json_array_size(items); i++) {
                json_t *e = json_array_get(items, i);
                json_t *inner = json_object_get(e, "item");
                read(e, inner ? inner : e, out);
            }
        }
    }
}

static void readArtistFav(json_t *e, json_t *a, ItemList *out)
{
    readArtist(e, a, out);
    if (out->count && out->items[out->count - 1].kind == ITEM_ARTIST)
        out->items[out->count - 1].added = dateNum(jstr(e, "created"));
}

bool tidalFavoriteArtists(ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "users/%lld/favorites/artists?order=DATE&orderDirection=DESC", S.user_id);
    return listAll(p, "item", readArtistFav, 2000, 100, out);
}

static bool hasId(const ItemList *l, const char *id)
{
    for (int i = 0; i < l->count; i++)
        if (strcmp(l->items[i].id, id) == 0) return true;
    return false;
}

#define HOME_FEED "https://api.tidal.com/v2/home/feed/static?limit=20&deviceType=PHONE&platform=ANDROID&locale=en_GB&timeOffset=%2B00:00"

bool tidalMyMixes(ItemList *out)
{
    memset(out, 0, sizeof *out);
    json_t *o = api("pages/my_collection_my_mixes?deviceType=PHONE&locale=en_GB", out->error, sizeof out->error);
    if (o) readPageModules(o, "MIX_LIST", readMix, out);
    json_decref(o);
    // Then the radio stations and mixes the home feed suggests, ones not already here.
    char err[256] = "";
    json_t *feed = api(HOME_FEED, err, sizeof err);
    json_t *mods = json_object_get(feed, "items");
    for (size_t m = 0; m < json_array_size(mods); m++) {
        json_t *items = json_object_get(json_array_get(mods, m), "items");
        for (size_t i = 0; i < json_array_size(items); i++) {
            json_t *e = json_array_get(items, i);
            json_t *d = json_object_get(e, "data");
            if (strcmp(jstr(e, "type"), "MIX") != 0 || hasId(out, jstr(d, "id"))) continue;
            readMix(e, d, out);
        }
    }
    json_decref(feed);
    out->total = out->count;
    if (out->count) out->error[0] = 0;
    LOG("tidal: my mixes: %d (first '%.40s' / '%.40s')", out->count, out->count ? out->items[0].title : "",
        out->count ? out->items[0].subtitle : "");
    return out->count > 0;
}

bool tidalMixTracks(const char *mix_id, ItemList *out)
{
    char p[160];
    snprintf(p, sizeof p, "mixes/%s/items", mix_id);
    if (listAll(p, "item", readTrack, 500, 100, out) && out->count) return true;
    itemListFree(out);
    memset(out, 0, sizeof *out);
    snprintf(p, sizeof p, "pages/mix?mixId=%s&deviceType=PHONE&locale=en_GB", mix_id);
    json_t *o = api(p, out->error, sizeof out->error);
    if (o) readPageModules(o, "TRACK_LIST", readTrack, out);
    json_decref(o);
    out->total = out->count;
    return out->count > 0;
}

// Reads one home-feed entry by its type.
static void readFeedEntry(json_t *e, ItemList *out)
{
    const char *type = jstr(e, "type");
    json_t *d = json_object_get(e, "data");
    if (!json_is_object(d)) return;
    if (strcmp(type, "ALBUM") == 0) readAlbum(e, d, out);
    else if (strcmp(type, "PLAYLIST") == 0) readPlaylist(e, d, out);
    else if (strcmp(type, "TRACK") == 0) readTrack(e, d, out);
    else if (strcmp(type, "ARTIST") == 0) readArtist(e, d, out);
    else if (strcmp(type, "MIX") == 0) readMix(e, d, out);
}

static void addHeader(ItemList *out, const char *title, const char *id)
{
    Item *h = addItem(out);
    if (!h) return;
    h->kind = ITEM_HEADER;
    h->order = out->count - 1;
    snprintf(h->title, sizeof h->title, "%s", title);
    snprintf(h->id, sizeof h->id, "%s", id);
}

// Puts rows (a header and its items) into out as its second row.
static void insertSecondRow(ItemList *out, const ItemList *rows)
{
    if (rows->count < 2 || rows->items[0].kind != ITEM_HEADER) return;
    int at = out->count ? 1 : 0;  // after the first row
    while (at < out->count && out->items[at].kind != ITEM_HEADER) at++;
    Item *n = realloc(out->items, sizeof(Item) * (size_t)(out->count + rows->count));
    if (!n) return;
    out->items = n;
    memmove(n + at + rows->count, n + at, sizeof(Item) * (size_t)(out->count - at));
    memcpy(n + at, rows->items, sizeof(Item) * (size_t)rows->count);
    out->count += rows->count;
    for (int i = 0; i < out->count; i++) n[i].order = i;
}

static void nrKick(void);

// "For you": the home feed's rows, each as an ITEM_HEADER followed by its items.
static bool homeForYou(ItemList *out)
{
    json_t *o = api(HOME_FEED, out->error, sizeof out->error);
    if (!o) return false;
    json_t *mods = json_object_get(o, "items");
    for (size_t m = 0; m < json_array_size(mods); m++) {
        json_t *mod = json_array_get(mods, m);
        json_t *items = json_object_get(mod, "items");
        if (!json_array_size(items)) continue;
        const char *title = jstr(mod, "title");
        // Shortcuts is the phone app's grid of recent things (and web links such as Rewind):
        // the same albums and playlists as Recently played, just below it.
        if (strcmp(jstr(mod, "type"), "SHORTCUT_LIST") == 0) continue;
        int header = out->count;
        // "Because you listened to" rows name their album, artist or playlist in header.data.
        char full[192];
        json_t *hd = json_object_get(json_object_get(mod, "header"), "data");
        const char *subj = *jstr(hd, "title") ? jstr(hd, "title") : jstr(hd, "name");
        snprintf(full, sizeof full, "%s%s%s", title, *title && *subj ? " " : "", subj);
        addHeader(out, *full ? full : "For you", jstr(mod, "moduleId"));
        for (size_t i = 0; i < json_array_size(items) && i < 20; i++) readFeedEntry(json_array_get(items, i), out);
        if (out->count == header + 1) out->count--;  // nothing we can show in it
    }
    json_decref(o);
    // New Releases (the v1 home page's "New Albums"), as the second row.
    ItemList nr = {0};
    pageRowsWanted("pages/home?deviceType=PHONE&locale=en_GB", "New Albums", &nr);
    if (nr.count > 1 && nr.items[0].kind == ITEM_HEADER) {
        snprintf(nr.items[0].title, sizeof nr.items[0].title, "New Releases");
        insertSecondRow(out, &nr);
    }
    itemListFree(&nr);
    // New from artists you like (ours, below): above TIDAL's own New Releases once it is known.
    if (out->count) {
        ItemList mine = {0};
        nrKick();
        if (tidalNewForYouRow(&mine)) insertSecondRow(out, &mine);
        itemListFree(&mine);
    }
    return out->count > 0;
}

// A promotion tile (Featured): an album or playlist given by id, with its own picture and text.
static void readPromotion(json_t *e, ItemList *out)
{
    const char *type = jstr(e, "type");
    bool album = strcmp(type, "ALBUM") == 0, playlist = strcmp(type, "PLAYLIST") == 0;
    if (!album && !playlist) return;  // articles, videos, web links
    Item *it = addItem(out);
    if (!it) return;
    it->kind = album ? ITEM_ALBUM : ITEM_PLAYLIST;
    it->order = out->count - 1;
    it->available = true;
    snprintf(it->id, sizeof it->id, "%s", jstr(e, "artifactId"));
    snprintf(it->title, sizeof it->title, "%s", *jstr(e, "shortHeader") ? jstr(e, "shortHeader") : jstr(e, "header"));
    snprintf(it->subtitle, sizeof it->subtitle, "%s", jstr(e, "shortSubHeader"));
    snprintf(it->artist, sizeof it->artist, "%s", jstr(e, "shortSubHeader"));
    snprintf(it->cover, sizeof it->cover, "%s", jstr(e, "imageId"));
}

// Reads a v1 page's rows of albums, playlists, tracks, mixes and artists as Home rows,
// skipping any row whose title is already there.
static void readPageRows(json_t *page, ItemList *out)
{
    static const struct { const char *type; Reader read; } kinds[] = {
        {"PLAYLIST_LIST", readPlaylist}, {"ALBUM_LIST", readAlbum}, {"TRACK_LIST", readTrack},
        {"MIX_LIST", readMix}, {"ARTIST_LIST", readArtist}};
    json_t *rows = json_object_get(page, "rows");
    for (size_t r = 0; r < json_array_size(rows); r++) {
        json_t *mods = json_object_get(json_array_get(rows, r), "modules");
        for (size_t m = 0; m < json_array_size(mods); m++) {
            json_t *mod = json_array_get(mods, m);
            const char *type = jstr(mod, "type"), *title = jstr(mod, "title");
            bool promo = strstr(type, "PROMOTIONS") != NULL;
            Reader read = NULL;
            for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++)
                if (strcmp(type, kinds[k].type) == 0) read = kinds[k].read;
            json_t *items = promo ? json_object_get(mod, "items")
                                  : json_object_get(json_object_get(mod, "pagedList"), "items");
            bool mixed = !read && !promo && json_array_size(items);  // items carry their own type
            LOG("tidal: page module %s '%.40s', %d items", type, title, (int)json_array_size(items));
            if ((!read && !promo && !mixed) || !json_array_size(items)) continue;
            bool seen = false;
            for (int i = 0; i < out->count && !seen; i++)
                seen = out->items[i].kind == ITEM_HEADER && strcmp(out->items[i].title, *title ? title : "Featured") == 0;
            if (seen) continue;
            int header = out->count;
            addHeader(out, *title ? title : "Featured", jstr(mod, "id"));
            for (size_t i = 0; i < json_array_size(items) && i < 20; i++) {
                json_t *e = json_array_get(items, i);
                json_t *inner = json_object_get(e, "item");
                if (promo) readPromotion(e, out);
                else if (read) read(e, inner ? inner : e, out);
                else if (inner) {  // {type, item}
                    const char *t = jstr(e, "type");
                    if (strcmp(t, "ALBUM") == 0) readAlbum(e, inner, out);
                    else if (strcmp(t, "PLAYLIST") == 0) readPlaylist(e, inner, out);
                    else if (strcmp(t, "TRACK") == 0) readTrack(e, inner, out);
                    else if (strcmp(t, "MIX") == 0) readMix(e, inner, out);
                    else if (strcmp(t, "ARTIST") == 0) readArtist(e, inner, out);
                }
            }
            if (out->count == header + 1) out->count--;
        }
    }
}

// Rows of a v1 page (pages/album, pages/artist) whose titles contain one of `want`
// (|-separated, any case), appended to out after an ITEM_HEADER each.
static void pageRowsWanted(const char *path, const char *want, ItemList *out)
{
    char err[256];
    json_t *o = api(path, err, sizeof err);
    if (!o) {
        LOG("tidal: %s: %s", path, err);
        return;
    }
    ItemList rows = {0};
    readPageRows(o, &rows);
    json_decref(o);
    bool keep = false;
    for (int i = 0; i < rows.count; i++) {
        Item *it = &rows.items[i];
        if (it->kind == ITEM_HEADER) {
            keep = false;
            for (const char *w = want; *w && !keep;) {
                const char *e = strchr(w, '|');
                int n = e ? (int)(e - w) : (int)strlen(w);
                char one[64];
                snprintf(one, sizeof one, "%.*s", n, w);
                keep = strcasestr(it->title, one) != NULL;
                w += n + (e ? 1 : 0);
            }
        }
        if (!keep) continue;
        Item *c = addItem(out);
        if (c) *c = *it, c->order = out->count - 1;
    }
    itemListFree(&rows);
}

void tidalAlbumRows(const char *album_id, ItemList *out)
{
    char p[160];
    snprintf(p, sizeof p, "pages/album?albumId=%s&deviceType=PHONE&locale=en_GB", album_id);
    pageRowsWanted(p, "More Albums|Related Albums|Related Artists", out);
}

// A v1 page (pages/genre_rock, pages/mood_chill...) as Home-style rows.
bool tidalPage(const char *path, ItemList *out)
{
    memset(out, 0, sizeof *out);
    char p[400];
    snprintf(p, sizeof p, "%s%sdeviceType=PHONE&locale=en_GB", path, strchr(path, '?') ? "&" : "?");
    json_t *o = api(p, out->error, sizeof out->error);
    if (!o) return false;
    readPageRows(o, out);
    json_decref(o);
    out->total = out->count;
    LOG("tidal: page %s: %d items %s", path, out->count, out->error);
    if (out->count) out->error[0] = 0;
    return out->count > 0;
}

// The links of Explore's "Genres" or "Moods & Activities" cloud (`which` is matched against the
// module title), as ITEM_MENU items whose id is the page's apiPath.
bool tidalPageLinks(const char *which, ItemList *out)
{
    memset(out, 0, sizeof *out);
    json_t *o = api("pages/explore?deviceType=PHONE&locale=en_GB", out->error, sizeof out->error);
    if (!o) return false;
    json_t *rows = json_object_get(o, "rows");
    for (size_t r = 0; r < json_array_size(rows); r++) {
        json_t *mods = json_object_get(json_array_get(rows, r), "modules");
        for (size_t m = 0; m < json_array_size(mods); m++) {
            json_t *mod = json_array_get(mods, m);
            if (!strstr(jstr(mod, "type"), "PAGE_LINKS") || !strcasestr(jstr(mod, "title"), which)) continue;
            json_t *items = json_object_get(json_object_get(mod, "pagedList"), "items");
            if (!json_array_size(items)) items = json_object_get(mod, "items");
            for (size_t i = 0; i < json_array_size(items); i++) {
                json_t *e = json_array_get(items, i);
                const char *path = jstr(e, "apiPath");
                if (strncmp(path, "pages/", 6) != 0) continue;
                Item *it = addItem(out);
                if (!it) break;
                it->kind = ITEM_MENU;
                it->order = out->count - 1;
                snprintf(it->id, sizeof it->id, "%s", path);
                snprintf(it->title, sizeof it->title, "%s", jstr(e, "title"));
            }
        }
    }
    json_decref(o);
    out->total = out->count;
    LOG("tidal: %s links: %d", which, out->count);
    if (!out->count && !out->error[0]) snprintf(out->error, sizeof out->error, "TIDAL sent no %s", which);
    return out->count > 0;
}

// The editorial tab: rows of Genres and Moods (each opens its page), then TIDAL's own picks from its v1 home
// page (new and updated playlists, staff picks and so on), then the Featured promotions on Explore.
static void addLinkRow(ItemList *out, const char *title, const char *which)
{
    ItemList l;
    tidalPageLinks(which, &l);
    if (l.count) {
        addHeader(out, title, which);
        for (int i = 0; i < l.count; i++) {
            Item *it = addItem(out);
            if (it) *it = l.items[i], it->order = out->count - 1;
        }
    }
    itemListFree(&l);
}

static bool homeExplore(ItemList *out)
{
    addLinkRow(out, "Genres", "Genres");
    addLinkRow(out, "Moods", "Moods");
    json_t *o = api("pages/home?deviceType=PHONE&locale=en_GB", out->error, sizeof out->error);
    if (o) readPageRows(o, out);
    json_decref(o);
    char err[256] = "";
    o = api("pages/explore?deviceType=PHONE&locale=en_GB", err, sizeof err);
    if (o) readPageRows(o, out);
    json_decref(o);
    return out->count > 0;
}

bool tidalHome(int tab, ItemList *out)
{
    memset(out, 0, sizeof *out);
    bool ok = tab == 1 ? homeExplore(out) : homeForYou(out);
    out->total = out->count;
    int rows = 0;
    for (int i = 0; i < out->count; i++) rows += out->items[i].kind == ITEM_HEADER;
    LOG("tidal: home tab %d: %d rows, %d items %s", tab, rows, out->count - rows, out->error);
    if (ok) out->error[0] = 0;
    return ok;
}

// ---- New from artists you like (Luke, 18 Dec): releases of the last NR_DAYS days by artists
// the user has liked, or whose tracks or albums they have liked. TIDAL has no such list, so
// each artist's releases are asked for: in the background, at most every NR_LIFE seconds, and
// kept in a file so that the row is there at once the next time.
#define NR_LIFE (12 * 3600)
#define NR_DAYS 90
#define NR_ARTISTS 50
#define NR_MAX 30
#define NR_ROW_ID "nr-mine"
static Mutex g_nr_lock;
static ItemList g_nr;          // the albums, newest first
static long long g_nr_user;    // whose they are
static long long g_nr_at;      // when they were fetched (unix time)
static Thread g_nr_thread;
static bool g_nr_started;      // the thread exists (running or finished)
static volatile bool g_nr_running, g_nr_stop;
static volatile u32 g_nr_version;

static void nrPath(char *out, size_t size, long long user) { snprintf(out, size, APP_DIR "/newrel-%lld.json", user); }

static void nrSave(const ItemList *l, long long user, long long at)
{
    json_t *o = json_object(), *a = json_array();
    for (int i = 0; i < l->count; i++) {
        const Item *it = &l->items[i];
        json_array_append_new(a, json_pack("{s:s, s:s, s:s, s:s, s:s, s:i}", "id", it->id, "title", it->title, "artist", it->artist,
                                           "artist_id", it->artist_id, "cover", it->cover, "released", it->released));
    }
    json_object_set_new(o, "at", json_integer(at));
    json_object_set_new(o, "albums", a);
    char path[128];
    nrPath(path, sizeof path, user);
    if (json_dump_file(o, path, JSON_COMPACT)) LOG("tidal: couldn't save the new releases");
    json_decref(o);
}

// The saved list of this user, whatever its age; false if there is none.
static bool nrLoad(long long user, ItemList *l, long long *at)
{
    char path[128];
    nrPath(path, sizeof path, user);
    json_t *o = json_load_file(path, 0, NULL), *a = json_object_get(o, "albums");
    memset(l, 0, sizeof *l);
    if (!o) return false;
    *at = json_integer_value(json_object_get(o, "at"));
    for (size_t i = 0; i < json_array_size(a) && i < NR_MAX; i++) {
        json_t *e = json_array_get(a, i);
        Item *it = addItem(l);
        if (!it) break;
        it->kind = ITEM_ALBUM;
        snprintf(it->id, sizeof it->id, "%s", jstr(e, "id"));
        snprintf(it->title, sizeof it->title, "%s", jstr(e, "title"));
        snprintf(it->album, sizeof it->album, "%s", it->title);
        snprintf(it->album_id, sizeof it->album_id, "%s", it->id);
        snprintf(it->artist, sizeof it->artist, "%s", jstr(e, "artist"));
        snprintf(it->artist_id, sizeof it->artist_id, "%s", jstr(e, "artist_id"));
        snprintf(it->cover, sizeof it->cover, "%s", jstr(e, "cover"));
        it->released = (int)jint(e, "released");
        snprintf(it->subtitle, sizeof it->subtitle, "%s", it->artist);
    }
    json_decref(o);
    return true;
}

typedef struct { char id[24]; int score; } NrArtist;
static int nrByScore(const void *a, const void *b) { return ((const NrArtist *)b)->score - ((const NrArtist *)a)->score; }
static int nrByDate(const void *a, const void *b) { return ((const Item *)b)->released - ((const Item *)a)->released; }
static void nrCount(NrArtist *c, int *n, int max, const char *id, int score)
{
    if (!id[0]) return;
    for (int i = 0; i < *n; i++)
        if (!strcmp(c[i].id, id)) {
            c[i].score += score;
            return;
        }
    if (*n >= max) return;
    snprintf(c[*n].id, sizeof c[*n].id, "%s", id);
    c[(*n)++].score = score;
}

static void nrMain(void *arg)
{
    (void)arg;
    t_quiet = true;
    long long user = S.user_id;
    u64 t0 = armGetSystemTick();
    ItemList arts = {0}, tr = {0}, al = {0}, found = {0};
    tidalFavoriteArtists(&arts);
    if (!g_nr_stop) tidalFavoriteAlbums(&al);
    if (!g_nr_stop) tidalFavoriteTracks(&tr);
    // Who to ask about: liked artists first, then the artists most of the liked albums and tracks are by.
    int max = arts.count + al.count + tr.count + 1, n = 0;
    NrArtist *c = calloc((size_t)max, sizeof *c);
    for (int i = 0; c && i < arts.count; i++) nrCount(c, &n, max, arts.items[i].id, 100000 - i);
    for (int i = 0; c && i < al.count; i++) nrCount(c, &n, max, al.items[i].artist_id, 3);
    for (int i = 0; c && i < tr.count; i++) nrCount(c, &n, max, tr.items[i].artist_id, 1);
    if (c) qsort(c, (size_t)n, sizeof *c, nrByScore);
    int liked = arts.count, asked = 0;
    itemListFree(&arts);
    itemListFree(&al);
    itemListFree(&tr);
    time_t then = time(NULL) - (time_t)NR_DAYS * 86400, today = time(NULL);
    struct tm tm;
    gmtime_r(&then, &tm);
    int from = (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
    gmtime_r(&today, &tm);
    int until = (tm.tm_year + 1900) * 10000 + (tm.tm_mon + 1) * 100 + tm.tm_mday;
    for (int i = 0; c && i < n && i < NR_ARTISTS && !g_nr_stop && S.user_id == user; i++, asked++) {
        for (int pass = 0; pass < 2 && !g_nr_stop; pass++) {
            ItemList rel = {0};
            char p[160];
            snprintf(p, sizeof p, "artists/%s/albums?%slimit=15", c[i].id, pass ? "filter=EPSANDSINGLES&" : "");
            appendList(p, readAlbum, 15, &rel, NULL);
            if (i == 0 && rel.count) LOG("tidal: new releases: first answer runs %d to %d", rel.items[0].released, rel.items[rel.count - 1].released);
            for (int k = 0; k < rel.count; k++) {
                const Item *r = &rel.items[k];
                if (r->released < from || r->released > until) continue;  // old, or not out yet
                bool dup = false;  // each version (explicit, clean...) is listed: one of them
                for (int q = 0; q < found.count && !dup; q++)
                    dup = !strcmp(found.items[q].id, r->id) ||
                          (!strcasecmp(found.items[q].title, r->title) && !strcasecmp(found.items[q].artist, r->artist));
                Item *it = dup ? NULL : addItem(&found);
                if (!it) continue;
                *it = *r;
                snprintf(it->subtitle, sizeof it->subtitle, "%s", it->artist);
            }
            itemListFree(&rel);
        }
    }
    free(c);
    bool whole = !g_nr_stop && S.user_id == user;
    if (whole) {
        if (found.count) qsort(found.items, (size_t)found.count, sizeof(Item), nrByDate);
        if (found.count > NR_MAX) found.count = NR_MAX;
        for (int i = 0; i < found.count; i++) found.items[i].order = i;
        long long at = time(NULL);
        nrSave(&found, user, at);
        mutexLock(&g_nr_lock);
        itemListFree(&g_nr);
        g_nr = found;
        g_nr_user = user;
        g_nr_at = at;
        g_nr_version++;
        mutexUnlock(&g_nr_lock);
        LOG("tidal: new from artists you like: %d releases from %d artists (%d liked), %.1f s", found.count, asked, liked,
            armTicksToNs(armGetSystemTick() - t0) / 1e9);
    } else {
        itemListFree(&found);
    }
    g_nr_running = false;
}

// Looks at what there is for this user, and fetches again in the background when it is old.
static void nrKick(void)
{
    long long user = S.user_id, now = time(NULL);
    if (!user || !tidalSignedIn()) return;
    mutexLock(&g_nr_lock);
    if (g_nr_user != user) {  // another account (or the first look): its saved list
        ItemList l;
        long long at = 0;
        bool had = nrLoad(user, &l, &at);
        itemListFree(&g_nr);
        g_nr = l;
        g_nr_user = user;
        g_nr_at = had ? at : 0;
        g_nr_version++;
    }
    bool due = now - g_nr_at > NR_LIFE || g_nr_at > now;
    if (due && !g_nr_running) {
        if (g_nr_started) threadWaitForExit(&g_nr_thread), threadClose(&g_nr_thread), g_nr_started = false;
        g_nr_stop = false;
        g_nr_running = true;
        if (R_SUCCEEDED(threadCreate(&g_nr_thread, nrMain, NULL, NULL, 0x40000, 0x2C, -2))) {
            if (R_SUCCEEDED(threadStart(&g_nr_thread))) g_nr_started = true;
            else threadClose(&g_nr_thread), g_nr_running = false;
        } else g_nr_running = false;
    }
    mutexUnlock(&g_nr_lock);
}

bool tidalNewForYouRow(ItemList *out)
{
    memset(out, 0, sizeof *out);
    mutexLock(&g_nr_lock);
    if (g_nr.count && g_nr_user == S.user_id) {
        addHeader(out, "New from artists you like", NR_ROW_ID);
        for (int i = 0; i < g_nr.count; i++) {
            Item *it = addItem(out);
            if (it) *it = g_nr.items[i], it->order = out->count - 1;
        }
    }
    mutexUnlock(&g_nr_lock);
    return out->count > 1;
}

unsigned tidalNewForYouVersion(void) { return g_nr_version; }

void tidalNewForYouStop(void)
{
    g_nr_stop = true;
    if (g_nr_started) threadWaitForExit(&g_nr_thread), threadClose(&g_nr_thread), g_nr_started = false;
}

// TIDAL keeps play history, but its API only shows it as the "Recently played"
// part of the home screen: most recent first, without times.
bool tidalRecentlyPlayed(ItemList *out)
{
    memset(out, 0, sizeof *out);
    static const char *const sources[] = {
        "https://api.tidal.com/v2/home/feed/static?limit=20&deviceType=PHONE&platform=ANDROID&locale=en_GB&timeOffset=%2B00:00",
        "https://api.tidal.com/v2/home/feed/static?limit=20&deviceType=BROWSER&platform=WEB&locale=en_GB&timeOffset=%2B00:00",
        "pages/home?deviceType=PHONE&locale=en_GB",
    };
    for (int i = 0; i < 3 && !out->count; i++) {
        char err[256] = "";
        json_t *o = api(sources[i], err, sizeof err);
        if (!o) {
            LOG("tidal: home feed %d: %s", i, err);
            continue;
        }
        findRecent(o, out, 0);
        json_decref(o);
    }
    out->total = out->count;
    LOG("tidal: recently played: %d items", out->count);
    for (int i = 0; i < out->count && i < 12; i++)
        LOG("tidal:   %d. %s %s %.60s", i + 1, out->items[i].kind == ITEM_ALBUM ? "album" : out->items[i].kind == ITEM_PLAYLIST ? "playlist" : "track",
            out->items[i].id, out->items[i].title);
    return out->count > 0;
}

void tidalCoverUrl(const char *cover, int size, char *out, int out_size)
{
    if (strncmp(cover, "mx-", 3) == 0) {
        if (!mixImageUrl(cover, size, out, out_size)) out[0] = 0;
        return;
    }
    char path[64];
    snprintf(path, sizeof path, "%s", cover);
    for (char *c = path; *c; c++)
        if (*c == '-') *c = '/';
    snprintf(out, out_size, "https://resources.tidal.com/images/%s/%dx%d.jpg", path, size, size);
}

// ---------------------------------------------------------------- streams

static unsigned char *base64Decode(const char *in, size_t *out_len)
{
    static signed char T[256];
    static bool init;
    if (!init) {
        memset(T, -1, sizeof T);
        const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; i++) T[(unsigned char)a[i]] = (signed char)i;
        T['-'] = 62;
        T['_'] = 63;
        init = true;
    }
    size_t n = strlen(in);
    unsigned char *out = malloc(n * 3 / 4 + 4);
    if (!out) return NULL;
    size_t o = 0;
    unsigned v = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        int d = T[(unsigned char)in[i]];
        if (d < 0) continue;
        v = (v << 6) | (unsigned)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (unsigned char)((v >> bits) & 0xff);
        }
    }
    out[o] = 0;
    *out_len = o;
    return out;
}

static void addUrl(TidalStream *s, const char *url, size_t len)
{
    char **n = realloc(s->urls, sizeof(char *) * (size_t)(s->url_count + 1));
    if (!n) return;
    s->urls = n;
    char *u = malloc(len + 1);
    if (!u) return;
    // Undo XML's &amp;
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        if (strncmp(url + i, "&amp;", 5) == 0 && i + 5 <= len) {
            u[o++] = '&';
            i += 4;
        } else {
            u[o++] = url[i];
        }
    }
    u[o] = 0;
    s->urls[s->url_count++] = u;
}

// Value of attr="..." inside the tag starting at tag (up to '>').
static bool xmlAttr(const char *tag, const char *attr, char *out, size_t size)
{
    const char *end = strchr(tag, '>');
    char pat[48];
    snprintf(pat, sizeof pat, " %s=\"", attr);
    const char *p = strstr(tag, pat);
    if (!p || (end && p > end)) return false;
    p += strlen(pat);
    const char *q = strchr(p, '"');
    if (!q) return false;
    size_t n = (size_t)(q - p);
    if (n >= size) n = size - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return true;
}

static void replaceAll(char *s, size_t size, const char *from, const char *to)
{
    char *p;
    while ((p = strstr(s, from))) {
        size_t fl = strlen(from), tl = strlen(to), rest = strlen(p + fl);
        if (strlen(s) - fl + tl + 1 > size) return;
        memmove(p + tl, p + fl, rest + 1);
        memcpy(p, to, tl);
    }
}

// A DASH manifest with one SegmentTemplate: init segment, then $Number$ segments.
static bool parseDash(const char *mpd, TidalStream *out)
{
    const char *rep = strstr(mpd, "<Representation");
    if (rep) {
        char v[32];
        if (xmlAttr(rep, "codecs", v, sizeof v)) snprintf(out->codec, sizeof out->codec, "%s", v);
        if (xmlAttr(rep, "audioSamplingRate", v, sizeof v)) out->sample_rate = atoi(v);
    }
    const char *st = strstr(mpd, "<SegmentTemplate");
    if (!st) {
        snprintf(out->error, sizeof out->error, "DASH manifest without a SegmentTemplate");
        return false;
    }
    char init[2048], media[2048], start[16] = "1";
    if (!xmlAttr(st, "initialization", init, sizeof init) || !xmlAttr(st, "media", media, sizeof media)) {
        snprintf(out->error, sizeof out->error, "DASH manifest: no segment URLs");
        return false;
    }
    xmlAttr(st, "startNumber", start, sizeof start);
    char tsv[24] = "1";
    xmlAttr(st, "timescale", tsv, sizeof tsv);
    double timescale = atof(tsv) > 0 ? atof(tsv) : 1;
    int count = 0, cap = 0;
    double t = 0;
    const char *tl = strstr(st, "<SegmentTimeline");
    const char *tl_end = tl ? strstr(tl, "</SegmentTimeline>") : NULL;
    for (const char *s = tl; s && tl_end && (s = strstr(s, "<S ")) && s < tl_end; s++) {
        char r[16] = "0", d[24] = "0";
        xmlAttr(s, "r", r, sizeof r);
        xmlAttr(s, "d", d, sizeof d);
        int reps = 1 + atoi(r);
        for (int k = 0; k < reps; k++) {
            if (count == cap) {
                cap = cap ? cap * 2 : 64;
                double *n = realloc(out->seg_start, sizeof(double) * (size_t)cap);
                if (!n) break;
                out->seg_start = n;
            }
            out->seg_start[count++] = t;
            t += atof(d) / timescale;
        }
    }
    if (count <= 0) {
        snprintf(out->error, sizeof out->error, "DASH manifest: no segments");
        return false;
    }
    addUrl(out, init, strlen(init));
    int first = atoi(start);
    for (int i = 0; i < count; i++) {
        char u[2048], num[16];
        snprintf(u, sizeof u, "%s", media);
        snprintf(num, sizeof num, "%d", first + i);
        replaceAll(u, sizeof u, "$Number$", num);
        addUrl(out, u, strlen(u));
    }
    return true;
}

static bool tryQuality(const char *track_id, const char *quality, TidalStream *out)
{
    char p[256];
    snprintf(p, sizeof p, "tracks/%s/playbackinfopostpaywall?audioquality=%s&playbackmode=STREAM&assetpresentation=FULL",
             track_id, quality);
    json_t *o = api(p, out->error, sizeof out->error);
    if (!o) return false;
    snprintf(out->quality, sizeof out->quality, "%s", jstr(o, "audioQuality"));
    out->bit_depth = (int)jint(o, "bitDepth");
    out->sample_rate = (int)jint(o, "sampleRate");
    json_t *tg = json_object_get(o, "trackReplayGain"), *tp = json_object_get(o, "trackPeakAmplitude");
    json_t *ag = json_object_get(o, "albumReplayGain"), *ap = json_object_get(o, "albumPeakAmplitude");
    out->has_track_gain = json_is_number(tg);
    out->track_gain = (float)json_number_value(tg);
    out->track_peak = json_is_number(tp) ? (float)json_number_value(tp) : 1.f;
    out->has_album_gain = json_is_number(ag);
    out->album_gain = (float)json_number_value(ag);
    out->album_peak = json_is_number(ap) ? (float)json_number_value(ap) : 1.f;
    const char *mime = jstr(o, "manifestMimeType");
    size_t len = 0;
    unsigned char *manifest = base64Decode(jstr(o, "manifest"), &len);
    bool ok = false;
    if (!manifest) {
        snprintf(out->error, sizeof out->error, "no manifest");
    } else if (strcmp(mime, "application/vnd.tidal.bts") == 0) {
        json_t *m = json_loads((const char *)manifest, 0, NULL);
        const char *enc = jstr(m, "encryptionType");
        if (*enc && strcmp(enc, "NONE") != 0) {
            snprintf(out->error, sizeof out->error, "this stream is encrypted (%s)", enc);
        } else {
            snprintf(out->codec, sizeof out->codec, "%s", jstr(m, "codecs"));
            json_t *urls = json_object_get(m, "urls");
            for (size_t i = 0; i < json_array_size(urls); i++) {
                const char *u = json_string_value(json_array_get(urls, i));
                if (u && out->url_count == 0) addUrl(out, u, strlen(u));
            }
            ok = out->url_count > 0;
            if (!ok) snprintf(out->error, sizeof out->error, "manifest has no URL");
        }
        json_decref(m);
    } else if (strcmp(mime, "application/dash+xml") == 0) {
        if (strstr((const char *)manifest, "ContentProtection"))
            snprintf(out->error, sizeof out->error, "this stream is DRM protected");
        else
            ok = parseDash((const char *)manifest, out);
    } else {
        snprintf(out->error, sizeof out->error, "unknown manifest type %s", mime);
    }
    LOG("tidal: track %s asked %s got %s %s %d-bit %d Hz, %d URL(s), gain track %.2f dB album %.2f dB%s%s", track_id,
        quality, out->quality, out->codec, out->bit_depth, out->sample_rate, out->url_count, out->track_gain,
        out->album_gain, ok ? "" : ": ", ok ? "" : out->error);
    free(manifest);
    json_decref(o);
    if (!ok) tidalStreamFree(out);
    return ok;
}

bool tidalStreamInfo(const char *track_id, const char *quality, TidalStream *out)
{
    memset(out, 0, sizeof *out);
    static const char *order[] = {"HI_RES_LOSSLESS", "LOSSLESS", "HIGH", "LOW"};
    int start = 0;
    while (start < 3 && strcmp(order[start], quality) != 0) start++;
    for (int i = start; i < 4; i++) {
        char err[256];
        if (tryQuality(track_id, order[i], out)) return true;
        snprintf(err, sizeof err, "%s", out->error);
        memset(out, 0, sizeof *out);
        snprintf(out->error, sizeof out->error, "%s", err);
    }
    return false;
}

// ---------------------------------------------------------------- favourites and playlist edits

void tidalQuietThread(void) { t_quiet = true; }

// method on api.tidal.com/v1/<path> with a form body and an optional extra header.
// Refreshes the token once on 401. True if TIDAL answered 2xx; r is the answer.
static bool apiSend(const char *method, const char *path, const char *form, const char *header, NetResponse *r,
                    char *err, size_t err_size)
{
    char token[2048], url[1024];
    mutexLock(&g_lock);
    if (S.expires_at && time(NULL) > S.expires_at - 60) refreshToken();
    snprintf(token, sizeof token, "%s", S.access);
    snprintf(url, sizeof url, API_URL "%s%scountryCode=%s", path, strchr(path, '?') ? "&" : "?",
             S.country[0] ? S.country : "US");
    mutexUnlock(&g_lock);
    for (int attempt = 0; attempt < 2; attempt++) {
        bool sent = header ? netRequestHeader(method, url, form, token, header, r)
                           : netRequest(method, url, form, token, r);
        LOG("tidal: %s %s [%s] -> %ld %.200s", method, path, form ? form : "", r->status, r->data ? r->data : "");
        if (sent && r->status == 401 && attempt == 0) {
            netResponseFree(r);
            mutexLock(&g_lock);
            bool ok = strcmp(token, S.access) != 0 || refreshToken();
            snprintf(token, sizeof token, "%s", S.access);
            mutexUnlock(&g_lock);
            if (ok) continue;
        }
        if (sent && r->status >= 200 && r->status < 300) return true;
        json_t *e = sent && r->data ? json_loads(r->data, 0, NULL) : NULL;
        const char *msg = e ? jstr(e, "userMessage") : "";
        if (sent) snprintf(err, err_size, "%.180s (HTTP %ld)", *msg ? msg : "TIDAL said no", r->status);
        else snprintf(err, err_size, "network: %.180s", r->error);
        json_decref(e);
        return false;
    }
    return false;
}

// The ids of the user's favourites, by kind: sorted copies for quick lookups.
typedef struct {
    char **ids;
    int count, cap;
} IdSet;
static IdSet g_fav[5];  // ITEM_TRACK, ITEM_ALBUM, ITEM_PLAYLIST, ITEM_ARTIST, ITEM_MIX (saved mixes)
static Mutex g_fav_lock;
static bool g_fav_loaded;

static IdSet *favSet(ItemKind k)
{
    return k == ITEM_TRACK ? &g_fav[0] : k == ITEM_ALBUM ? &g_fav[1] : k == ITEM_PLAYLIST ? &g_fav[2]
         : k == ITEM_ARTIST ? &g_fav[3] : k == ITEM_MIX ? &g_fav[4] : NULL;
}

static int idCmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int idFind(IdSet *s, const char *id, bool *found)
{
    int lo = 0, hi = s->count;
    while (lo < hi) {
        int mid = (lo + hi) / 2, c = strcmp(s->ids[mid], id);
        if (c == 0) {
            *found = true;
            return mid;
        }
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    *found = false;
    return lo;
}

static void idSetPut(IdSet *s, const char *id, bool on)
{
    bool found;
    int i = idFind(s, id, &found);
    if (on && !found) {
        if (s->count == s->cap) {
            int cap = s->cap ? s->cap * 2 : 256;
            char **n = realloc(s->ids, sizeof(char *) * (size_t)cap);
            if (!n) return;
            s->ids = n;
            s->cap = cap;
        }
        memmove(s->ids + i + 1, s->ids + i, sizeof(char *) * (size_t)(s->count - i));
        s->ids[i] = strdup(id);
        s->count++;
    } else if (!on && found) {
        free(s->ids[i]);
        memmove(s->ids + i, s->ids + i + 1, sizeof(char *) * (size_t)(s->count - i - 1));
        s->count--;
    }
}

// The mixes the user has saved (liked): v2 favourites, in pages.
static void favMixesLoad(void)
{
    IdSet fresh = {0};
    char url[512], cursor[256] = "", err[256] = "";
    for (int page = 0; page < 10; page++) {
        snprintf(url, sizeof url, "https://api.tidal.com/v2/favorites/mixes?limit=50&locale=en_GB&deviceType=PHONE%s%s",
                 *cursor ? "&cursor=" : "", cursor);
        json_t *o = api(url, err, sizeof err);
        if (!o) {
            LOG("tidal: favourite mixes: %s", err);
            break;
        }
        json_t *a = json_object_get(o, "items");
        for (size_t i = 0; i < json_array_size(a); i++) {
            json_t *e = json_array_get(a, i), *d = json_object_get(e, "data");
            const char *id = *jstr(e, "id") ? jstr(e, "id") : jstr(d, "id");
            if (*id) idSetPut(&fresh, id, true);
        }
        snprintf(cursor, sizeof cursor, "%s", jstr(o, "cursor"));
        json_decref(o);
        if (!*cursor || !json_array_size(a)) break;
    }
    mutexLock(&g_fav_lock);
    for (int i = 0; i < g_fav[4].count; i++) free(g_fav[4].ids[i]);
    free(g_fav[4].ids);
    g_fav[4] = fresh;
    mutexUnlock(&g_fav_lock);
    LOG("tidal: favourite mixes: %d", fresh.count);
}

void tidalClearFavorites(void)
{
    g_fav_loaded = false;
    for (int k = 0; k < 5; k++) {
        for (int i = 0; i < g_fav[k].count; i++) free(g_fav[k].ids[i]);
        free(g_fav[k].ids);
        g_fav[k] = (IdSet){0};
    }
}

bool tidalFavLoad(void)
{
    static bool inited;
    if (!inited) {
        mutexInit(&g_fav_lock);
        inited = true;
    }
    char p[128], err[256] = "";
    snprintf(p, sizeof p, "users/%lld/favorites/ids", S.user_id);
    json_t *o = api(p, err, sizeof err);
    if (!o) {
        LOG("tidal: favourite ids: %s", err);
        return false;
    }
    static const char *const keys[4] = {"TRACK", "ALBUM", "PLAYLIST", "ARTIST"};
    IdSet fresh[4] = {{0}};
    for (int k = 0; k < 4; k++) {
        json_t *a = json_object_get(o, keys[k]);
        size_t n = json_array_size(a);
        fresh[k].ids = calloc(n ? n : 1, sizeof(char *));
        fresh[k].cap = (int)(n ? n : 1);
        for (size_t i = 0; i < n; i++) {
            json_t *v = json_array_get(a, i);
            char buf[64];
            if (json_is_string(v)) snprintf(buf, sizeof buf, "%s", json_string_value(v));
            else if (json_is_integer(v)) snprintf(buf, sizeof buf, "%lld", (long long)json_integer_value(v));
            else continue;
            fresh[k].ids[fresh[k].count++] = strdup(buf);
        }
        qsort(fresh[k].ids, (size_t)fresh[k].count, sizeof(char *), idCmp);
    }
    json_decref(o);
    mutexLock(&g_fav_lock);
    for (int k = 0; k < 4; k++) {
        for (int i = 0; i < g_fav[k].count; i++) free(g_fav[k].ids[i]);
        free(g_fav[k].ids);
        g_fav[k] = fresh[k];
    }
    g_fav_loaded = true;
    mutexUnlock(&g_fav_lock);
    favMixesLoad();
    LOG("tidal: favourites: %d tracks, %d albums, %d playlists, %d artists", fresh[0].count, fresh[1].count,
        fresh[2].count, fresh[3].count);
    return true;
}

bool tidalIsFav(ItemKind kind, const char *id)
{
    IdSet *s = favSet(kind);
    if (!s || !g_fav_loaded || !id || !*id) return false;
    mutexLock(&g_fav_lock);
    bool found;
    idFind(s, id, &found);
    mutexUnlock(&g_fav_lock);
    return found;
}

void tidalFavMark(ItemKind kind, const char *id, bool on)
{
    IdSet *s = favSet(kind);
    if (!s || !g_fav_loaded) return;
    mutexLock(&g_fav_lock);
    idSetPut(s, id, on);
    mutexUnlock(&g_fav_lock);
}

bool tidalSetFav(ItemKind kind, const char *id, bool on, char *err, int err_size)
{
    const char *what = kind == ITEM_TRACK ? "tracks" : kind == ITEM_ALBUM ? "albums" : kind == ITEM_ARTIST ? "artists" : "playlists";
    const char *field = kind == ITEM_TRACK ? "trackIds" : kind == ITEM_ALBUM ? "albumIds" : kind == ITEM_ARTIST ? "artistIds" : "uuids";
    char p[256], form[160] = "";
    NetResponse r;
    bool ok;
    if (on) {
        snprintf(p, sizeof p, "users/%lld/favorites/%s", S.user_id, what);
        snprintf(form, sizeof form, "%s=", field);
        netUrlEncode(form, sizeof form, id);
        ok = apiSend("POST", p, form, NULL, &r, err, (size_t)err_size);
    } else {
        snprintf(p, sizeof p, "users/%lld/favorites/%s/%s", S.user_id, what, id);
        ok = apiSend("DELETE", p, NULL, NULL, &r, err, (size_t)err_size);
    }
    netResponseFree(&r);
    if (ok) tidalFavMark(kind, id, on);
    return ok;
}

static void readOwnPlaylist(json_t *e, json_t *p, ItemList *out)
{
    if (!json_is_object(p)) return;
    json_t *c = json_object_get(p, "creator");
    if (c && jint(c, "id") && jint(c, "id") != S.user_id) return;
    readPlaylist(e, p, out);
}

bool tidalMyPlaylists(ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "users/%lld/playlists?order=DATE&orderDirection=DESC", S.user_id);
    return listAll(p, NULL, readOwnPlaylist, 1000, 50, out);
}

bool tidalPlaylistAdd(const char *uuid, const char *track_ids, char *err, int err_size)
{
    char p[160], hdr[200];
    snprintf(p, sizeof p, "playlists/%s", uuid);
    for (int attempt = 0; attempt < 2; attempt++) {
        NetResponse r;
        bool ok = apiSend("GET", p, NULL, NULL, &r, err, (size_t)err_size);
        snprintf(hdr, sizeof hdr, "If-None-Match: %s", r.etag);
        netResponseFree(&r);
        if (!ok) return false;
        size_t fs = strlen(track_ids) + 64;
        char *form = malloc(fs);
        if (!form) return false;
        snprintf(form, fs, "trackIds=");
        netUrlEncode(form, fs, track_ids);
        strcat(form, "&onDupes=SKIP");
        char ip[200];
        snprintf(ip, sizeof ip, "playlists/%s/items", uuid);
        ok = apiSend("POST", ip, form, hdr, &r, err, (size_t)err_size);
        long st = r.status;
        netResponseFree(&r);
        free(form);
        if (ok) return true;
        if (st != 412) return false;  // 412: the playlist changed under us; once more
    }
    return false;
}

bool tidalPlaylistCreate(const char *title, char *uuid, int uuid_size, char *err, int err_size)
{
    char p[128], form[600] = "title=";
    snprintf(p, sizeof p, "users/%lld/playlists", S.user_id);
    netUrlEncode(form, sizeof form, title);
    strcat(form, "&description=");
    NetResponse r;
    bool ok = apiSend("POST", p, form, NULL, &r, err, (size_t)err_size);
    uuid[0] = 0;
    if (ok) {
        json_t *o = json_loads(r.data, 0, NULL);
        snprintf(uuid, (size_t)uuid_size, "%s", jstr(o, "uuid"));
        json_decref(o);
        if (!uuid[0]) {
            snprintf(err, (size_t)err_size, "TIDAL gave no playlist id");
            ok = false;
        }
    }
    netResponseFree(&r);
    return ok;
}

// ---------------------------------------------------------------- editing the user's own playlists

// The playlist's ETag, for If-None-Match (TIDAL refuses edits made against an old copy).
static bool playlistEtag(const char *uuid, char *hdr, size_t size, char *err, int err_size)
{
    char p[160];
    snprintf(p, sizeof p, "playlists/%s", uuid);
    NetResponse r;
    bool ok = apiSend("GET", p, NULL, NULL, &r, err, (size_t)err_size);
    snprintf(hdr, size, "If-None-Match: %s", r.etag);
    netResponseFree(&r);
    return ok;
}

// Where the pos-th track (counting tracks only, as tidalPlaylistTracks lists them) sits among
// all the playlist's items (videos too); -1 if it isn't there or isn't track_id.
static int playlistRawIndex(const char *uuid, int pos, const char *track_id, char *err, int err_size)
{
    int tracks = 0;
    for (int off = 0; off < 10000; off += 100) {
        char p[200];
        snprintf(p, sizeof p, "playlists/%s/items?limit=100&offset=%d", uuid, off);
        json_t *o = api(p, err, (size_t)err_size);
        if (!o) return -1;
        json_t *items = json_object_get(o, "items");
        size_t n = json_array_size(items);
        for (size_t i = 0; i < n; i++) {
            json_t *e = json_array_get(items, i);
            if (strcmp(jstr(e, "type"), "track") != 0) continue;
            if (tracks++ != pos) continue;
            char id[32];
            snprintf(id, sizeof id, "%lld", jint(json_object_get(e, "item"), "id"));
            json_decref(o);
            if (track_id && strcmp(id, track_id) != 0) {
                snprintf(err, (size_t)err_size, "the playlist changed; refresh it and try again");
                return -1;
            }
            return off + (int)i;
        }
        json_decref(o);
        if (n < 100) break;
    }
    snprintf(err, (size_t)err_size, "that track isn't in the playlist any more");
    return -1;
}

// One edit with the playlist's ETag; once more if it changed in between (412).
static bool playlistEdit(const char *uuid, const char *method, const char *path, const char *form, char *err,
                         int err_size)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        char hdr[200];
        if (!playlistEtag(uuid, hdr, sizeof hdr, err, err_size)) return false;
        NetResponse r;
        bool ok = apiSend(method, path, form, hdr, &r, err, (size_t)err_size);
        long st = r.status;
        netResponseFree(&r);
        if (ok) return true;
        if (st != 412) return false;
    }
    return false;
}

bool tidalPlaylistRemove(const char *uuid, int pos, const char *track_id, int *raw, char *err, int err_size)
{
    int at = playlistRawIndex(uuid, pos, track_id, err, err_size);
    if (at < 0) return false;
    if (raw) *raw = at;
    char p[200];
    snprintf(p, sizeof p, "playlists/%s/items/%d", uuid, at);
    return playlistEdit(uuid, "DELETE", p, NULL, err, err_size);
}

// Puts a track back at raw place `at` (undoing a remove).
bool tidalPlaylistInsert(const char *uuid, const char *track_id, int at, char *err, int err_size)
{
    char p[200], form[128];
    snprintf(p, sizeof p, "playlists/%s/items", uuid);
    snprintf(form, sizeof form, "trackIds=%s&onDupes=ADD&onArtifactNotFound=SKIP&toIndex=%d", track_id, at);
    return playlistEdit(uuid, "POST", p, form, err, err_size);
}

bool tidalPlaylistMove(const char *uuid, int pos, const char *track_id, int dir, char *err, int err_size)
{
    int at = playlistRawIndex(uuid, pos, track_id, err, err_size);
    if (at < 0) return false;
    int other = playlistRawIndex(uuid, pos + dir, NULL, err, err_size);  // the track it swaps with
    if (other < 0) return false;
    // toIndex is where it ends up (checked on the console: items/0 toIndex=2 of 3 moved it last),
    // so the place of the track it swaps with.
    int to = other;
    char p[200], form[48];
    snprintf(p, sizeof p, "playlists/%s/items/%d", uuid, at);
    snprintf(form, sizeof form, "toIndex=%d", to);
    return playlistEdit(uuid, "POST", p, form, err, err_size);
}

bool tidalPlaylistRename(const char *uuid, const char *title, const char *description, char *err, int err_size)
{
    char p[160], form[1200] = "title=", desc[600] = "";
    snprintf(p, sizeof p, "playlists/%s", uuid);
    if (description) snprintf(desc, sizeof desc, "%s", description);
    else {  // keep the one it has
        json_t *o = api(p, err, (size_t)err_size);
        if (!o) return false;
        snprintf(desc, sizeof desc, "%s", jstr(o, "description"));
        json_decref(o);
    }
    netUrlEncode(form, sizeof form, title);
    strcat(form, "&description=");
    netUrlEncode(form, sizeof form, desc);
    return playlistEdit(uuid, "POST", p, form, err, err_size);
}

bool tidalPlaylistDelete(const char *uuid, char *err, int err_size)
{
    char p[160];
    snprintf(p, sizeof p, "playlists/%s", uuid);
    return playlistEdit(uuid, "DELETE", p, NULL, err, err_size);
}
