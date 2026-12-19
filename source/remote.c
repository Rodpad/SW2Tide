#define _GNU_SOURCE
// See remote.h. Two threads: the server thread accepts and answers quick requests
// (the page, state, queue, commands); requests that go to TIDAL (lists, search, play)
// are handed to the fetch thread so the phone's state polling never waits on them.
#include "remote.h"

#include <switch.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"
#include "outvol.h"
#include "player.h"
#include "qrcodegen.h"
#include "sort.h"

#define CMD_CAP 32
#define JOB_CAP 6
#define CACHE_CAP 10
#define PAGE_MAX 500

static Mutex g_lock;
static Thread g_srv, g_fetch;
static volatile bool g_run, g_enabled = true;
static int g_listen = -1, g_port;
static char g_url[48];

static char *g_page;  // the HTML
static size_t g_page_len;
static RemoteRoute g_route;  // the background plugin's extra endpoints (remoteSetRoute)

static RemoteCmd g_cmds[CMD_CAP];
static int g_cmd_head, g_cmd_count;

static RemoteUi g_ui;
static char g_ui_screen[16] = "browse";
static const char *const *g_vis_names;
static int g_vis_count;

// Requests waiting for the fetch thread (accepted sockets with their request).
typedef struct {
    int fd;
    u32 ip;          // who is asking
    char admin[40];  // their party admin cookie, if any
    char guest[40];  // which guest they are: an id their browser made up
    char name[100];  // and the name they gave
    bool guest_view;  // an admin looking at it as a guest
    char method[8];
    char path[64];
    char query[1024];
} Job;
static Job g_jobs[JOB_CAP];
static int g_job_head, g_job_count;
static CondVar g_job_cv;

// Lists fetched lately, so that play/add after a list was shown don't fetch it again.
typedef struct {
    char key[300];
    ItemList list;
    u64 at;
} Cached;
static Cached g_cache[CACHE_CAP];
static Mutex g_cache_lock;

// ---------------------------------------------------------------- the main loop's side

void remoteSetVisNames(const char *const *names, int count)
{
    g_vis_names = names;
    g_vis_count = count;
}

void remoteSetUi(const RemoteUi *ui)
{
    mutexLock(&g_lock);
    g_ui = *ui;
    snprintf(g_ui_screen, sizeof g_ui_screen, "%s", ui->screen ? ui->screen : "");
    g_ui.screen = g_ui_screen;
    mutexUnlock(&g_lock);
}

bool remoteTake(RemoteCmd *out)
{
    mutexLock(&g_lock);
    bool got = g_cmd_count > 0;
    if (got) {
        *out = g_cmds[g_cmd_head];
        g_cmd_head = (g_cmd_head + 1) % CMD_CAP;
        g_cmd_count--;
    }
    mutexUnlock(&g_lock);
    return got;
}

static bool post(const RemoteCmd *c)
{
    mutexLock(&g_lock);
    bool ok = g_cmd_count < CMD_CAP;
    if (ok) g_cmds[(g_cmd_head + g_cmd_count++) % CMD_CAP] = *c;
    mutexUnlock(&g_lock);
    if (!ok) free(c->items);
    return ok;
}

const char *remoteUrl(void) { return g_url; }

void remoteSetEnabled(bool on) { g_enabled = on; }

// ---------------------------------------------------------------- HTTP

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

static void replyWith(int fd, int code, const char *type, const char *more, const void *body, size_t len)
{
    char head[500];
    const char *msg = code == 200 ? "OK" : code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 400 ? "Bad Request" : "Error";
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "Connection: close\r\n%s\r\n",
                     code, msg, type, len, more);
    sendAll(fd, head, n);
    if (len) sendAll(fd, body, len);
}

static void reply(int fd, int code, const char *type, const void *body, size_t len)
{
    replyWith(fd, code, type, "", body, len);
}

static void replyJson(int fd, json_t *o)
{
    char *s = o ? json_dumps(o, JSON_COMPACT) : NULL;
    if (s) reply(fd, 200, "application/json", s, strlen(s));
    else reply(fd, 500, "application/json", "{\"error\":\"json\"}", 16);
    free(s);
    json_decref(o);
}

static void replyOk(int fd, const char *err)
{
    json_t *o = json_object();
    json_object_set_new(o, "ok", json_boolean(!err));
    if (err) json_object_set_new(o, "error", json_string(err));
    replyJson(fd, o);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool param(const char *query, const char *name, char *out, size_t size)
{
    size_t nl = strlen(name);
    for (const char *p = query; p && *p;) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > nl && p[nl] == '=' && strncmp(p, name, nl) == 0) {
            size_t o = 0;
            for (size_t i = nl + 1; i < len && o + 1 < size; i++) {
                int c = p[i];
                if (c == '+') c = ' ';
                else if (c == '%' && i + 2 < len + 1 && hexval(p[i + 1]) >= 0 && hexval(p[i + 2]) >= 0) {
                    c = hexval(p[i + 1]) * 16 + hexval(p[i + 2]);
                    i += 2;
                }
                out[o++] = (char)c;
            }
            out[o] = 0;
            return true;
        }
        p = amp ? amp + 1 : NULL;
    }
    if (size) out[0] = 0;
    return false;
}

static int paramInt(const char *query, const char *name, int dflt)
{
    char v[24];
    if (!param(query, name, v, sizeof v) || !v[0]) return dflt;
    return atoi(v);
}

// ---------------------------------------------------------------- party mode

#define PARTY_FILE APP_DIR "/party.json"
#define ADMINS 16
#define BLOCKS 32
#define TRIES 5  // wrong passwords from one device before it has to wait a minute
static Mutex g_party_lock;
static struct {
    bool on;
    char salt[33], hash[65];  // of the password; "" when there is none
    char admins[ADMINS][65];  // hashes of the cookies given out
    int next;
    PartyLimit lim[2];        // Add to queue, Play next
    bool no_explicit;         // guests can't queue explicit songs
    struct { long long id; u32 ip; char who[40], name[100]; } blocked[BLOCKS];  // id 0: free
} g_party;
static const PartyLimit LIM_DEFAULT[2] = {{false, 5, 30}, {false, 1, 30}};
static bool limitOk(const PartyLimit *l) { return l->n >= 1 && l->n <= 99 && l->mins >= 1 && l->mins <= PARTY_MINS_MAX; }
static struct { u32 ip; int wrong; u64 until; } g_tries[16];
static int g_tries_next;

