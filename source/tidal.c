#define _GNU_SOURCE
#include "tidal.h"

#include <switch.h>
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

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

static struct {
    int client;
    char access[2048];
    char refresh[2048];
    long long expires_at;  // unix seconds
    long long user_id;
    char country[8];
    char user_name[96];
} S;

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
        if (json_dump_file(o, SESSION_FILE, JSON_INDENT(1)) != 0) LOG("tidal: could not save the session");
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

bool tidalInit(void)
{
    mutexInit(&g_lock);
    json_t *o = json_load_file(SESSION_FILE, 0, NULL);
    if (!o) return false;
    snprintf(S.access, sizeof S.access, "%s", jstr(o, "access"));
    snprintf(S.refresh, sizeof S.refresh, "%s", jstr(o, "refresh"));
    S.expires_at = jint(o, "expires_at");
    S.user_id = jint(o, "user_id");
    snprintf(S.country, sizeof S.country, "%s", jstr(o, "country"));
    snprintf(S.user_name, sizeof S.user_name, "%s", jstr(o, "user_name"));
    S.client = jint(o, "pkce") ? CLIENT_PKCE : (int)jint(o, "client");
    json_decref(o);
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
const char *tidalUserName(void) { return S.user_name; }

// A picture value: a full URL, or an image id like a cover's.
static void pictureUrl(const char *v, char *out, int out_size)
{
    if (!v || !*v || *out) return;
    if (strncmp(v, "http", 4) == 0) snprintf(out, out_size, "%s", v);
    else if (strlen(v) >= 32) tidalCoverUrl(v, 210, out, out_size);
}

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
    if (name[0]) {
        mutexLock(&g_lock);
        snprintf(S.user_name, sizeof S.user_name, "%s", name);
        saveSession();
        mutexUnlock(&g_lock);
    }
    return name[0] != 0;
}

