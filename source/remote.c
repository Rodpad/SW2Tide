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
#include <unistd.h>

#include "harness.h"
#include "player.h"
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

static void reply(int fd, int code, const char *type, const void *body, size_t len)
{
    char head[300];
    const char *msg = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 400 ? "Bad Request" : "Error";
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     code, msg, type, len);
    sendAll(fd, head, n);
    if (len) sendAll(fd, body, len);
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

static void handleState(int fd)
{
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
    json_object_set_new(o, "queued", json_integer(ps.queue_count));
    if (ps.state == PLAYER_ERROR) json_object_set_new(o, "error", json_string(ps.error));
    mutexLock(&g_lock);
    json_object_set_new(o, "screen", json_string(g_ui_screen));
    json_object_set_new(o, "vis", json_integer(g_ui.vis_style));
    json_object_set_new(o, "vis_lyrics", json_boolean(g_ui.vis_lyrics));
    json_object_set_new(o, "vis_shuf_min", json_integer(g_ui.vis_shuf_min));
    json_object_set_new(o, "autoqueue", json_boolean(g_ui.autoqueue));
    json_object_set_new(o, "headless", json_boolean(g_ui.headless));
    mutexUnlock(&g_lock);
    json_t *names = json_array();
    for (int i = 0; i < g_vis_count; i++) json_array_append_new(names, json_string(g_vis_names[i]));
    json_object_set_new(o, "vis_names", names);
    json_object_set_new(o, "user", json_string(tidalUserName() ? tidalUserName() : ""));
    json_object_set_new(o, "signed_in", json_boolean(tidalSignedIn()));
    json_object_set_new(o, "user_pic", json_string(tidalSignedIn() ? tidalUserPicture() : ""));
    replyJson(fd, o);
}

static void handleQueue(int fd)
{
    json_t *o = json_object();
    Item *buf = malloc(sizeof(Item) * 200);
    for (int sec = 0; sec < 2 && buf; sec++) {
        int total = playerQueueItems(sec, 0, buf, 200);
        int n = total < 200 ? total : 200;
        json_t *a = json_array();
        for (int i = 0; i < n; i++) {
            buf[i].kind = ITEM_TRACK;
            json_array_append_new(a, itemJson(&buf[i]));
        }
        json_object_set_new(o, sec == QUEUE_USER ? "user" : "next", a);
        json_object_set_new(o, sec == QUEUE_USER ? "user_total" : "next_total", json_integer(total));
    }
    free(buf);
    PlayerStatus ps;
    playerStatus(&ps);
    if (ps.track.id[0]) {
        Item t = ps.track;
        t.kind = ITEM_TRACK;
        json_object_set_new(o, "now", itemJson(&t));
    }
    json_object_set_new(o, "context", json_string(ps.context));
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

static void handleList(int fd, const char *query)
{
    char key[300], name[160];
    if (!listKey(query, key, sizeof key, name, sizeof name)) {
        reply(fd, 400, "application/json", "{\"error\":\"unknown list\"}", 24);
        return;
    }
    ItemList l;
    bool ok = getList(key, &l, paramInt(query, "fresh", 0) != 0);
    applySort(&l, query);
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

static void handlePlay(int fd, const char *query, bool add)
{
    char key[300], name[160];
    if (!listKey(query, key, sizeof key, name, sizeof name)) {
        replyOk(fd, "unknown list");
        return;
    }
    ItemList l;
    getList(key, &l, false);
    applySort(&l, query);  // the same order the phone shows, so item i is the one tapped
    int i = paramInt(query, "i", -1);
    if (i >= l.count) {
        free(l.items);
        replyOk(fd, "That list changed: try again");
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
    };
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
           !strcmp(path, "/api/radio") || (g_route && !strncmp(path, "/api/x/", 7));
}

static void serve(int fd, const char *method, const char *path, const char *query)
{
    (void)method;
    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        // development: a page pushed to the SD card wins, read fresh each time, so page
        // changes show without restarting the app or the plugin (delete it for releases)
        FILE *df = fopen("sdmc:/switch/sw2tide/remote-dev.html", "rb");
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
        handleState(fd);
    } else if (!strcmp(path, "/api/queue")) {
        handleQueue(fd);
    } else if (!strcmp(path, "/api/cmd")) {
        handleCmd(fd, query);
    } else if (!strcmp(path, "/api/list")) {
        handleList(fd, query);
    } else if (!strcmp(path, "/api/play")) {
        handlePlay(fd, query, false);
    } else if (!strcmp(path, "/api/add")) {
        handlePlay(fd, query, true);
    } else if (!strcmp(path, "/api/radio")) {
        handleRadio(fd, query);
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

// Reads the request line; true with method, path and query filled in.
static bool readRequest(int fd, char *method, char *path, size_t ps, char *query, size_t qs)
{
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

static void updateUrl(void)
{
    u32 ip = 0;
    char url[48] = "";
    if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip && g_listen >= 0) {
        struct in_addr a = {.s_addr = ip};
        if (g_port == 80) snprintf(url, sizeof url, "http://%s", inet_ntoa(a));
        else snprintf(url, sizeof url, "http://%s:%d", inet_ntoa(a), g_port);
    }
    mutexLock(&g_lock);
    if (strcmp(url, g_url)) {
        snprintf(g_url, sizeof g_url, "%s", url);
        if (url[0]) LOG("remote: phone remote at %s", url);
    }
    mutexUnlock(&g_lock);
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
    u64 next_url = 0;
    while (g_run) {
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
            updateUrl();
            next_url = now + armNsToTicks(3000000000ull);
        }
        struct pollfd p = {g_listen, POLLIN, 0};
        if (poll(&p, 1, 250) <= 0 || !(p.revents & POLLIN)) continue;
        int c = accept(g_listen, NULL, NULL);
        if (c < 0) continue;
        Job j = {.fd = c};
        if (!readRequest(c, j.method, j.path, sizeof j.path, j.query, sizeof j.query)) {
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
            serve(c, j.method, j.path, j.query);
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
        serve(j.fd, j.method, j.path, j.query);
        closeClient(j.fd);
    }
}

// ---------------------------------------------------------------- lifecycle

void remoteInit(void)
{
    mutexInit(&g_lock);
    mutexInit(&g_cache_lock);
    condvarInit(&g_job_cv);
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
}