static void toHex(const u8 *in, size_t n, char *out)
{
    for (size_t i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", in[i]);
}

// SHA-256 of salt and text; with more rounds, of the last hash with them after it, over and over.
static void hashOf(const char *salt, const char *text, int rounds, char out[65])
{
    u8 h[32] = {0}, buf[32 + 256];
    int n = snprintf((char *)buf + 32, sizeof buf - 32, "%s%s", salt, text);
    if (n > (int)sizeof buf - 33) n = (int)sizeof buf - 33;
    for (int i = 0; i < rounds; i++) {
        memcpy(buf, h, 32);
        sha256CalculateHash(h, buf, 32 + (size_t)n);
    }
    toHex(h, 32, out);
}

static bool sameHash(const char *a, const char *b)
{
    unsigned d = 0;
    if (strlen(a) != 64 || strlen(b) != 64) return false;
    for (int i = 0; i < 64; i++) d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}

static void partyLoad(void)
{
    json_t *o = json_load_file(PARTY_FILE, 0, NULL);
    mutexLock(&g_party_lock);
    memset(&g_party, 0, sizeof g_party);
    memcpy(g_party.lim, LIM_DEFAULT, sizeof g_party.lim);
    if (o) {
        for (int i = 0; i < 2; i++) {
            json_t *v = json_array_get(json_object_get(o, "limits"), (size_t)i);
            PartyLimit l = {json_is_true(json_object_get(v, "on")), (int)json_integer_value(json_object_get(v, "n")),
                            (int)json_integer_value(json_object_get(v, "mins"))};
            if (limitOk(&l)) g_party.lim[i] = l;
        }
        const char *salt = json_string_value(json_object_get(o, "salt")), *hash = json_string_value(json_object_get(o, "hash"));
        g_party.on = json_is_true(json_object_get(o, "on"));
        snprintf(g_party.salt, sizeof g_party.salt, "%s", salt ? salt : "");
        snprintf(g_party.hash, sizeof g_party.hash, "%s", hash ? hash : "");
        json_t *a = json_object_get(o, "admins");
        for (size_t i = 0; i < json_array_size(a) && i < ADMINS; i++) {
            const char *t = json_string_value(json_array_get(a, i));
            snprintf(g_party.admins[i], sizeof g_party.admins[i], "%s", t ? t : "");
        }
        g_party.next = (int)(json_array_size(a) % ADMINS);
        g_party.no_explicit = json_is_true(json_object_get(o, "no_explicit"));
        a = json_object_get(o, "blocked");
        for (size_t i = 0; i < json_array_size(a) && i < BLOCKS; i++) {
            json_t *v = json_array_get(a, i);
            const char *who = json_string_value(json_object_get(v, "who")), *name = json_string_value(json_object_get(v, "name"));
            g_party.blocked[i].id = json_integer_value(json_object_get(v, "id"));
            g_party.blocked[i].ip = (u32)json_integer_value(json_object_get(v, "ip"));
            snprintf(g_party.blocked[i].who, sizeof g_party.blocked[i].who, "%s", who ? who : "");
            snprintf(g_party.blocked[i].name, sizeof g_party.blocked[i].name, "%s", name ? name : "");
        }
    }
    mutexUnlock(&g_party_lock);
    json_decref(o);
}

static bool partySave(void)  // (with g_party_lock held)
{
    json_t *o = json_pack("{s:b, s:s, s:s}", "on", g_party.on, "salt", g_party.salt, "hash", g_party.hash), *a = json_array();
    for (int i = 0; i < ADMINS; i++)
        if (g_party.admins[i][0]) json_array_append_new(a, json_string(g_party.admins[i]));
    json_object_set_new(o, "admins", a);
    a = json_array();
    for (int i = 0; i < 2; i++)
        json_array_append_new(a, json_pack("{s:b, s:i, s:i}", "on", g_party.lim[i].on, "n", g_party.lim[i].n, "mins", g_party.lim[i].mins));
    json_object_set_new(o, "limits", a);
    json_object_set_new(o, "no_explicit", json_boolean(g_party.no_explicit));
    a = json_array();
    for (int i = 0; i < BLOCKS; i++)
        if (g_party.blocked[i].id)
            json_array_append_new(a, json_pack("{s:I, s:I, s:s, s:s}", "id", (json_int_t)g_party.blocked[i].id, "ip",
                                               (json_int_t)g_party.blocked[i].ip, "who", g_party.blocked[i].who, "name", g_party.blocked[i].name));
    json_object_set_new(o, "blocked", a);
    bool ok = json_dump_file(o, PARTY_FILE ".new", JSON_COMPACT) == 0;
    json_decref(o);
    if (!ok) return false;
    remove(PARTY_FILE);
    return rename(PARTY_FILE ".new", PARTY_FILE) == 0;
}

bool remotePartyOn(void) { return g_party.on; }
bool remotePartyHasPassword(void) { return g_party.hash[0] != 0; }

void remotePartySet(bool on)
{
    mutexLock(&g_party_lock);
    g_party.on = on;
    if (!on) {
        memset(g_party.admins, 0, sizeof g_party.admins), g_party.next = 0;
        memset(g_party.blocked, 0, sizeof g_party.blocked);
    }
    if (!partySave()) LOG("remote: couldn't save party mode");
    mutexUnlock(&g_party_lock);
}

bool remotePartySetPassword(const char *pw)
{
    u8 r[16];
    randomGet(r, sizeof r);
    mutexLock(&g_party_lock);
    toHex(r, sizeof r, g_party.salt);
    hashOf(g_party.salt, pw, 5000, g_party.hash);
    memset(g_party.admins, 0, sizeof g_party.admins);
    g_party.next = 0;
    bool ok = partySave();
    mutexUnlock(&g_party_lock);
    return ok;
}

PartyLimit remotePartyLimit(int which) { return g_party.lim[which ? 1 : 0]; }

void remotePartySetLimit(int which, PartyLimit l)
{
    if (!limitOk(&l)) return;
    mutexLock(&g_party_lock);
    g_party.lim[which ? 1 : 0] = l;
    if (!partySave()) LOG("remote: couldn't save the party limits");
    mutexUnlock(&g_party_lock);
    LOG("remote: guests' %s limit %s, %d every %d min", which ? "play next" : "queue", l.on ? "on" : "off", l.n, l.mins);
}

// Cookies go 12 hours after they were last used (Luke): the page asks for its state all the time,
// and each answer to an admin gives theirs another 12. The guest's own are renewed by the page.
static void adminCookie(const char *value, char *head, size_t size)
{
    snprintf(head, size, "Set-Cookie: sw2admin=%s; Path=/; Max-Age=43200; HttpOnly; SameSite=Strict\r\n", value);
}

static bool isAdmin(const Job *j)
{
    if (strlen(j->admin) != 32) return false;
    char h[65];
    hashOf("", j->admin, 1, h);
    bool yes = false;
    mutexLock(&g_party_lock);
    for (int i = 0; i < ADMINS; i++) yes |= sameHash(h, g_party.admins[i]);
    mutexUnlock(&g_party_lock);
    return yes;
}

// What a guest may ask for: anything not named here is refused. No library, no account, no controls.
static bool guestMay(const Job *j)
{
    static const char *open[] = {"/", "/index.html", "/favicon.ico", "/api/state", "/api/queue", "/api/artists",
                                 "/api/party/login", "/api/party/logout", "/api/party/mine", "/api/party/name", "/api/party/remove", "/api/party/boost", "/api/x/info", "/api/qr"};
    for (size_t i = 0; i < sizeof open / sizeof open[0]; i++)
        if (!strcmp(j->path, open[i])) return true;
    // The app taking over from the plugin, on the console itself (bgplugin.c).
    if (!strcmp(j->path, "/api/x/pause")) return j->ip == htonl(INADDR_LOOPBACK);
    if (!strcmp(j->path, "/api/list") || !strcmp(j->path, "/api/add")) {
        static const char *lists[] = {"search", "album", "playlist", "mix", "artist", "top"};
        char src[24];
        param(j->query, "src", src, sizeof src);
        for (size_t i = 0; i < sizeof lists / sizeof lists[0]; i++)
            if (!strcmp(src, lists[i])) return true;
    }
    return false;
}

static void handlePartyLogin(const Job *j)
{
    char pw[128], h[65];
    param(j->query, "pw", pw, sizeof pw);
    u64 now = armTicksToNs(armGetSystemTick()) / 1000000000ull;
    int t = -1;
    for (int i = 0; i < 16; i++)
        if (g_tries[i].ip == j->ip) t = i;
    if (t < 0) {
        t = g_tries_next, g_tries_next = (g_tries_next + 1) % 16;
        g_tries[t].ip = j->ip, g_tries[t].wrong = 0, g_tries[t].until = 0;
    }
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    if (!remotePartyHasPassword()) return replyOk(j->fd, "No party admin password is set on the Switch");
    if (now < g_tries[t].until) return replyOk(j->fd, "Too many tries: wait a minute");
    mutexLock(&g_party_lock);
    hashOf(g_party.salt, pw, 5000, h);
    bool right = sameHash(h, g_party.hash);
    char cookie[33] = "";
    if (right) {
        u8 r[16];
        randomGet(r, sizeof r);
        toHex(r, sizeof r, cookie);
        hashOf("", cookie, 1, g_party.admins[g_party.next]);
        g_party.next = (g_party.next + 1) % ADMINS;
        if (!partySave()) LOG("remote: couldn't save the party admin");
    }
    mutexUnlock(&g_party_lock);
    LOG("remote: party admin %s", right ? "signed in" : "password wrong");
    if (!right) {
        if (++g_tries[t].wrong >= TRIES) g_tries[t].wrong = 0, g_tries[t].until = now + 60;
        return replyOk(j->fd, "Wrong password");
    }
    g_tries[t].wrong = 0;
    char head[160];
    adminCookie(cookie, head, sizeof head);
    replyWith(j->fd, 200, "application/json", head, "{\"ok\":true}", 11);
}

static void handlePartyLogout(const Job *j)
{
    char h[65];
    hashOf("", j->admin, 1, h);
    mutexLock(&g_party_lock);
    bool had = false;
    for (int i = 0; i < ADMINS; i++)
        if (sameHash(h, g_party.admins[i])) g_party.admins[i][0] = 0, had = true;
    if (had) partySave();
    mutexUnlock(&g_party_lock);
    replyWith(j->fd, 200, "application/json", "Set-Cookie: sw2admin=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict\r\n",
              "{\"ok\":true}", 11);
}

// Guests don't see what the account's owner has liked.
static void dropFavs(json_t *o)
{
    const char *k;
    json_t *v;
    size_t i;
    if (json_is_object(o)) {
        json_object_del(o, "fav");
        json_object_foreach(o, k, v) dropFavs(v);
    } else if (json_is_array(o))
        json_array_foreach(o, i, v) dropFavs(v);
}

// ---------------------------------------------------------------- JSON

static const char *kindName(ItemKind k)
{
    switch (k) {
    case ITEM_TRACK: return "track";
    case ITEM_ALBUM: return "album";
    case ITEM_PLAYLIST: return "playlist";
    case ITEM_ARTIST: return "artist";
    case ITEM_MIX: return "mix";
    case ITEM_HEADER: return "header";
    default: return "menu";
    }
}

static int kindByName(const char *s)
{
    if (!strcmp(s, "track")) return ITEM_TRACK;
    if (!strcmp(s, "album")) return ITEM_ALBUM;
    if (!strcmp(s, "playlist")) return ITEM_PLAYLIST;
    if (!strcmp(s, "artist")) return ITEM_ARTIST;
    if (!strcmp(s, "mix")) return ITEM_MIX;
    return -1;
}

static json_t *itemJson(const Item *it)
{
    json_t *o = json_object();
    json_object_set_new(o, "k", json_string(kindName(it->kind)));
    json_object_set_new(o, "id", json_string(it->id));
    json_object_set_new(o, "t", json_string(it->title));
    if (it->subtitle[0]) json_object_set_new(o, "s", json_string(it->subtitle));
    if (it->artist[0]) json_object_set_new(o, "a", json_string(it->artist));
    if (it->album[0]) json_object_set_new(o, "al", json_string(it->album));
    if (it->artist_id[0]) json_object_set_new(o, "aid", json_string(it->artist_id));
    if (it->album_id[0]) json_object_set_new(o, "alid", json_string(it->album_id));
    if (it->kind == ITEM_TRACK) json_object_set_new(o, "o", json_integer(it->order));  // its place in a playlist
    if (it->explicit_lyrics && it->kind == ITEM_TRACK) json_object_set_new(o, "x", json_true());
    if (it->duration) json_object_set_new(o, "d", json_integer(it->duration));
    if (it->released) json_object_set_new(o, "y", json_integer(it->released / 10000));
    if (it->added) json_object_set_new(o, "ad", json_integer(it->added));
    if (!it->available && it->kind == ITEM_TRACK) json_object_set_new(o, "na", json_true());
    if (it->kind == ITEM_TRACK || it->kind == ITEM_ALBUM || it->kind == ITEM_PLAYLIST || it->kind == ITEM_ARTIST)
        if (tidalIsFav(it->kind, it->id)) json_object_set_new(o, "fav", json_true());
    if (it->cover[0]) {
        char url[512];
        tidalCoverUrl(it->cover, it->kind == ITEM_ARTIST ? 320 : 320, url, sizeof url);
        if (url[0]) json_object_set_new(o, "art", json_string(url));
    }
    return o;
}

static const char *stateName(PlayerState s)
{
    switch (s) {
    case PLAYER_LOADING: return "loading";
    case PLAYER_PLAYING: return "playing";
    case PLAYER_PAUSED: return "paused";
    case PLAYER_ERROR: return "error";
    default: return "stopped";
    }
}

// ---------------------------------------------------------------- guests' songs

// Every song a guest queues is followed until it has played: the tag (Item.updated, which tracks
// don't use) goes with it through the queue, the background player and the saved queue.
#define PICKS_FILE APP_DIR "/party-picks.json"
#define PICKS_MAX 300
#define PICK_KEEP (12 * 3600)  // seconds a song stays on the guest's page once it is over (Luke)
#define BOOSTS 8
enum { PICK_WAITING, PICK_PLAYING, PICK_PLAYED, PICK_SKIPPED, PICK_REMOVED };
typedef struct {
    long long id, added, done;  // unix time
    u32 ip;
    char who[40], name[100];
    int next, state, missing;
    long long boosts[BOOSTS];  // when they moved it up to play next: each uses one of their "next"s
    Item item;
} Pick;
static Mutex g_pick_lock;
static Pick *g_picks;
static int g_pick_count;
static unsigned g_pick_names;  // goes up when a guest changes their name
static struct { double pos, dur; long long at; bool running; } g_pick_play;  // the one playing, when last looked at

static void picksSave(void)  // (with g_pick_lock held)
{
    json_t *a = json_array();
    for (int i = 0; i < g_pick_count; i++) {
        const Pick *p = &g_picks[i];
        json_t *o = json_object();
        json_object_set_new(o, "id", json_integer(p->id));
        json_object_set_new(o, "added", json_integer(p->added));
        json_object_set_new(o, "done", json_integer(p->done));
        json_object_set_new(o, "ip", json_integer(p->ip));
        json_object_set_new(o, "who", json_string(p->who));
        json_object_set_new(o, "name", json_string(p->name));
        json_object_set_new(o, "next", json_integer(p->next));
        json_object_set_new(o, "state", json_integer(p->state));
        if (p->boosts[0]) {
            json_t *b = json_array();
            for (int k = 0; k < BOOSTS && p->boosts[k]; k++) json_array_append_new(b, json_integer(p->boosts[k]));
            json_object_set_new(o, "boosts", b);
        }
        json_object_set_new(o, "track", json_string(p->item.id));
        json_object_set_new(o, "title", json_string(p->item.title));
        json_object_set_new(o, "artist", json_string(p->item.artist));
        json_object_set_new(o, "album", json_string(p->item.album));
        json_object_set_new(o, "cover", json_string(p->item.cover));
        json_object_set_new(o, "album_id", json_string(p->item.album_id));
        json_object_set_new(o, "artist_id", json_string(p->item.artist_id));
        json_object_set_new(o, "dur", json_integer(p->item.duration));
        json_array_append_new(a, o);
    }
    if (json_dump_file(a, PICKS_FILE ".new", JSON_COMPACT) == 0) {
        remove(PICKS_FILE);
        rename(PICKS_FILE ".new", PICKS_FILE);
    } else LOG("remote: couldn't save the guests' songs");
    json_decref(a);
}

static void picksLoad(void)
{
    json_t *a = json_load_file(PICKS_FILE, 0, NULL);
    mutexLock(&g_pick_lock);
    free(g_picks);
    g_picks = NULL;
    g_pick_count = 0;
    memset(&g_pick_play, 0, sizeof g_pick_play);
    size_t n = json_array_size(a);
    if (n > PICKS_MAX) n = PICKS_MAX;
    if (n && (g_picks = calloc(n, sizeof *g_picks)))
        for (size_t i = 0; i < n; i++) {
            json_t *o = json_array_get(a, i);
            Pick *p = &g_picks[g_pick_count];
#define NUM(k) json_integer_value(json_object_get(o, k))
#define STR(f, k) do { const char *v = json_string_value(json_object_get(o, k)); snprintf(f, sizeof f, "%s", v ? v : ""); } while (0)
            p->id = NUM("id"), p->added = NUM("added"), p->done = NUM("done"), p->ip = (u32)NUM("ip");
            p->next = NUM("next") != 0, p->state = (int)NUM("state"), p->item.duration = (int)NUM("dur");
            STR(p->who, "who"); STR(p->name, "name"); STR(p->item.id, "track"); STR(p->item.title, "title"); STR(p->item.artist, "artist");
            STR(p->item.album, "album"); STR(p->item.cover, "cover"); STR(p->item.album_id, "album_id"); STR(p->item.artist_id, "artist_id");
#undef NUM
#undef STR
            json_t *b = json_object_get(o, "boosts");
            for (size_t k = 0; k < BOOSTS && k < json_array_size(b); k++) p->boosts[k] = json_integer_value(json_array_get(b, k));
            p->item.kind = ITEM_TRACK, p->item.available = true;
            if (p->id) g_pick_count++;
        }
    mutexUnlock(&g_pick_lock);
    json_decref(a);
}

// The user's queue, as tags, with how many seconds of it come before each. (Read in pieces: Items are big.)
typedef struct { long long id; int before; } QTag;
static QTag *queueTags(int *count)
{
    enum { STEP = 32 };
    int total = playerQueueItems(QUEUE_USER, 0, NULL, 0), n = 0, before = 0;
    *count = 0;
    if (total <= 0) return NULL;
    QTag *t = malloc(sizeof *t * (size_t)total);
    Item *buf = malloc(sizeof *buf * STEP);
    while (t && buf && n < total) {
        int now = playerQueueItems(QUEUE_USER, n, buf, STEP), got = now - n < STEP ? now - n : STEP;
        if (got <= 0) break;
        for (int i = 0; i < got && n < total; i++, n++) {
            t[n].id = buf[i].updated, t[n].before = before;
            before += buf[i].duration;
        }
    }
    free(buf);
    if (t) *count = n;
    return t;
}

// Once a second: moves each song on from waiting to playing to played, and forgets old ones.
static void picksWatch(void)
{
    long long now = time(NULL);
    bool live = false, changed = false;
    mutexLock(&g_pick_lock);
    int keep = 0;
    for (int i = 0; i < g_pick_count; i++) {
        Pick *p = &g_picks[i];
        if (p->state >= PICK_PLAYED && now - p->done >= PICK_KEEP) {
            changed = true;
            continue;
        }
        live |= p->state <= PICK_PLAYING || (p->state == PICK_REMOVED && now - p->done < 600);  // (a removal can be undone)
        if (keep != i) g_picks[keep] = *p;
        keep++;
    }
    g_pick_count = keep;
    if (changed) picksSave();
    mutexUnlock(&g_pick_lock);
    if (!live) return;

    PlayerStatus ps;
    playerStatus(&ps);
    if (!ps.track.id[0]) return;  // nothing loaded (yet): the queue may still be on its way
    int nt;
    QTag *t = queueTags(&nt);
    changed = false;
    mutexLock(&g_pick_lock);
    // Where the one playing had got to by now (looked at before the next one takes its place).
    const double at = g_pick_play.pos + (g_pick_play.running ? (double)(now - g_pick_play.at) : 0), d = g_pick_play.dur;
    for (int i = 0; i < g_pick_count; i++) {
        Pick *p = &g_picks[i];
        int was = p->state;
        bool current = ps.track.updated == p->id, queued = false;
        for (int k = 0; k < nt && !queued; k++) queued = t[k].id == p->id;
        if (current && (was == PICK_WAITING || was == PICK_REMOVED)) p->state = PICK_PLAYING;
        else if (was == PICK_PLAYING && (!current || (ps.ended && ps.state == PLAYER_STOPPED))) {
            // Well short of its end, somebody skipped it (a crossfade ends it a little early).
            p->state = current || d <= 0 || at >= d - 20 || at >= d * 0.9 ? PICK_PLAYED : PICK_SKIPPED;
            p->done = now;
        } else if (queued) {
            p->missing = 0;
            if (was == PICK_REMOVED) p->state = PICK_WAITING;
        } else if (was == PICK_WAITING && now - p->added > 10 && ++p->missing >= 3) {
            p->state = PICK_REMOVED;
            p->done = now;
        }
        if (p->state == PICK_PLAYING) {
            g_pick_play.pos = ps.position, g_pick_play.at = now, g_pick_play.running = ps.state == PLAYER_PLAYING;
            g_pick_play.dur = ps.duration > 0 ? ps.duration : p->item.duration;
        }
        changed |= p->state != was;
    }
    if (changed) picksSave();
    mutexUnlock(&g_pick_lock);
    free(t);
}

static bool pickIsFrom(const Pick *p, const Job *j) { return j->guest[0] ? !strcmp(p->who, j->guest) : p->ip == j->ip; }

// What this guest has left of a limit (-1: no limit), and the seconds until they get the next one
// back. Counted by browser and by address, so a private tab doesn't start again. (g_pick_lock held)
static void limitState(const Job *j, int which, int *left, int *wait)
{
    PartyLimit l = remotePartyLimit(which);
    *left = -1, *wait = 0;
    if (!l.on) return;
    long long now = time(NULL), win = l.mins * 60LL, t[PICKS_MAX];
    int used = 0;
    for (int i = 0; i < g_pick_count && used < PICKS_MAX; i++) {
        const Pick *p = &g_picks[i];
        if (!pickIsFrom(p, j) && p->ip != j->ip) continue;
        // when it was queued, and (as a "next") each time it was boosted
        for (int b = -1; b < (which ? BOOSTS : 0) && used < PICKS_MAX; b++) {
            long long at = b >= 0 ? p->boosts[b] : p->next == which ? p->added : 0;
            if (!at || now - at >= win) continue;
            int k = used++;
            for (; k > 0 && t[k - 1] > at; k--) t[k] = t[k - 1];
            t[k] = at;  // oldest first
        }
    }
    *left = used < l.n ? l.n - used : 0;
    if (!used) return;
    long long w = t[used >= l.n ? used - l.n : 0] + win - now;
    *wait = (int)(w < 1 ? 1 : w > win ? win : w);
}

// {add: {on, n, mins}, next: {...}}, for a guest with what they have left.
static json_t *limitsJson(const Job *j, bool guest)
{
    json_t *o = json_object();
    for (int i = 0; i < 2; i++) {
        PartyLimit l = remotePartyLimit(i);
        json_t *v = json_pack("{s:b, s:i, s:i}", "on", l.on, "n", l.n, "mins", l.mins);
        if (guest) {
            int left, wait;
            mutexLock(&g_pick_lock);
            limitState(j, i, &left, &wait);
            mutexUnlock(&g_pick_lock);
            json_object_set_new(v, "left", json_integer(left));
            json_object_set_new(v, "wait", json_integer(wait));
        }
        json_object_set_new(o, i ? "next" : "add", v);
    }
    return o;
}

// Takes one of the guest's songs and tags the item; 0 when they are out, -1 when the list is full.
static int pickAdd(const Job *j, int which, Item *it)
{
    static int serial;
    int left, wait;
    mutexLock(&g_pick_lock);
    limitState(j, which, &left, &wait);
    Pick *m = left && g_pick_count < PICKS_MAX ? realloc(g_picks, sizeof *m * (size_t)(g_pick_count + 1)) : NULL;
    if (m) {
        g_picks = m;
        Pick *p = &g_picks[g_pick_count++];
        memset(p, 0, sizeof *p);
        p->added = time(NULL);
        p->id = p->added * 1000 + serial++ % 1000;
        p->ip = j->ip;
        p->next = which;
        snprintf(p->who, sizeof p->who, "%s", j->guest);
        snprintf(p->name, sizeof p->name, "%s", j->name);
        it->updated = p->id;
        p->item = *it;
        picksSave();
    }
    mutexUnlock(&g_pick_lock);
    return m ? 1 : left ? -1 : 0;
}

static void pickDrop(long long id)
{
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count; i++)
        if (g_picks[i].id == id) {
            memmove(g_picks + i, g_picks + i + 1, sizeof *g_picks * (size_t)(--g_pick_count - i));
            picksSave();
            break;
        }
    mutexUnlock(&g_pick_lock);
}