void tidalSignOut(void)
{
    memset(&S, 0, sizeof S);
    remove(SESSION_FILE);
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
    if (sent && r.status == 200 && o && takeToken(o)) {
        S.client = CLIENT_DEVICE_LOSSLESS;
        mutexLock(&g_lock);
        bool info = loadSessionInfo();
        mutexUnlock(&g_lock);
        if (info) {
            saveSession();
            LOG("tidal: signed in as user %lld (%s)", S.user_id, S.country);
            result = 1;
        } else {
            snprintf(login->error, sizeof login->error, "Signed in, but the account details didn't load");
            result = -1;
        }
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
    json_t *album = json_object_get(t, "album");
    snprintf(it->album, sizeof it->album, "%s", jstr(album, "title"));
    if (jint(album, "id")) snprintf(it->album_id, sizeof it->album_id, "%lld", jint(album, "id"));
    snprintf(it->subtitle, sizeof it->subtitle, "%s  ·  %s", it->artist, it->album);
    snprintf(it->cover, sizeof it->cover, "%s", jstr(album, "cover"));
    it->duration = (int)jint(t, "duration");
    it->track_no = (int)jint(t, "trackNumber");
    it->disc = (int)jint(t, "volumeNumber");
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
    const char *date = jstr(a, "releaseDate");
    snprintf(it->subtitle, sizeof it->subtitle, "%s%s%.4s  ·  %lld tracks", it->artist, *date ? "  ·  " : "", date,
             jint(a, "numberOfTracks"));
    snprintf(it->cover, sizeof it->cover, "%s", jstr(a, "cover"));
    it->released = (int)(dateNum(date) / 1000000);
    it->duration = (int)jint(a, "duration");
    it->added = dateNum(jstr(e, "created"));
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
    readPage(o, unwrap, read, out);
    json_decref(o);
    if (g_progress && !t_quiet) g_progress(out, g_progress_ctx);
    int want = out->total < max ? out->total : max;
    if (first == 0 || first >= want) return true;
    if (first < page_size) page_size = first;  // server's own page size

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
    snprintf(it->subtitle, sizeof it->subtitle, "Artist");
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

bool tidalArtist(const char *artist_id, ItemList *out)
{
    memset(out, 0, sizeof *out);
    char p[160];
    long long total = 0;
    snprintf(p, sizeof p, "artists/%s/toptracks?limit=10", artist_id);
    appendList(p, readTrack, 10, out, &total);
    if (total > 10) {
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
    snprintf(p, sizeof p, "artists/%s/albums?limit=100", artist_id);
    appendList(p, readAlbum, 100, out, NULL);
    snprintf(p, sizeof p, "artists/%s/albums?filter=EPSANDSINGLES&limit=100", artist_id);
    appendList(p, readAlbum, 100, out, NULL);
    out->total = out->count;
    int bare = 0;
    for (int i = 0; i < out->count; i++) bare += out->items[i].kind != ITEM_MENU && !out->items[i].cover[0];
    if (bare) LOG("tidal: artist %s: %d of %d items have no cover", artist_id, bare, out->count);
    return out->count > 0;
}

bool tidalArtistTopTracks(const char *artist_id, ItemList *out)
{
    char p[128];
    snprintf(p, sizeof p, "artists/%s/toptracks", artist_id);
    return listAll(p, NULL, readTrack, 300, 50, out);
}

bool tidalSearch(const char *query, ItemList *out)
{
    memset(out, 0, sizeof *out);
    char p[600] = "search?types=ARTISTS,ALBUMS,TRACKS,PLAYLISTS&limit=30&query=";
    netUrlEncode(p, sizeof p, query);
    json_t *o = api(p, out->error, sizeof out->error);
    if (!o) return false;
    // Best matches of each kind: a few artists, then albums, tracks, playlists.
    static const struct { const char *key; Reader read; int max; } groups[] = {
        {"artists", readArtist, 4}, {"albums", readAlbum, 8}, {"tracks", readTrack, 30}, {"playlists", readPlaylist, 6}};
    for (int g = 0; g < 4; g++) {
        json_t *items = json_object_get(json_object_get(o, groups[g].key), "items");
        for (size_t i = 0; i < json_array_size(items) && (int)i < groups[g].max; i++) {
            json_t *e = json_array_get(items, i);
            groups[g].read(e, e, out);
        }
    }
    out->total = out->count;
    json_decref(o);
    return true;
}

static void readRecentItem(json_t *e, ItemList *out)
{
    json_t *o = json_object_get(e, "data");
    if (!json_is_object(o)) o = json_object_get(e, "item");
    if (!json_is_object(o)) o = e;
    const char *type = jstr(e, "type");
    if (!*type) type = jstr(o, "type");
    if (*jstr(o, "uuid") && !strcasestr(type, "MIX")) readPlaylist(e, o, out);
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
static IdSet g_fav[3];  // ITEM_TRACK, ITEM_ALBUM, ITEM_PLAYLIST
static Mutex g_fav_lock;
static bool g_fav_loaded;

static IdSet *favSet(ItemKind k) { return k == ITEM_TRACK ? &g_fav[0] : k == ITEM_ALBUM ? &g_fav[1] : k == ITEM_PLAYLIST ? &g_fav[2] : NULL; }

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
    static const char *const keys[3] = {"TRACK", "ALBUM", "PLAYLIST"};
    IdSet fresh[3] = {{0}};
    for (int k = 0; k < 3; k++) {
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
    for (int k = 0; k < 3; k++) {
        for (int i = 0; i < g_fav[k].count; i++) free(g_fav[k].ids[i]);
        free(g_fav[k].ids);
        g_fav[k] = fresh[k];
    }
    g_fav_loaded = true;
    mutexUnlock(&g_fav_lock);
    LOG("tidal: favourites: %d tracks, %d albums, %d playlists", fresh[0].count, fresh[1].count, fresh[2].count);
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
    const char *what = kind == ITEM_TRACK ? "tracks" : kind == ITEM_ALBUM ? "albums" : "playlists";
    const char *field = kind == ITEM_TRACK ? "trackIds" : kind == ITEM_ALBUM ? "albumIds" : "uuids";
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