bool remoteQueuedBy(const Item *it, char *out, size_t size)
{
    bool found = false;
    if (!it->updated) return false;
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count && !found; i++)
        if ((found = g_picks[i].id == it->updated)) snprintf(out, size, "%s", g_picks[i].name[0] ? g_picks[i].name : "a guest");
    mutexUnlock(&g_pick_lock);
    return found;
}

// A guest gave a name, or changed it: their songs so far get it too.
static void handlePartyName(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    if (!j->guest[0] || !j->name[0]) return replyOk(j->fd, "Enter a name");
    bool changed = false;
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count; i++)
        if (!strcmp(g_picks[i].who, j->guest) && strcmp(g_picks[i].name, j->name)) {
            snprintf(g_picks[i].name, sizeof g_picks[i].name, "%s", j->name);
            changed = true;
        }
    if (changed) picksSave(), g_pick_names++;
    mutexUnlock(&g_pick_lock);
    replyOk(j->fd, NULL);
}

static void dropFavs(json_t *o);

// A guest's Home: their songs, with the place in the queue (pos, 1 is next), seconds until it
// plays (eta; -1 while the song before is on repeat) or since it was over (ago).
static void handleMine(const Job *j)
{
    static const char *names[] = {"waiting", "playing", "played", "skipped", "removed"};
    PlayerStatus ps;
    playerStatus(&ps);
    int nt;
    QTag *t = queueTags(&nt);
    double d = ps.duration > 0 ? ps.duration : ps.track.duration, rest = d > ps.position ? d - ps.position : 0;
    json_t *o = json_object(), *a = json_array();
    long long now = time(NULL);
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count; i++) {
        const Pick *p = &g_picks[i];
        if (!pickIsFrom(p, j)) continue;
        json_t *v = itemJson(&p->item);
        json_object_set_new(v, "pid", json_integer(p->id));
        json_object_set_new(v, "state", json_string(names[p->state >= 0 && p->state <= PICK_REMOVED ? p->state : PICK_REMOVED]));
        for (int k = 0; p->state == PICK_WAITING && k < nt; k++)
            if (t[k].id == p->id) {
                json_object_set_new(v, "pos", json_integer(k + 1));
                json_object_set_new(v, "eta", json_integer(ps.repeat == REPEAT_ONE ? -1 : (int)rest + t[k].before));
                break;
            }
        if (p->state >= PICK_PLAYED) json_object_set_new(v, "ago", json_integer(now > p->done ? now - p->done : 0));
        json_array_append_new(a, v);
    }
    mutexUnlock(&g_pick_lock);
    free(t);
    dropFavs(a);
    json_object_set_new(o, "items", a);
    json_object_set_new(o, "running", json_boolean(ps.state == PLAYER_PLAYING || ps.state == PLAYER_LOADING));
    replyJson(j->fd, o);
}

static long long paramLong(const char *query, const char *name)
{
    char v[32];
    return param(query, name, v, sizeof v) ? strtoll(v, NULL, 10) : 0;
}

// Has an admin blocked this guest? By browser and by address, as the limits go.
static bool isBlocked(const Job *j)
{
    bool yes = false;
    mutexLock(&g_party_lock);
    for (int i = 0; i < BLOCKS; i++)
        if (g_party.blocked[i].id)
            yes |= g_party.blocked[i].ip == j->ip || (j->guest[0] && !strcmp(g_party.blocked[i].who, j->guest));
    mutexUnlock(&g_party_lock);
    return yes;
}

// A guest takes back a song of their own that hasn't played yet. It no longer counts towards their limit.
static void handlePartyRemove(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    long long id = paramLong(j->query, "id");
    bool mine = false;
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count; i++)
        if (g_picks[i].id == id) mine = pickIsFrom(&g_picks[i], j) && g_picks[i].state == PICK_WAITING;
    mutexUnlock(&g_pick_lock);
    if (!id || !mine || !playerQueueRemoveTag(id)) return replyOk(j->fd, "That song isn't waiting in the queue any more");
    pickDrop(id);
    LOG("remote: a guest took their song out of the queue");
    replyOk(j->fd, NULL);
}

// A guest moves a waiting song of their own up to play next, for one of their "next"s (Luke, 19 Dec).
static void handlePartyBoost(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    long long id = paramLong(j->query, "id"), now = time(NULL);
    const char *err = isBlocked(j) ? "The host has stopped you adding songs" : "That song isn't waiting in the queue any more";
    char track[sizeof((Item *)0)->id] = "";
    int left = 0, wait, slot = -1, nt = 0, at = -1;
    QTag *t = isBlocked(j) ? NULL : queueTags(&nt);
    for (int k = 0; k < nt && at < 0; k++)
        if (id && t[k].id == id) at = k;
    free(t);
    // Taken first and given back if the move fails: two taps at once can't both use the last one.
    mutexLock(&g_pick_lock);
    for (int i = 0; at >= 0 && i < g_pick_count; i++) {
        Pick *p = &g_picks[i];
        if (p->id != id || p->state != PICK_WAITING || !pickIsFrom(p, j)) continue;
        limitState(j, 1, &left, &wait);
        for (slot = 0; slot < BOOSTS && p->boosts[slot]; slot++) {}
        err = !at ? "That song is already next" : !left ? "You have no boosts left for now" : left > 0 && slot == BOOSTS ? "That song can't be boosted again" : NULL;
        if (!err) {
            snprintf(track, sizeof track, "%s", p->item.id);
            if (left > 0) p->boosts[slot] = now;
        }
        break;
    }
    mutexUnlock(&g_pick_lock);
    if (!err) {
        bool ok = playerQueueNext(QUEUE_USER, at, track);
        mutexLock(&g_pick_lock);
        for (int i = 0; i < g_pick_count; i++)
            if (g_picks[i].id == id && !ok && left > 0) g_picks[i].boosts[slot] = 0;
        if (ok) picksSave();
        mutexUnlock(&g_pick_lock);
        if (!ok) err = "The queue just changed. Try again";
        else LOG("remote: a guest boosted their song to play next");
    }
    json_t *o = json_object();
    json_object_set_new(o, "ok", json_boolean(!err));
    if (err) json_object_set_new(o, "error", json_string(err));
    json_object_set_new(o, "limits", limitsJson(j, true));
    replyJson(j->fd, o);
}

static bool samePerson(const Pick *a, const Pick *b) { return a->who[0] || b->who[0] ? !strcmp(a->who, b->who) : a->ip == b->ip; }

// Everyone who has queued a song, by their newest one (its id stands for them: the cookies stay here).
static void handlePartyGuests(const Job *j)
{
    json_t *o = json_object(), *a = json_array(), *b = json_array();
    mutexLock(&g_pick_lock);
    for (int i = g_pick_count - 1; i >= 0; i--) {
        const Pick *p = &g_picks[i];
        bool seen = false;
        for (int k = i + 1; k < g_pick_count && !seen; k++) seen = samePerson(p, &g_picks[k]);
        if (seen) continue;
        int songs = 0, waiting = 0;
        for (int k = 0; k <= i; k++)
            if (samePerson(p, &g_picks[k])) songs++, waiting += g_picks[k].state == PICK_WAITING;
        bool blocked = false;
        mutexLock(&g_party_lock);
        for (int k = 0; k < BLOCKS; k++)
            if (g_party.blocked[k].id) blocked |= g_party.blocked[k].ip == p->ip || (p->who[0] && !strcmp(g_party.blocked[k].who, p->who));
        mutexUnlock(&g_party_lock);
        if (!blocked) json_array_append_new(a, json_pack("{s:I, s:s, s:i, s:i}", "p", (json_int_t)p->id, "name", p->name, "songs", songs, "waiting", waiting));
    }
    mutexUnlock(&g_pick_lock);
    mutexLock(&g_party_lock);
    for (int i = 0; i < BLOCKS; i++)
        if (g_party.blocked[i].id) json_array_append_new(b, json_pack("{s:I, s:s}", "id", (json_int_t)g_party.blocked[i].id, "name", g_party.blocked[i].name));
    json_object_set_new(o, "no_explicit", json_boolean(g_party.no_explicit));
    mutexUnlock(&g_party_lock);
    json_object_set_new(o, "guests", a);
    json_object_set_new(o, "blocked", b);
    replyJson(j->fd, o);
}

static void handlePartyBlock(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    if (!remotePartyOn()) return replyOk(j->fd, "Party mode is off");
    long long id = paramLong(j->query, "p");
    Pick who = {0};
    static long long drop[PICKS_MAX];  // (only the server thread comes here)
    int nd = 0;
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count; i++)
        if (g_picks[i].id == id) who = g_picks[i];
    for (int i = 0; who.id && i < g_pick_count; i++)
        if (samePerson(&who, &g_picks[i]) && g_picks[i].state == PICK_WAITING) drop[nd++] = g_picks[i].id;
    mutexUnlock(&g_pick_lock);
    if (!who.id) return replyOk(j->fd, "That guest's songs are gone: open the list again");
    bool ok = false, saved = false;
    mutexLock(&g_party_lock);
    for (int i = 0; i < BLOCKS && !ok; i++)
        if (!g_party.blocked[i].id) {
            g_party.blocked[i].id = who.id, g_party.blocked[i].ip = who.ip;
            snprintf(g_party.blocked[i].who, sizeof g_party.blocked[i].who, "%s", who.who);
            snprintf(g_party.blocked[i].name, sizeof g_party.blocked[i].name, "%s", who.name);
            ok = true;
        }
    if (ok) saved = partySave();
    mutexUnlock(&g_party_lock);
    if (!ok) return replyOk(j->fd, "Too many guests are blocked");
    if (!saved) LOG("remote: couldn't save the blocked guests");
    int gone = 0;
    if (paramInt(j->query, "drop", 0))
        for (int i = 0; i < nd; i++) gone += playerQueueRemoveTag(drop[i]);  // (picksWatch marks them removed)
    LOG("remote: a guest is blocked, %d of their songs taken out", gone);
    replyOk(j->fd, NULL);
}

static void handlePartyUnblock(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    long long id = paramLong(j->query, "id");
    mutexLock(&g_party_lock);
    for (int i = 0; i < BLOCKS; i++)
        if (id && g_party.blocked[i].id == id) memset(&g_party.blocked[i], 0, sizeof g_party.blocked[i]);
    if (!partySave()) LOG("remote: couldn't save the blocked guests");
    mutexUnlock(&g_party_lock);
    replyOk(j->fd, NULL);
}

static void handlePartyExplicit(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    mutexLock(&g_party_lock);
    g_party.no_explicit = paramInt(j->query, "block", 0) != 0;
    if (!partySave()) LOG("remote: couldn't save the explicit setting");
    mutexUnlock(&g_party_lock);
    LOG("remote: explicit songs %s for guests", g_party.no_explicit ? "blocked" : "allowed");
    replyOk(j->fd, NULL);
}

// Added up again only when the queue changes.
int remoteQueueSeconds(void)
{
    enum { STEP = 32 };
    static Mutex lock;
    static Item buf[STEP];
    static unsigned seen;
    static bool have;
    static int secs;
    unsigned h = playerQueueHash();
    mutexLock(&lock);
    if (!have || h != seen) {
        have = true, seen = h, secs = 0;
        for (int sec = 0; sec < 2; sec++)
            for (int off = 0;; off += STEP) {
                int total = playerQueueItems(sec, off, buf, STEP);
                for (int i = 0; i < STEP && off + i < total; i++) secs += buf[i].duration;
                if (off + STEP >= total) break;
            }
    }
    int s = secs;
    mutexUnlock(&lock);
    return s;
}

static void handlePartyLimits(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    PartyLimit l[2];
    for (int i = 0; i < 2; i++) {
        l[i].on = paramInt(j->query, i ? "next_on" : "add_on", 0) != 0;
        l[i].n = paramInt(j->query, i ? "next_n" : "add_n", 0);
        l[i].mins = paramInt(j->query, i ? "next_mins" : "add_mins", 0);
        if (!l[i].on && !limitOk(&l[i])) l[i] = remotePartyLimit(i), l[i].on = false;
        if (!limitOk(&l[i])) return replyOk(j->fd, "Use 1 to 99 songs, and up to 12 hours");
    }
    for (int i = 0; i < 2; i++) remotePartySetLimit(i, l[i]);
    replyOk(j->fd, NULL);
}

static void handleState(const Job *j, bool guest)
{
    int fd = j->fd;
    PlayerStatus ps;
    playerStatus(&ps);
    json_t *o = json_object();
    json_object_set_new(o, "state", json_string(stateName(ps.state)));
    if (ps.track.id[0]) {
        Item t = ps.track;
        t.kind = ITEM_TRACK;
        json_object_set_new(o, "track", itemJson(&t));
        char url[512];
        if (t.cover[0]) {
            tidalCoverUrl(t.cover, 640, url, sizeof url);
            json_object_set_new(o, "art_big", json_string(url));
        }
    }
    json_object_set_new(o, "pos", json_real(ps.position));
    json_object_set_new(o, "dur", json_real(ps.duration));
    json_object_set_new(o, "shuffle", json_boolean(ps.shuffle));
    json_object_set_new(o, "repeat", json_integer(ps.repeat));
    json_object_set_new(o, "quality", json_string(ps.quality));
    json_object_set_new(o, "format", json_string(ps.format));
    json_object_set_new(o, "codec", json_string(ps.codec));
    json_object_set_new(o, "context", json_string(ps.context));
    if (!guest) json_object_set_new(o, "queued", json_integer(ps.queue_count));
    json_object_set_new(o, "qv", json_integer(playerQueueHash() + g_pick_names));  // the queue changed: the page gets it again
    if (ps.state == PLAYER_ERROR) json_object_set_new(o, "error", json_string(ps.error));
    mutexLock(&g_lock);
    json_object_set_new(o, "screen", json_string(g_ui_screen));
    json_object_set_new(o, "vis", json_integer(g_ui.vis_style));
    json_object_set_new(o, "vis_lyrics", json_boolean(g_ui.vis_lyrics));
    json_object_set_new(o, "vis_shuf_min", json_integer(g_ui.vis_shuf_min));
    json_object_set_new(o, "autoqueue", json_boolean(g_ui.autoqueue));
    json_object_set_new(o, "headless", json_boolean(g_ui.headless));
    if (!guest) {
        json_t *eq = json_pack("{s:b, s:i, s:s}", "on", g_ui.eq_on, "preset", g_ui.eq_preset, "out", g_ui.eq_out ? g_ui.eq_out : "");
        json_t *en = json_array();
        for (int i = 0; i < g_ui.eq_count && i < REMOTE_EQ_MAX; i++) json_array_append_new(en, json_string(g_ui.eq_names[i]));
        json_object_set_new(eq, "names", en);
        json_object_set_new(o, "eq", eq);
    }
    mutexUnlock(&g_lock);
    if (!guest) {
        json_object_set_new(o, "sleep", json_integer(ps.sleep_left));  // seconds to go, 0: off
        json_object_set_new(o, "sleep_min", json_integer(ps.sleep_min));
        int vol, vmax;  // only where the console's volume can be set from here (not the TV's)
        if (outvolGet(&vol, &vmax)) json_object_set_new(o, "vol", json_pack("{s:i, s:i}", "v", vol, "max", vmax));
    }
    json_t *names = json_array();
    for (int i = 0; i < g_vis_count; i++) json_array_append_new(names, json_string(g_vis_names[i]));
    json_object_set_new(o, "vis_names", names);
    json_object_set_new(o, "user", json_string(!guest && tidalUserName() ? tidalUserName() : ""));
    json_object_set_new(o, "signed_in", json_boolean(tidalSignedIn()));
    json_object_set_new(o, "user_pic", json_string(!guest && tidalSignedIn() ? tidalUserPicture() : ""));
    json_object_set_new(o, "party", json_boolean(remotePartyOn()));
    json_object_set_new(o, "guest", json_boolean(guest));
    bool admin = remotePartyOn() && isAdmin(j);
    json_object_set_new(o, "admin", json_boolean(admin));  // (guest too: an admin in the guest view)
    json_object_set_new(o, "party_pw", json_boolean(remotePartyHasPassword()));
    if (remotePartyOn()) {
        json_object_set_new(o, "limits", limitsJson(j, guest));
        json_object_set_new(o, "no_explicit", json_boolean(g_party.no_explicit));
        if (guest) json_object_set_new(o, "blocked", json_boolean(isBlocked(j)));
    }
    if (guest) dropFavs(o);
    char more[160] = "";
    if (admin) adminCookie(j->admin, more, sizeof more);  // (isAdmin has checked it)
    char *s = json_dumps(o, JSON_COMPACT);
    if (s) replyWith(fd, 200, "application/json", more, s, strlen(s));
    else reply(fd, 500, "application/json", "{\"error\":\"json\"}", 16);
    free(s);
    json_decref(o);
}

// Did this guest queue it?
static bool ownPick(const Job *j, const Item *it)
{
    bool mine = false;
    if (!it->updated) return false;
    mutexLock(&g_pick_lock);
    for (int i = 0; i < g_pick_count && !mine; i++) mine = g_picks[i].id == it->updated && pickIsFrom(&g_picks[i], j);
    mutexUnlock(&g_pick_lock);
    return mine;
}

// A guest only gets their own songs, not what else is queued or the list playing (Luke, 19 Dec).
static void handleQueue(const Job *j, bool guest)
{
    int fd = j->fd;
    json_t *o = json_object();
    Item *buf = malloc(sizeof(Item) * 200);
    for (int sec = 0; sec < 2 && buf; sec++) {
        int total = playerQueueItems(sec, 0, buf, 200);
        int n = total < 200 ? total : 200;
        json_t *a = json_array();
        for (int i = 0; i < n; i++) {
            if (guest && !ownPick(j, &buf[i])) continue;
            buf[i].kind = ITEM_TRACK;
            json_t *v = itemJson(&buf[i]);
            char by[100];
            if (!guest && remoteQueuedBy(&buf[i], by, sizeof by)) json_object_set_new(v, "by", json_string(by));
            json_array_append_new(a, v);
        }
        json_object_set_new(o, sec == QUEUE_USER ? "user" : "next", a);
        json_object_set_new(o, sec == QUEUE_USER ? "user_total" : "next_total",
                            json_integer(guest ? (int)json_array_size(a) : total));
    }
    free(buf);
    PlayerStatus ps;
    playerStatus(&ps);
    if (ps.track.id[0]) {
        Item t = ps.track;
        t.kind = ITEM_TRACK;
        json_t *v = itemJson(&t);
        char by[100];
        if (!guest && remoteQueuedBy(&t, by, sizeof by)) json_object_set_new(v, "by", json_string(by));
        json_object_set_new(o, "now", v);
    }
    if (!guest) {
        json_object_set_new(o, "context", json_string(ps.context));
        json_object_set_new(o, "after", json_integer(remoteQueueSeconds()));
    }
    if (guest) dropFavs(o);
    replyJson(fd, o);
}

// ---------------------------------------------------------------- lists

// The cache key and a readable name for a list request; false if src is unknown.
static bool listKey(const char *query, char *key, size_t ks, char *name, size_t ns)
{
    char src[24], id[256], q[200], t[8];
    param(query, "src", src, sizeof src);
    param(query, "id", id, sizeof id);
    param(query, "q", q, sizeof q);
    param(query, "t", t, sizeof t);
    static const char *simple[][2] = {{"tracks", "My Tracks"},      {"albums", "My Albums"},
                                      {"artists", "My Artists"},    {"playlists", "My Playlists"},
                                      {"mixes", "My Mixes & Radio"}, {"recent", "Recently played"},
                                      {"home0", "Home"},            {"home1", "Explore"}};
    for (size_t i = 0; i < sizeof simple / sizeof simple[0]; i++)
        if (!strcmp(src, simple[i][0])) {
            snprintf(key, ks, "%s", src);
            snprintf(name, ns, "%s", simple[i][1]);
            return true;
        }
    static const char *withid[] = {"album", "playlist", "mix", "artist", "top", "radio", "page"};
    for (size_t i = 0; i < sizeof withid / sizeof withid[0]; i++)
        if (!strcmp(src, withid[i])) {
            if (!id[0]) return false;
            snprintf(key, ks, "%s|%s", src, id);
            char title[160];
            param(query, "name", title, sizeof title);
            snprintf(name, ns, "%s", title[0] ? title : src);
            return true;
        }
    if (!strcmp(src, "search") && q[0]) {
        snprintf(key, ks, "search|%s|%s", t, q);
        snprintf(name, ns, "Search: %s", q);
        return true;
    }
    return false;
}

static bool fetchList(const char *key, ItemList *out)
{
    memset(out, 0, sizeof *out);
    const char *bar = strchr(key, '|');
    char src[24];
    snprintf(src, sizeof src, "%.*s", bar ? (int)(bar - key) : (int)strlen(key), key);
    const char *id = bar ? bar + 1 : "";
    if (!strcmp(src, "tracks")) return tidalFavoriteTracks(out);
    if (!strcmp(src, "albums")) return tidalFavoriteAlbums(out);
    if (!strcmp(src, "artists")) return tidalFavoriteArtists(out);
    if (!strcmp(src, "playlists")) return tidalPlaylists(out);
    if (!strcmp(src, "mixes")) return tidalMyMixes(out);
    if (!strcmp(src, "recent")) return tidalRecentlyPlayed(out);
    if (!strcmp(src, "home0")) return tidalHome(0, out);
    if (!strcmp(src, "home1")) return tidalHome(1, out);
    if (!strcmp(src, "album")) return tidalAlbumTracks(id, out);
    if (!strcmp(src, "playlist")) return tidalPlaylistTracks(id, out);
    if (!strcmp(src, "mix")) return tidalMixTracks(id, out);
    if (!strcmp(src, "artist")) return tidalArtist(id, out);
    if (!strcmp(src, "top")) return tidalArtistTopTracks(id, out);
    if (!strcmp(src, "radio")) return tidalTrackRadio(id, out);
    if (!strcmp(src, "aradio")) return tidalArtistRadio(id, out);
    if (!strcmp(src, "page")) return tidalPage(id, out);
    if (!strcmp(src, "search")) {  // search|types|query
        const char *q = strchr(id, '|');
        return q && tidalSearch(q + 1, atoi(id), out);
    }
    return false;
}

static int cacheTtl(const char *key)
{
    if (!strncmp(key, "album|", 6) || !strncmp(key, "artist|", 7) || !strncmp(key, "top|", 4) ||
        !strncmp(key, "page|", 5) || !strncmp(key, "search|", 7))
        return 600;
    if (!strncmp(key, "radio|", 6) || !strncmp(key, "mix|", 4) || !strncmp(key, "playlist|", 9)) return 120;
    return 45;  // the user's own lists change as they like things
}

// A copy of the list (the caller frees it). fresh: fetch again, whatever the cache has.
static bool getList(const char *key, ItemList *out, bool fresh)
{
    u64 now = armTicksToNs(armGetSystemTick()) / 1000000000ull;
    memset(out, 0, sizeof *out);
    mutexLock(&g_cache_lock);
    for (int i = 0; i < CACHE_CAP && !fresh; i++) {
        Cached *c = &g_cache[i];
        if (!c->key[0] || strcmp(c->key, key) || now - c->at > (u64)cacheTtl(key)) continue;
        out->items = malloc(sizeof(Item) * (size_t)(c->list.count ? c->list.count : 1));
        if (out->items) memcpy(out->items, c->list.items, sizeof(Item) * (size_t)c->list.count);
        out->count = out->items ? c->list.count : 0;
        out->total = c->list.total;
        c->at = now - (now - c->at) / 2;  // used: keep it a little longer
        mutexUnlock(&g_cache_lock);
        return true;
    }
    mutexUnlock(&g_cache_lock);

    ItemList l;
    bool ok = fetchList(key, &l);
    LOG("remote: list %.40s: %d items%s%s", key, l.count, l.error[0] ? " - " : "", l.error);
    if (!ok && !l.count) {
        *out = l;
        return false;
    }
    out->items = malloc(sizeof(Item) * (size_t)(l.count ? l.count : 1));
    if (out->items) memcpy(out->items, l.items, sizeof(Item) * (size_t)l.count);
    out->count = out->items ? l.count : 0;
    out->total = l.total;

    mutexLock(&g_cache_lock);
    int slot = 0;
    for (int i = 0; i < CACHE_CAP; i++) {
        if (!strcmp(g_cache[i].key, key)) {
            slot = i;
            break;
        }
        if (g_cache[i].at < g_cache[slot].at) slot = i;
    }
    itemListFree(&g_cache[slot].list);
    snprintf(g_cache[slot].key, sizeof g_cache[slot].key, "%s", key);
    g_cache[slot].list = l;
    g_cache[slot].at = now;
    mutexUnlock(&g_cache_lock);
    return true;
}

// sort= a SortKey, rev=1 the other way round (the phone's sort menu); none: as TIDAL gave it.
static void applySort(ItemList *l, const char *query)
{
    int key = paramInt(query, "sort", -1);
    if (key < 0 || key >= SORT_KEYS || !l->count) return;
    sortItems(l->items, l->count, (SortKey)key, paramInt(query, "rev", 0) != 0);
}

static bool hasWord(const char *hay, const char *word, size_t n)
{
    for (; *hay; hay++)
        if (!strncasecmp(hay, word, n)) return true;
    return false;
}

// find= leaves only the rows with it in their title, artist or album, as Find does in the app. Before
// playing or adding too, so item i is the one the phone shows there.
static void applyFind(ItemList *l, const char *query)
{
    char w[100];
    if (!param(query, "find", w, sizeof w) || !w[0]) return;
    size_t wl = strlen(w);
    int n = 0;
    for (int i = 0; i < l->count; i++) {
        const Item *it = &l->items[i];
        if (it->kind == ITEM_HEADER || !(hasWord(it->title, w, wl) || hasWord(it->artist, w, wl) || hasWord(it->album, w, wl))) continue;
        if (n != i) l->items[n] = *it;
        n++;
    }
    l->count = l->total = n;
}

static void handleList(int fd, const char *query, bool guest)
{
    char key[300], name[160];
    if (!listKey(query, key, sizeof key, name, sizeof name)) {
        reply(fd, 400, "application/json", "{\"error\":\"unknown list\"}", 24);
        return;
    }
    ItemList l;
    bool ok = getList(key, &l, paramInt(query, "fresh", 0) != 0);
    applySort(&l, query);
    applyFind(&l, query);
    int off = paramInt(query, "off", 0), n = paramInt(query, "n", 200);
    if (off < 0) off = 0;
    if (n <= 0 || n > PAGE_MAX) n = PAGE_MAX;
    json_t *o = json_object();
    json_t *a = json_array();
    for (int i = off; i < l.count && i < off + n; i++) json_array_append_new(a, itemJson(&l.items[i]));
    json_object_set_new(o, "items", a);
    json_object_set_new(o, "count", json_integer(l.count));
    json_object_set_new(o, "off", json_integer(off));
    // An album's own release year for its page header: its tracks only carry their streaming date
    // (a remaster's year), and an album opened from a track has no year of its own. Kept for the
    // last few albums, since this runs on each first page.
    char src[16], id[40];
    if (off == 0 && param(query, "src", src, sizeof src) && !strcmp(src, "album") && param(query, "id", id, sizeof id)) {
        static struct { char id[40]; int year; } seen[16];
        static int next;
        int year = -1;
        for (int i = 0; i < 16; i++)
            if (!strcmp(seen[i].id, id)) year = seen[i].year;
        if (year < 0) {
            year = tidalAlbumYear(id);
            snprintf(seen[next].id, sizeof seen[next].id, "%s", id);
            seen[next].year = year;
            next = (next + 1) % 16;
        }
        if (year > 0) json_object_set_new(o, "year", json_integer(year));
    }
    json_object_set_new(o, "name", json_string(name));
    if (!ok || l.error[0]) json_object_set_new(o, "error", json_string(l.error[0] ? l.error : "Couldn't load it"));
    free(l.items);
    if (guest) dropFavs(o);
    replyJson(fd, o);
}

// The tracks to play for item i of a list: a track plays with the tracks around it (only its
// own row in a list of rows, only itself when autoqueue is off); others are fetched.
static bool tracksOf(const Item *it, ItemList *out)
{
    char key[300];
    switch (it->kind) {
    case ITEM_ALBUM: snprintf(key, sizeof key, "album|%s", it->id); break;
    case ITEM_PLAYLIST: snprintf(key, sizeof key, "playlist|%s", it->id); break;
    case ITEM_MIX: snprintf(key, sizeof key, "mix|%s", it->id); break;
    case ITEM_ARTIST: snprintf(key, sizeof key, "top|%s", it->id); break;
    default: return false;
    }
    return getList(key, out, false);
}

// Why a guest can't queue this track: it is playing, or in the queue already. NULL: they can.
static const char *queuedAlready(const char *id)
{
    enum { STEP = 32 };
    PlayerStatus ps;
    playerStatus(&ps);
    if (!strcmp(ps.track.id, id) && !(ps.ended && ps.state == PLAYER_STOPPED)) return "That song is playing now";
    int total = playerQueueItems(QUEUE_USER, 0, NULL, 0), n = 0;
    Item *buf = total > 0 ? malloc(sizeof *buf * STEP) : NULL;
    bool found = false;
    while (buf && n < total && !found) {
        int now = playerQueueItems(QUEUE_USER, n, buf, STEP), got = now - n < STEP ? now - n : STEP;
        if (got <= 0) break;
        for (int i = 0; i < got && !found; i++) found = !strcmp(buf[i].id, id);
        n += got;
    }
    free(buf);
    return found ? "That song is already in the queue" : NULL;
}

// The cached copy of a list is out of date (it was changed from here).
static void cacheDrop(const char *key)
{
    mutexLock(&g_cache_lock);
    for (int i = 0; i < CACHE_CAP; i++)
        if (!strcmp(g_cache[i].key, key)) g_cache[i].at = 0, g_cache[i].key[0] = 0;
    mutexUnlock(&g_cache_lock);
}

// The user's own playlists, to add to.
static void handleMyPlaylists(int fd)
{
    ItemList l = {0};
    bool ok = tidalMyPlaylists(&l);
    json_t *o = json_object(), *a = json_array();
    for (int i = 0; i < l.count; i++) json_array_append_new(a, itemJson(&l.items[i]));
    json_object_set_new(o, "items", a);
    if (!ok) json_object_set_new(o, "error", json_string(l.error[0] ? l.error : "Couldn't load your playlists"));
    itemListFree(&l);
    replyJson(fd, o);
}

// The page's address as a QR code (an SVG picture), to show others in the room (Luke, 18 Dec).
static void handleQr(int fd)
{
    static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(10)], tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    static Mutex lock;
    static char svg[24000];
    mutexLock(&lock);
    size_t n = 0;
    if (g_url[0] && qrcodegen_encodeText(g_url, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10, qrcodegen_Mask_AUTO, true)) {
        int size = qrcodegen_getSize(qr), q = 4;
        n = (size_t)snprintf(svg, sizeof svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 %d %d\" shape-rendering=\"crispEdges\">"
                             "<rect width=\"100%%\" height=\"100%%\" fill=\"#fff\"/><path fill=\"#000\" d=\"", size + 2 * q, size + 2 * q);
        for (int y = 0; y < size; y++)
            for (int x = 0; x < size; x++) {
                if (!qrcodegen_getModule(qr, x, y)) continue;
                int run = 1;
                while (x + run < size && qrcodegen_getModule(qr, x + run, y)) run++;
                if (n + 40 < sizeof svg) n += (size_t)snprintf(svg + n, sizeof svg - n, "M%d %dh%dv1h-%dz", x + q, y + q, run, run);
                x += run - 1;
            }
        if (n + 16 < sizeof svg) n += (size_t)snprintf(svg + n, sizeof svg - n, "\"/></svg>");
        else n = 0;
    }
    if (n) replyWith(fd, 200, "image/svg+xml", "Cache-Control: no-store\r\n", svg, n);
    else replyWith(fd, 404, "text/plain", "", "no address", 10);
    mutexUnlock(&lock);
}

// Adds a track (or the tracks of an album, playlist or mix) to one of the user's playlists,
// or to a new one: k=, id=, and pl= (its uuid) or name= (a new playlist).
static void handlePlAdd(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    char k[16], id[64], pl[64], name[160], err[256] = "";
    param(j->query, "k", k, sizeof k);
    param(j->query, "id", id, sizeof id);
    param(j->query, "pl", pl, sizeof pl);
    param(j->query, "name", name, sizeof name);
    int kind = kindByName(k);
    if (!id[0] || (!pl[0] && !name[0]) || kind < 0 || kind == ITEM_ARTIST) return replyOk(j->fd, "Can't add that to a playlist");
    char *ids = NULL;
    int count = 1;
    if (kind == ITEM_TRACK) ids = strdup(id);
    else {
        ItemList t = {0};
        Item it = {0};
        it.kind = (ItemKind)kind;
        snprintf(it.id, sizeof it.id, "%s", id);
        tracksOf(&it, &t);
        ids = calloc((size_t)t.count * 24 + 1, 1);
        char *o = ids;
        count = 0;
        for (int i = 0; ids && i < t.count; i++)
            if (t.items[i].kind == ITEM_TRACK) o += sprintf(o, "%s%.20s", count++ ? "," : "", t.items[i].id);
        free(t.items);
    }
    if (!ids || !ids[0]) {
        free(ids);
        return replyOk(j->fd, "Couldn't load its tracks");
    }
    bool ok = true;
    if (!pl[0]) ok = tidalPlaylistCreate(name, pl, sizeof pl, err, sizeof err);
    if (ok) ok = tidalPlaylistAdd(pl, ids, err, sizeof err);
    free(ids);
    LOG("remote: add to playlist: %d track%s %s %s", count, count == 1 ? "" : "s", ok ? "ok" : "failed:", ok ? "" : err);
    if (ok) {
        char key[100];
        snprintf(key, sizeof key, "playlist|%s", pl);
        cacheDrop(key);
        cacheDrop("playlists");
    }
    json_t *o = json_object();
    json_object_set_new(o, "ok", json_boolean(ok));
    json_object_set_new(o, "count", json_integer(count));
    if (!ok) json_object_set_new(o, "error", json_string(err[0] ? err : "Couldn't add it"));
    replyJson(j->fd, o);
}

// Changes one of the user's own playlists (tidal.c checks the track is still where the page saw it;
// TIDAL refuses anyone else's).
static void handlePlEdit(const Job *j)
{
    if (strcmp(j->method, "POST")) return replyOk(j->fd, "Use POST");
    char op[16], pl[64], id[32], name[192], err[256] = "", key[100];
    param(j->query, "op", op, sizeof op);
    param(j->query, "pl", pl, sizeof pl);
    param(j->query, "id", id, sizeof id);
    param(j->query, "name", name, sizeof name);
    int pos = paramInt(j->query, "pos", -1), to = paramInt(j->query, "to", -1), at = paramInt(j->query, "at", -1);
    bool ok = false, track = id[0] && strspn(id, "0123456789") == strlen(id);
    if (!pl[0] || strspn(pl, "0123456789abcdefABCDEF-") != strlen(pl)) return replyOk(j->fd, "no playlist");
    if (!strcmp(op, "remove") && track && pos >= 0) ok = tidalPlaylistRemove(pl, pos, id, &at, err, sizeof err);
    else if (!strcmp(op, "insert") && track && at >= 0) ok = tidalPlaylistInsert(pl, id, at, err, sizeof err);
    else if (!strcmp(op, "move") && track && pos >= 0 && to >= 0 && to != pos) ok = tidalPlaylistMove(pl, pos, id, to - pos, err, sizeof err);
    else if (!strcmp(op, "rename") && name[0]) ok = tidalPlaylistRename(pl, name, NULL, err, sizeof err);
    else return replyOk(j->fd, "unknown change");
    snprintf(key, sizeof key, "playlist|%s", pl);
    cacheDrop(key);
    cacheDrop("playlists");
    LOG("remote: playlist %s %s %s", op, ok ? "ok" : "failed:", ok ? "" : err);
    json_t *o = json_object();
    json_object_set_new(o, "ok", json_boolean(ok));
    if (ok && !strcmp(op, "remove")) json_object_set_new(o, "at", json_integer(at));
    if (!ok) json_object_set_new(o, "error", json_string(err[0] ? err : "Couldn't change it"));
    replyJson(j->fd, o);
}

static void handlePlay(const Job *j, bool add, bool guest)
{
    int fd = j->fd;
    const char *query = j->query;
    char key[300], name[160];
    if (!listKey(query, key, sizeof key, name, sizeof name)) {
        replyOk(fd, "unknown list");
        return;
    }
    ItemList l;
    getList(key, &l, false);
    applySort(&l, query);  // the same order the phone shows, so item i is the one tapped
    applyFind(&l, query);
    int i = paramInt(query, "i", -1);
    if (i >= l.count) {
        free(l.items);
        replyOk(fd, "That list changed: try again");
        return;
    }
    if (guest && (!add || i < 0 || l.items[i].kind != ITEM_TRACK)) {
        free(l.items);
        replyOk(fd, "Party mode: add one song at a time");
        return;
    }
    if (guest && !l.items[i].available) {
        free(l.items);
        replyOk(fd, "This track isn't available to stream");
        return;
    }
    if (guest && isBlocked(j)) {
        free(l.items);
        replyOk(fd, "The host has stopped you adding songs");
        return;
    }
    if (guest && g_party.no_explicit && l.items[i].explicit_lyrics) {
        free(l.items);
        replyOk(fd, "The host has turned explicit songs off");
        return;
    }
    RemoteCmd c = {0};
    c.op = add ? RC_ADD : RC_PLAY_LIST;
    c.a = add ? paramInt(query, "next", 0) != 0 : paramInt(query, "shuffle", -1);  // play: 1 shuffle, 0 in order, -1 as it is
    c.b = -1;
    snprintf(c.s, sizeof c.s, "%s", name);
    if (i >= 0 && l.items[i].kind != ITEM_TRACK) {
        // An album, playlist, mix or artist: its tracks, from the top.
        snprintf(c.s, sizeof c.s, "%s", l.items[i].title);
        ItemList t;
        if (!tracksOf(&l.items[i], &t) || !t.count) {
            free(l.items);
            free(t.items);
            replyOk(fd, "Couldn't load its tracks");
            return;
        }
        free(l.items);
        c.items = t.items;
        c.count = t.count;
    } else if (i >= 0) {
        mutexLock(&g_lock);
        bool autoq = g_ui.autoqueue;
        mutexUnlock(&g_lock);
        int first = i, last = i;
        if (!add && autoq) {
            while (first > 0 && l.items[first - 1].kind == ITEM_TRACK) first--;
            while (last + 1 < l.count && l.items[last + 1].kind == ITEM_TRACK) last++;
        }
        c.count = last - first + 1;
        c.items = malloc(sizeof(Item) * (size_t)c.count);
        if (c.items) memcpy(c.items, l.items + first, sizeof(Item) * (size_t)c.count);
        c.b = i - first;
        free(l.items);
    } else {
        c.items = l.items;
        c.count = l.count;
    }
    if (!c.items || !c.count) {
        free(c.items);
        replyOk(fd, "Nothing to play");
        return;
    }
    for (int k = 0; k < c.count; k++)
        if (c.items[k].kind == ITEM_TRACK) c.items[k].updated = 0;  // (a guest's tag from an earlier play)
    if (guest) {
        // Not a song that is playing or already waiting in the queue (Luke, 18 Dec).
        const char *dup = queuedAlready(c.items[0].id);
        if (dup) {
            free(c.items);
            json_t *o = json_object();
            json_object_set_new(o, "ok", json_false());
            json_object_set_new(o, "error", json_string(dup));
            json_object_set_new(o, "limits", limitsJson(j, true));
            replyJson(fd, o);
            return;
        }
        int got = pickAdd(j, c.a, &c.items[0]);
        long long id = c.items[0].updated;
        bool ok = got > 0 && post(&c);
        if (got > 0 && !ok) pickDrop(id);
        if (got <= 0) free(c.items);
        json_t *o = json_object();
        json_object_set_new(o, "ok", json_boolean(ok));
        if (!ok) json_object_set_new(o, "error", json_string(got > 0 ? "Busy, try again" : got < 0 ? "The party queue is full" : "You can't add another song yet"));
        if (!got) json_object_set_new(o, "out", json_true());
        json_object_set_new(o, "limits", limitsJson(j, true));
        replyJson(fd, o);
        return;
    }
    replyOk(fd, post(&c) ? NULL : "Busy, try again");
}

static void handleRadio(int fd, const char *query)
{
    char id[64], title[160];
    bool artist = param(query, "artist", id, sizeof id) && id[0];
    if (!artist) param(query, "track", id, sizeof id);
    param(query, "name", title, sizeof title);
    if (!id[0]) {
        replyOk(fd, "no track");
        return;
    }
    char key[100];
    snprintf(key, sizeof key, "%s|%s", artist ? "aradio" : "radio", id);
    ItemList l;
    if (!getList(key, &l, true) || !l.count) {
        free(l.items);
        replyOk(fd, artist ? "No radio for this artist" : "No radio for this track");
        return;
    }
    RemoteCmd c = {.op = RC_PLAY_LIST, .a = -1, .b = 0, .items = l.items, .count = l.count};
    snprintf(c.s, sizeof c.s, "%s radio", title[0] ? title : "Track");
    replyOk(fd, post(&c) ? NULL : "Busy, try again");
}

// ---------------------------------------------------------------- commands

static void handleCmd(int fd, const char *query)
{
    char op[24];
    param(query, "op", op, sizeof op);
    RemoteCmd c = {0};
    c.a = paramInt(query, "a", -1);
    c.b = paramInt(query, "i", 0);
    c.c = paramInt(query, "dir", 0);
    static const struct { const char *name; RemoteOp op; } ops[] = {
        {"toggle", RC_TOGGLE},      {"next", RC_NEXT},       {"prev", RC_PREV},         {"seek", RC_SEEK},
        {"shuffle", RC_SHUFFLE},    {"repeat", RC_REPEAT},   {"like", RC_LIKE},         {"likeitem", RC_LIKE_ITEM},
        {"view", RC_VIEW},          {"vis", RC_VIS_STYLE},   {"vislyrics", RC_VIS_LYRICS}, {"visshufmin", RC_VIS_SHUF_MIN}, {"qjump", RC_Q_JUMP},
        {"qremove", RC_Q_REMOVE},   {"qmove", RC_Q_MOVE},    {"qnext", RC_Q_NEXT},      {"qclear", RC_Q_CLEAR},
        {"eq", RC_EQ},
    };
    // These need nothing from the main loop: done here.
    if (!strcmp(op, "qundo")) return replyOk(fd, playerQueueUndo() ? NULL : "Can't undo: the track has changed");
    if (!strcmp(op, "volume")) return replyOk(fd, c.a >= 0 && outvolSet(c.a) ? NULL : "The volume can't be changed from here");
    if (!strcmp(op, "sleep")) {
        if (c.a < 0 || c.a > 720) return replyOk(fd, "Use up to 12 hours");
        int secs = c.a * 60;
        FILE *dev = DEV_BUILD ? fopen(APP_DIR "/dev-sleep-secs", "r") : NULL;  // development: a short timer, in seconds
        if (dev) {
            if (c.a && fscanf(dev, "%d", &secs) != 1) secs = c.a * 60;
            fclose(dev);
        }
        playerSetSleep(secs);
        return replyOk(fd, NULL);
    }
    int found = -1;
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
        if (!strcmp(op, ops[i].name)) found = (int)i;
    if (found < 0) {
        replyOk(fd, "unknown command");
        return;
    }
    c.op = ops[found].op;
    char v[200];
    switch (c.op) {
    case RC_SEEK:
        param(query, "t", v, sizeof v);
        c.t = atof(v);
        break;
    case RC_VIEW:
        param(query, "v", v, sizeof v);
        c.a = !strcmp(v, "player") ? RV_PLAYER : !strcmp(v, "lyrics") ? RV_LYRICS : !strcmp(v, "vis") ? RV_VIS : RV_CLOSE;
        break;
    case RC_Q_JUMP:
    case RC_Q_REMOVE:
    case RC_Q_MOVE:
    case RC_Q_NEXT:
        c.a = paramInt(query, "s", 0) ? QUEUE_CONTEXT : QUEUE_USER;
        param(query, "id", c.item.id, sizeof c.item.id);
        break;
    case RC_EQ:
        c.a = paramInt(query, "p", -1);
        c.b = paramInt(query, "on", 1) != 0;
        if (c.a >= REMOTE_EQ_MAX) return replyOk(fd, "unknown preset");
        break;
    case RC_LIKE_ITEM: {
        param(query, "k", v, sizeof v);
        int k = kindByName(v);
        if (k < 0 || k == ITEM_MIX) {
            replyOk(fd, "can't like that");
            return;
        }
        c.item.kind = (ItemKind)k;
        c.item.available = true;
        param(query, "id", c.item.id, sizeof c.item.id);
        param(query, "name", c.item.title, sizeof c.item.title);
        break;
    }
    default: break;
    }
    replyOk(fd, post(&c) ? NULL : "Busy, try again");
}

// ---------------------------------------------------------------- server

static bool slowPath(const char *path)
{
    return !strcmp(path, "/api/list") || !strcmp(path, "/api/play") || !strcmp(path, "/api/add") ||
           !strcmp(path, "/api/radio") || !strcmp(path, "/api/artists") || !strcmp(path, "/api/myplaylists") ||
           !strcmp(path, "/api/pladd") || !strcmp(path, "/api/pledit") || (g_route && !strncmp(path, "/api/x/", 7));
}

// Every artist of a track or album, for "Go to artist": k=track|album&id=
static void handleArtists(int fd, const char *query)
{
    char k[16], id[24];
    param(query, "k", k, sizeof k);
    param(query, "id", id, sizeof id);
    ArtistRef a[ARTISTS_MAX];
    int n = tidalArtistsOf(!strcmp(k, "album") ? ITEM_ALBUM : ITEM_TRACK, id, a);
    json_t *o = json_object(), *l = json_array();
    for (int i = 0; i < n; i++) {
        json_t *e = json_pack("{s:s, s:s}", "id", a[i].id, "t", a[i].name);
        char url[512] = "";
        if (a[i].cover[0]) tidalCoverUrl(a[i].cover, 320, url, sizeof url);
        if (url[0]) json_object_set_new(e, "art", json_string(url));
        json_array_append_new(l, e);
    }
    json_object_set_new(o, "artists", l);
    replyJson(fd, o);
}

static void serve(const Job *j)
{
    int fd = j->fd;
    const char *method = j->method, *path = j->path, *query = j->query;
    bool guest = remotePartyOn() && (j->guest_view || !isAdmin(j));
    if (guest && !guestMay(j)) {
        static const char no[] = "{\"ok\":false,\"error\":\"Party mode: only the party admin can do that\"}";
        reply(fd, 403, "application/json", no, sizeof no - 1);
        return;
    }
    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        // development: a page pushed to the SD card wins, read fresh each time, so page
        // changes show without restarting the app or the plugin (delete it for releases)
        FILE *df = DEV_BUILD ? fopen("sdmc:/switch/sw2tide/remote-dev.html", "rb") : NULL;
        if (df) {
            char *dp = NULL;
            long dn = 0;
            if (!fseek(df, 0, SEEK_END) && (dn = ftell(df)) > 0 && dn < (4 << 20) && !fseek(df, 0, SEEK_SET) &&
                (dp = malloc((size_t)dn)) && fread(dp, 1, (size_t)dn, df) != (size_t)dn)
                free(dp), dp = NULL;
            fclose(df);
            if (dp) {
                reply(fd, 200, "text/html; charset=utf-8", dp, (size_t)dn);
                free(dp);
                return;
            }
        }
        if (g_page) reply(fd, 200, "text/html; charset=utf-8", g_page, g_page_len);
        else reply(fd, 500, "text/plain", "remote.html missing from romfs\n", 31);
    } else if (!strcmp(path, "/api/state")) {
        handleState(j, guest);
    } else if (!strcmp(path, "/api/queue")) {
        handleQueue(j, guest);
    } else if (!strcmp(path, "/api/cmd")) {
        handleCmd(fd, query);
    } else if (!strcmp(path, "/api/list")) {
        handleList(fd, query, guest);
    } else if (!strcmp(path, "/api/play")) {
        handlePlay(j, false, guest);
    } else if (!strcmp(path, "/api/add")) {
        handlePlay(j, true, guest);
    } else if (!strcmp(path, "/api/radio")) {
        handleRadio(fd, query);
    } else if (!strcmp(path, "/api/party/login")) {
        handlePartyLogin(j);
    } else if (!strcmp(path, "/api/party/logout")) {
        handlePartyLogout(j);
    } else if (!strcmp(path, "/api/party/mine")) {
        handleMine(j);
    } else if (!strcmp(path, "/api/party/name")) {
        handlePartyName(j);
    } else if (!strcmp(path, "/api/party/limits")) {
        handlePartyLimits(j);
    } else if (!strcmp(path, "/api/artists")) {
        handleArtists(fd, query);
    } else if (!strcmp(path, "/api/myplaylists")) {
        handleMyPlaylists(fd);
    } else if (!strcmp(path, "/api/qr")) {
        handleQr(fd);
    } else if (!strcmp(path, "/api/party/remove")) {
        handlePartyRemove(j);
    } else if (!strcmp(path, "/api/party/boost")) {
        handlePartyBoost(j);
    } else if (!strcmp(path, "/api/party/guests")) {
        handlePartyGuests(j);
    } else if (!strcmp(path, "/api/party/block")) {
        handlePartyBlock(j);
    } else if (!strcmp(path, "/api/party/unblock")) {
        handlePartyUnblock(j);
    } else if (!strcmp(path, "/api/party/explicit")) {
        handlePartyExplicit(j);
    } else if (!strcmp(path, "/api/pledit")) {
        handlePlEdit(j);
    } else if (!strcmp(path, "/api/pladd")) {
        handlePlAdd(j);
    } else if (g_route && !strncmp(path, "/api/x/", 7)) {
        json_t *o = g_route(method, path, query);
        if (o) replyJson(fd, o);
        else reply(fd, 404, "text/plain", "not found\n", 10);
    } else if (!strcmp(path, "/favicon.ico")) {
        reply(fd, 404, "text/plain", "", 0);
    } else {
        reply(fd, 404, "text/plain", "not found\n", 10);
    }
}

static void closeClient(int fd)
{
    shutdown(fd, SHUT_RDWR);
    close(fd);
}

// A guest's name as we keep it: whole UTF-8 characters (TIDAL's names are, a cookie need not be),
// nothing invisible or that turns text around, no more than 24 of them.
static void cleanName(char *s)
{
    const u8 *p = (const u8 *)s;
    char *o = s;
    int chars = 0;
    while (*p && chars < 24) {
        int n = *p < 0x80 ? 1 : *p >= 0xC2 && *p < 0xE0 ? 2 : *p >= 0xE0 && *p < 0xF0 ? 3 : *p >= 0xF0 && *p < 0xF5 ? 4 : 0;
        u32 c = n == 1 ? *p : n ? *p & (0x7F >> n) : 0;
        for (int i = 1; i < n; i++) {
            if ((p[i] & 0xC0) != 0x80) { n = 0; break; }
            c = c << 6 | (p[i] & 0x3F);
        }
        if (!n || (n == 3 && (c < 0x800 || (c >= 0xD800 && c < 0xE000))) || (n == 4 && (c < 0x10000 || c > 0x10FFFF))) {
            p++;
            continue;
        }
        bool skip = c < 0x20 || (c >= 0x7F && c < 0xA0) || (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) ||
                    (c >= 0x2060 && c <= 0x206F) || c == 0xFEFF || (c == ' ' && (o == s || o[-1] == ' '));
        if (!skip) memmove(o, p, (size_t)n), o += n, chars++;
        p += n;
    }
    while (o > s && o[-1] == ' ') o--;
    *o = 0;
}

// Reads the request line; true with method, path and query filled in.
static bool readRequest(Job *j)
{
    int fd = j->fd;
    char *method = j->method, *path = j->path, *query = j->query;
    size_t ps = sizeof j->path, qs = sizeof j->query;
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    char req[4096];
    size_t len = 0;
    while (len < sizeof req - 1) {
        ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (n <= 0) return false;
        len += (size_t)n;
        req[len] = 0;
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (!strstr(req, "\r\n\r\n")) return false;  // headers too long for us
    struct sockaddr_in who = {0};
    socklen_t wl = sizeof who;
    if (getpeername(fd, (struct sockaddr *)&who, &wl) == 0) j->ip = who.sin_addr.s_addr;
    const char *ck = strcasestr(req, "\r\nCookie:"), *end = ck ? strstr(ck + 2, "\r\n") : NULL;
    const char *adm = ck ? strstr(ck, "sw2admin=") : NULL;
    if (adm && adm < end) snprintf(j->admin, sizeof j->admin, "%.*s", (int)strcspn(adm + 9, "; \r"), adm + 9);
    const char *gst = ck ? strstr(ck, "sw2guest=") : NULL;
    if (gst && gst < end) snprintf(j->guest, sizeof j->guest, "%.*s", (int)strspn(gst + 9, "0123456789abcdef"), gst + 9);
    const char *gv = ck ? strstr(ck, "sw2view=guest") : NULL;
    j->guest_view = gv && gv < end;
    const char *nm = ck ? strstr(ck, "sw2name=") : NULL;
    if (nm && nm < end) {
        char enc[400];
        snprintf(enc, sizeof enc, "%.*s", (int)strcspn(nm, "; \r"), nm);
        param(enc, "sw2name", j->name, sizeof j->name);
        cleanName(j->name);
    }
    char target[2048];
    if (sscanf(req, "%7s %2047s", method, target) != 2) return false;
    char *q = strchr(target, '?');
    if (q) *q++ = 0;
    snprintf(path, ps, "%s", target);
    snprintf(query, qs, "%s", q ? q : "");
    // POST bodies are form-encoded parameters too: append them to the query.
    const char *cl = strcasestr(req, "\r\nContent-Length:");
    size_t clen = cl ? strtoull(cl + 17, NULL, 10) : 0;
    char *body = strstr(req, "\r\n\r\n") + 4;
    size_t have = len - (size_t)(body - req);
    if (clen && clen < 1024) {
        char buf[1024];
        size_t n = have < clen ? have : clen;
        memcpy(buf, body, n);
        while (n < clen) {
            ssize_t r = recv(fd, buf + n, clen - n, 0);
            if (r <= 0) break;
            n += (size_t)r;
        }
        buf[n] = 0;
        size_t ql = strlen(query);
        snprintf(query + ql, qs - ql, "%s%s", ql ? "&" : "", buf);
    }
    return true;
}

// True when the network has just come back (after sleep, or Wi-Fi dropping).
static bool updateUrl(void)
{
    u32 ip = 0;
    char url[48] = "";
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip && g_listen >= 0) {
        struct in_addr a = {.s_addr = ip};
        if (g_port == 80) snprintf(url, sizeof url, "http://%s", inet_ntoa(a));
        else snprintf(url, sizeof url, "http://%s:%d", inet_ntoa(a), g_port);
    }
    mutexLock(&g_lock);
    bool back = url[0] && !g_url[0];
    if (strcmp(url, g_url)) {
        snprintf(g_url, sizeof g_url, "%s", url);
        if (url[0]) LOG("remote: phone remote at %s", url);
    }
    mutexUnlock(&g_lock);
    return back;
}

// Sleep kills a listening socket for good (no error from accept, nobody can connect), so it
// is replaced after sleep, when the network comes back and whenever poll reports an error.
static void dropListen(const char *why)
{
    if (g_listen < 0) return;
    LOG("remote: new listening socket (%s)", why);
    close(g_listen);
    g_listen = -1;
}

static bool openListen(int port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0 && listen(s, 8) == 0) {
        g_listen = s;
        g_port = port;
        LOG("remote: listening on port %d", port);
        return true;
    }
    close(s);
    return false;
}

static void serverMain(void *arg)
{
    (void)arg;
    u64 next_url = 0, next_picks = 0, last_loop = armGetSystemTick();
    while (g_run) {
        u64 t = armGetSystemTick();
        if (armTicksToNs(t - last_loop) > 5000000000ull) dropListen("the console slept");
        last_loop = t;
        if (t >= next_picks) {
            next_picks = t + armNsToTicks(1000000000ull);
            picksWatch();
        }
        if (!g_enabled) {  // switched off in Settings: nobody can connect
            if (g_listen >= 0) {
                close(g_listen);
                g_listen = -1;
                updateUrl();
                LOG("remote: off");
            }
            svcSleepThread(300000000ull);
            continue;
        }
        if (g_listen < 0 && !openListen(REMOTE_PORT) && !openListen(REMOTE_PORT_ALT)) {
            svcSleepThread(2000000000ull);
            continue;
        }
        u64 now = armGetSystemTick();
        if (now >= next_url) {
            // On the spare port (the main one was busy, e.g. the background player's page was
            // still closing): move back as soon as it's free, so the phone's address works.
            if (g_port != REMOTE_PORT) {
                int old = g_listen, old_port = g_port;
                if (openListen(REMOTE_PORT)) close(old);
                else g_listen = old, g_port = old_port;
            }
            next_url = now + armNsToTicks(3000000000ull);
            if (updateUrl()) {
                dropListen("the network is back");
                continue;
            }
        }
        struct pollfd p = {g_listen, POLLIN, 0};
        int pr = poll(&p, 1, 250);
        if (pr < 0 || (pr > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
            dropListen("it failed");
            svcSleepThread(200000000ull);
            continue;
        }
        if (pr == 0 || !(p.revents & POLLIN)) continue;
        int c = accept(g_listen, NULL, NULL);
        if (c < 0) {
            if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) {
                dropListen("accept failed");
                svcSleepThread(200000000ull);
            }
            continue;
        }
        Job j = {.fd = c};
        if (!readRequest(&j)) {
            closeClient(c);
            continue;
        }
        if (slowPath(j.path)) {
            mutexLock(&g_lock);
            bool room = g_job_count < JOB_CAP;
            if (room) {
                g_jobs[(g_job_head + g_job_count++) % JOB_CAP] = j;
                condvarWakeOne(&g_job_cv);
            }
            mutexUnlock(&g_lock);
            if (room) continue;
            reply(c, 503, "application/json", "{\"error\":\"busy\"}", 16);
        } else {
            serve(&j);
        }
        closeClient(c);
    }
}

static void fetchMain(void *arg)
{
    (void)arg;
    tidalQuietThread();
    while (true) {
        mutexLock(&g_lock);
        while (g_run && !g_job_count) condvarWaitTimeout(&g_job_cv, &g_lock, 500000000ull);
        if (!g_run) {
            mutexUnlock(&g_lock);
            break;
        }
        Job j = g_jobs[g_job_head];
        g_job_head = (g_job_head + 1) % JOB_CAP;
        g_job_count--;
        mutexUnlock(&g_lock);
        serve(&j);
        closeClient(j.fd);
    }
}

// ---------------------------------------------------------------- lifecycle

void remoteInit(void)
{
    mutexInit(&g_lock);
    mutexInit(&g_cache_lock);
    condvarInit(&g_job_cv);
    partyLoad();  // (each time: the app and the plugin take turns, and share it)
    picksLoad();
    FILE *f = g_page ? NULL : fopen("romfs:/remote.html", "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        g_page = n > 0 ? malloc((size_t)n) : NULL;
        if (g_page && fread(g_page, 1, (size_t)n, f) == (size_t)n) g_page_len = (size_t)n;
        else free(g_page), g_page = NULL;
        fclose(f);
    }
    if (!g_page) LOG("remote: no romfs:/remote.html");
    g_run = true;
    if (R_FAILED(threadCreate(&g_srv, serverMain, NULL, NULL, 0x20000, 0x2C, -2)) || R_FAILED(threadStart(&g_srv)) ||
        R_FAILED(threadCreate(&g_fetch, fetchMain, NULL, NULL, 0x40000, 0x2C, -2)) || R_FAILED(threadStart(&g_fetch))) {
        LOG("remote: could not start its threads");
    }
}

void remoteSetPage(const char *html, size_t len)
{
    free(g_page);
    g_page = malloc(len ? len : 1);
    if (g_page) memcpy(g_page, html, len), g_page_len = len;
}

void remoteSetRoute(RemoteRoute fn) { g_route = fn; }

void remoteExit(void)
{
    if (!g_run) return;
    g_run = false;
    mutexLock(&g_lock);
    condvarWakeAll(&g_job_cv);
    mutexUnlock(&g_lock);
    threadWaitForExit(&g_srv);
    threadClose(&g_srv);
    threadWaitForExit(&g_fetch);
    threadClose(&g_fetch);
    if (g_listen >= 0) close(g_listen);
    g_listen = -1;
    while (g_job_count) {
        closeClient(g_jobs[g_job_head].fd);
        g_job_head = (g_job_head + 1) % JOB_CAP;
        g_job_count--;
    }
    RemoteCmd c;
    while (remoteTake(&c)) free(c.items);
    for (int i = 0; i < CACHE_CAP; i++) itemListFree(&g_cache[i].list), g_cache[i].key[0] = 0;
    free(g_page);
    g_page = NULL;
    free(g_picks);
    g_picks = NULL;
    g_pick_count = 0;
}
