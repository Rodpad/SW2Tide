// SW2Tide: an unofficial TIDAL player for Switch 2 homebrew (kaiHEN).
#include <switch.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <jansson.h>

#include "art.h"
#include "eq.h"
#include "gfx.h"
#include "harness.h"
#include "net.h"
#include "player.h"
#include "qrcodegen.h"
#include "sort.h"
#include "theme.h"
#include "tidal.h"
#include "vis.h"
#include "ambient.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#ifndef APP_VERSION
#define APP_VERSION "0.7"
#endif
#define VERSION_STRING APP_VERSION " (" __DATE__ " " __TIME__ ")"

// Colours come from the current theme (theme.c).
#define C_BG (g_theme.bg)
#define C_PANEL (g_theme.panel)
#define C_SEL (g_theme.sel)
#define C_TEXT (g_theme.text)
#define C_DIM (g_theme.dim)
#define C_ACCENT (g_theme.accent)
#define C_ACCENT_DARK (g_theme.accent_dark)
#define C_ACCENT_MID (g_theme.accent_mid)
#define C_ON_ACCENT (g_theme.on_accent)
#define C_ERR (g_theme.err)

// ---------------------------------------------------------------- worker thread

typedef enum { JOB_NONE, JOB_FAV_TRACKS, JOB_FAV_ALBUMS, JOB_PLAYLISTS, JOB_ALBUM, JOB_PLAYLIST, JOB_SEARCH,
               JOB_LOGIN_START, JOB_LOGIN_POLL, JOB_ARTIST, JOB_ARTIST_TOP } JobKind;

typedef struct {
    JobKind kind;
    char arg[1024];
    int view;
    u32 seq;
} Job;

static Mutex g_job_lock;
static CondVar g_job_cv;
static Job g_job;
static bool g_job_pending;
static Job g_done_job;
static ItemList g_done_list;
static bool g_done;
static int g_login_result;
static TidalLogin g_login;
static Thread g_worker;
static volatile bool g_worker_run;
static u32 g_seq;
// Pages of a list that is still loading: items not yet handed to the UI.
static Item *g_partial;
static int g_partial_count, g_partial_sent, g_partial_total, g_partial_view;
static u32 g_partial_seq;

static void onProgress(const ItemList *l, void *ctx)
{
    (void)ctx;
    mutexLock(&g_job_lock);
    int add = l->count - g_partial_sent;
    if (add > 0) {
        Item *n = realloc(g_partial, sizeof(Item) * (size_t)(g_partial_count + add));
        if (n) {
            memcpy(n + g_partial_count, l->items + g_partial_sent, sizeof(Item) * (size_t)add);
            g_partial = n;
            g_partial_count += add;
            g_partial_sent = l->count;
        }
    }
    g_partial_total = l->total;
    mutexUnlock(&g_job_lock);
}

// Reads TIDAL's own "Recently played" for the "Last played" sort (at most every few minutes).
static void syncRecent(void)
{
    static u64 last;
    u64 now = armGetSystemTick();
    if (last && now - last < armNsToTicks(180000000000ull)) return;
    last = now;
    ItemList r = {0};
    if (!tidalRecentlyPlayed(&r)) return;
    historyClear();
    // Newest first, so give them falling times.
    long long base = (long long)time(NULL);
    for (int i = 0; i < r.count; i++) {
        historyAtLeast(r.items[i].id, base - i);
        if (r.items[i].kind == ITEM_TRACK) historyAtLeast(r.items[i].album_id, base - i);
    }
    itemListFree(&r);
}

// The TIDAL profile shown under the logo: name, and the picture as a round
// AVATAR_PX square already blended onto the sidebar colour.
#define AVATAR_PX 96
static bool g_profile_done;
static char g_profile_name[96];
static uint8_t *g_avatar;  // AVATAR_PX * AVATAR_PX RGBA, or NULL

static void syncProfile(void)
{
    if (g_profile_done) return;
    g_profile_done = true;
    char name[96], pic[512];
    tidalLoadProfile(name, sizeof name, pic, sizeof pic);
    uint8_t *px = NULL;
    int w = 0, h = 0, n = 0;
    if (pic[0]) {
        // Profile pictures come in other sizes than covers: try the usual ones.
        static const int sizes[] = {0, 100, 150, 320, 480, 600, 640, 750, 1080};
        char *dim = strstr(pic, "/210x210.jpg");
        for (int k = 0; k < (int)(sizeof sizes / sizeof sizes[0]) && !px; k++) {
            if (k && !dim) break;
            if (k) snprintf(dim, sizeof pic - (size_t)(dim - pic), "/%dx%d.jpg", sizes[k], sizes[k]);
            NetResponse r;
            if (netRequest("GET", pic, NULL, NULL, &r) && r.status == 200)
                px = stbi_load_from_memory((const stbi_uc *)r.data, (int)r.len, &w, &h, &n, 4);
            LOG("ui: profile picture %s -> %ld", pic, r.status);
            netResponseFree(&r);
        }
    }
    uint8_t *av = NULL;
    if (px && (av = malloc(AVATAR_PX * AVATAR_PX * 4))) {
        // Centre square, nearest sample, cut to a circle with a soft edge.
        int side = w < h ? w : h, ox = (w - side) / 2, oy = (h - side) / 2;
        const float c = AVATAR_PX / 2.f, rad = AVATAR_PX / 2.f - 0.5f;
        const int bgr = 22, bgg = 24, bgb = 30;  // C_PANEL
        for (int y = 0; y < AVATAR_PX; y++)
            for (int x = 0; x < AVATAR_PX; x++) {
                const uint8_t *s = px + ((size_t)(oy + y * side / AVATAR_PX) * w + ox + x * side / AVATAR_PX) * 4;
                float d = sqrtf((x + 0.5f - c) * (x + 0.5f - c) + (y + 0.5f - c) * (y + 0.5f - c));
                float a = rad - d + 0.5f;
                a = a < 0 ? 0 : a > 1 ? 1 : a;
                uint8_t *o = av + ((size_t)y * AVATAR_PX + x) * 4;
                o[0] = (uint8_t)(bgr + (s[0] - bgr) * a);
                o[1] = (uint8_t)(bgg + (s[1] - bgg) * a);
                o[2] = (uint8_t)(bgb + (s[2] - bgb) * a);
                o[3] = 255;
            }
    }
    if (px) stbi_image_free(px);
    mutexLock(&g_job_lock);
    if (name[0]) snprintf(g_profile_name, sizeof g_profile_name, "%s", name);
    free(g_avatar);
    g_avatar = av;
    mutexUnlock(&g_job_lock);
}

static void workerMain(void *arg)
{
    (void)arg;
    while (g_worker_run) {
        mutexLock(&g_job_lock);
        while (!g_job_pending && g_worker_run) condvarWaitTimeout(&g_job_cv, &g_job_lock, 200000000ull);
        Job job = g_job;
        g_job_pending = false;
        TidalLogin login = g_login;
        g_partial_count = g_partial_sent = g_partial_total = 0;
        g_partial_view = job.view;
        g_partial_seq = job.seq;
        mutexUnlock(&g_job_lock);
        if (!g_worker_run) break;
        ItemList list = {0};
        int login_result = 0;
        switch (job.kind) {
        case JOB_FAV_TRACKS:
            syncProfile();
            syncRecent();
            tidalFavoriteTracks(&list);
            break;
        case JOB_FAV_ALBUMS:
            syncRecent();
            tidalFavoriteAlbums(&list);
            break;
        case JOB_PLAYLISTS:
            syncRecent();
            tidalPlaylists(&list);
            break;
        case JOB_ALBUM: tidalAlbumTracks(job.arg, &list); break;
        case JOB_PLAYLIST: tidalPlaylistTracks(job.arg, &list); break;
        case JOB_SEARCH: tidalSearch(job.arg, &list); break;
        case JOB_ARTIST: tidalArtist(job.arg, &list); break;
        case JOB_ARTIST_TOP: tidalArtistTopTracks(job.arg, &list); break;
        case JOB_LOGIN_START: login_result = tidalLoginStart(&login) ? 0 : -1; break;
        case JOB_LOGIN_POLL: login_result = tidalLoginPoll(&login); break;
        default: break;
        }
        mutexLock(&g_job_lock);
        itemListFree(&g_done_list);
        g_done_list = list;
        g_done_job = job;
        g_done = true;
        if (job.kind == JOB_LOGIN_START || job.kind == JOB_LOGIN_POLL) {
            g_login = login;
            g_login_result = login_result;
        }
        mutexUnlock(&g_job_lock);
    }
}

static void submit(JobKind kind, const char *arg, int view)
{
    mutexLock(&g_job_lock);
    g_job.kind = kind;
    snprintf(g_job.arg, sizeof g_job.arg, "%s", arg ? arg : "");
    g_job.view = view;
    g_job.seq = ++g_seq;
    g_job_pending = true;
    condvarWakeAll(&g_job_cv);
    mutexUnlock(&g_job_lock);
}

// ---------------------------------------------------------------- likes and playlist edits (their own thread)

typedef enum { DO_FAV_LOAD, DO_FAV, DO_MY_PL, DO_PL_ADD } DoKind;
typedef struct {
    DoKind kind;
    Item item;          // DO_FAV, DO_PL_ADD: what to like / add
    bool on;            // DO_FAV: like (true) or unlike
    char pl[64];        // DO_PL_ADD: the playlist ("" = make one called pl_name first)
    char pl_name[192];
} DoJob;
#define DO_MAX 16
static DoJob g_do[DO_MAX];
static int g_do_head, g_do_count;
static Mutex g_do_lock;
static CondVar g_do_cv;
static Thread g_do_thread;
static volatile bool g_do_run;
static char g_do_msg[400];  // a toast for the UI thread to show
static ItemList g_mypl;     // the user's own playlists, for Add to playlist
static int g_mypl_state;    // 0 not loaded, 1 loading, 2 ready, -1 failed
static char g_mypl_err[256];

static void doPost(const DoJob *j)
{
    mutexLock(&g_do_lock);
    if (g_do_count < DO_MAX) {
        g_do[(g_do_head + g_do_count++) % DO_MAX] = *j;
        condvarWakeAll(&g_do_cv);
    }
    mutexUnlock(&g_do_lock);
}

static void doSay(const char *msg)
{
    mutexLock(&g_do_lock);
    snprintf(g_do_msg, sizeof g_do_msg, "%s", msg);
    mutexUnlock(&g_do_lock);
}

static void doMain(void *arg)
{
    (void)arg;
    tidalQuietThread();  // its album fetches mustn't land in the view that's loading
    while (g_do_run) {
        mutexLock(&g_do_lock);
        while (!g_do_count && g_do_run) condvarWaitTimeout(&g_do_cv, &g_do_lock, 200000000ull);
        if (!g_do_run) {
            mutexUnlock(&g_do_lock);
            break;
        }
        DoJob j = g_do[g_do_head];
        g_do_head = (g_do_head + 1) % DO_MAX;
        g_do_count--;
        mutexUnlock(&g_do_lock);
        char err[256] = "", msg[400];
        switch (j.kind) {
        case DO_FAV_LOAD: tidalFavLoad(); break;
        case DO_FAV: {
            const char *where = j.item.kind == ITEM_TRACK ? "My Tracks" : j.item.kind == ITEM_ALBUM ? "My Albums" : "Playlists";
            if (tidalSetFav(j.item.kind, j.item.id, j.on, err, sizeof err)) {
                snprintf(msg, sizeof msg, j.on ? "Added to %s" : "Removed from %s", where);
            } else {
                tidalFavMark(j.item.kind, j.item.id, !j.on);  // the heart goes back
                snprintf(msg, sizeof msg, "Couldn't %s: %s", j.on ? "like it" : "unlike it", err);
            }
            doSay(msg);
            break;
        }
        case DO_MY_PL: {
            ItemList l = {0};
            bool ok = tidalMyPlaylists(&l);
            mutexLock(&g_do_lock);
            itemListFree(&g_mypl);
            g_mypl = l;
            g_mypl_state = ok ? 2 : -1;
            snprintf(g_mypl_err, sizeof g_mypl_err, "%s", l.error);
            mutexUnlock(&g_do_lock);
            break;
        }
        case DO_PL_ADD: {
            // The ids: the track, or all of the album's (or playlist's) tracks.
            char *ids = NULL;
            if (j.item.kind == ITEM_TRACK) {
                ids = strdup(j.item.id);
            } else {
                ItemList t = {0};
                if (j.item.kind == ITEM_ALBUM) tidalAlbumTracks(j.item.id, &t);
                else tidalPlaylistTracks(j.item.id, &t);
                ids = calloc((size_t)t.count * 24 + 1, 1);
                char *o = ids;
                for (int i = 0; ids && i < t.count; i++) o += sprintf(o, "%s%.20s", i ? "," : "", t.items[i].id);
                if (!t.count) snprintf(err, sizeof err, "%s", t.error[0] ? t.error : "it has no tracks");
                itemListFree(&t);
            }
            bool ok = ids && ids[0];
            char uuid[64];
            snprintf(uuid, sizeof uuid, "%s", j.pl);
            if (ok && !uuid[0]) {
                ok = tidalPlaylistCreate(j.pl_name, uuid, sizeof uuid, err, sizeof err);
                if (ok) {
                    mutexLock(&g_do_lock);
                    g_mypl_state = 0;  // the picker fetches the list again
                    mutexUnlock(&g_do_lock);
                }
            }
            if (ok) ok = tidalPlaylistAdd(uuid, ids, err, sizeof err);
            free(ids);
            if (ok) snprintf(msg, sizeof msg, "Added to %s", j.pl_name);
            else snprintf(msg, sizeof msg, "Couldn't add to %s: %s", j.pl_name, err);
            doSay(msg);
            break;
        }
        }
    }
}

// Likes or unlikes a track, album or playlist: the heart changes now, TIDAL is told in the background.
static void likeToggle(const Item *it)
{
    if (!it || !it->id[0]) return;
    bool on = !tidalIsFav(it->kind, it->id);
    tidalFavMark(it->kind, it->id, on);
    DoJob j = {.kind = DO_FAV, .on = on};
    j.item = *it;
    doPost(&j);
}

// ---------------------------------------------------------------- views

typedef struct {
    char title[160];
    JobKind job;
    char arg[256];
    ItemList list;
    int sel;
    float scroll, scroll_target;  // pixels
    bool loading, grid;
    bool more;  // showing the first pages, the rest still loading
    u32 seq;
    char cover[64];  // album / playlist: its artwork, shown by the title
    char sub[160];   // album: artist and year, under the title
} View;

// ---------------------------------------------------------------- sorting and settings

#define SETTINGS_FILE APP_DIR "/settings.json"
#define JOB_KINDS (JOB_SEARCH + 1)
#define MAX_SORTS 8

// The sorts each kind of page offers, first one is the default.
static const SortKey SORTS[JOB_KINDS][MAX_SORTS + 1] = {
    [JOB_FAV_TRACKS] = {SORT_ADDED, SORT_PLAYED, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_DURATION, SORT_RELEASED,
                        SORT_KEYS},
    [JOB_FAV_ALBUMS] = {SORT_PLAYED, SORT_ADDED, SORT_TITLE, SORT_ARTIST, SORT_RELEASED, SORT_KEYS},
    [JOB_PLAYLISTS] = {SORT_PLAYED, SORT_UPDATED, SORT_ADDED, SORT_TITLE, SORT_ARTIST, SORT_KEYS},
    [JOB_ALBUM] = {SORT_ORDER, SORT_TITLE, SORT_DURATION, SORT_PLAYED, SORT_KEYS},
    [JOB_PLAYLIST] = {SORT_ORDER, SORT_PLAYED, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_DURATION, SORT_RELEASED,
                      SORT_KEYS},
    [JOB_SEARCH] = {SORT_ORDER, SORT_TITLE, SORT_ARTIST, SORT_RELEASED, SORT_KEYS},
};
static int g_sort[JOB_KINDS];  // index into SORTS[kind]
static bool g_sort_rev[JOB_KINDS];
static int g_vis_style;  // 0 bars, 1 orbit, then the ambient scenes (2 + AMBIENT_*)
#define VIS_STYLES (2 + AMBIENT_COUNT)
// Visualiser names in g_vis_style order; styles added later without a name here get "Visualiser N".
static const char *const VIS_STYLE_NAMES[] = {"Bars", "Orbit", "Plasma", "Warp", "Wave"};
static const char *visStyleName(int i)
{
    static char other[24];
    if (i >= 0 && i < (int)(sizeof VIS_STYLE_NAMES / sizeof VIS_STYLE_NAMES[0])) return VIS_STYLE_NAMES[i];
    snprintf(other, sizeof other, "Visualiser %d", i + 1);
    return other;
}
// Screensaver: after g_ss_min minutes with no input. Styles: the visualisers (0..VIS_STYLES-1),
// then Random.
static const int SS_MINUTES[] = {1, 2, 5, 10, 15, 30};
#define SS_MIN_COUNT ((int)(sizeof SS_MINUTES / sizeof SS_MINUTES[0]))
#define SS_STYLES (VIS_STYLES + 1)
#define SS_RANDOM VIS_STYLES
static bool g_ss_on = true;
static int g_ss_min = 5;
static int g_ss_style = 1;  // Orbit: never sits still, made for OLED screens
static const char *ssStyleName(int s) { return s >= SS_RANDOM ? "Random" : visStyleName(s); }
static float g_eq[EQ_BANDS];
static bool g_eq_on;
static int g_eq_sel = 7;
static int g_eq_row = 2;     // Equaliser screen: 0 on/off, 1 presets (+ Save/Delete), 2 bands
static int g_eq_col;         // on the presets row; eqPresetTotal() is Save/Delete
static bool g_eq_grab;       // a band is picked up: Up/Down change it
static bool g_focus_bar;  // the controller is on the now-playing controls
// The now-playing controls, left to right; BAR_VIS only on screens with the bottom bar.
enum { BAR_SEEK, BAR_SHUFFLE, BAR_PREV, BAR_PLAY, BAR_NEXT, BAR_REPEAT, BAR_LIKE, BAR_QUEUE, BAR_VIS };
static int g_bar_sel = BAR_PLAY;
static bool g_shuffle;
static int g_repeat;     // REPEAT_OFF, REPEAT_ALL, REPEAT_ONE
static int g_norm;       // NORM_OFF, NORM_TRACK, NORM_ALBUM
static int g_norm_mode = 1;  // Track or Album, kept while normalisation is off

// Shortcut buttons the user can remap (Settings > Controls). A, B, the d-pad and
// Plus (quit) stay fixed.
enum { BIND_PLAY, BIND_PREV, BIND_NEXT, BIND_FULL, BIND_BAR, BIND_SORT, BIND_COUNT };
static const char *BIND_NAMES[BIND_COUNT] = {"Play / pause", "Previous track", "Next track",
                                             "Full-screen player and visualisers", "Now playing controls",
                                             "Sort"};
static const u64 BIND_DEFAULTS[BIND_COUNT] = {HidNpadButton_Y, HidNpadButton_L, HidNpadButton_R, HidNpadButton_Minus,
                                              HidNpadButton_X, HidNpadButton_ZL};
static u64 g_bind[BIND_COUNT] = {HidNpadButton_Y, HidNpadButton_L, HidNpadButton_R, HidNpadButton_Minus,
                                 HidNpadButton_X, HidNpadButton_ZL};
static const struct { const char *name; u64 bit; } BIND_KEYS[] = {
    {"X", HidNpadButton_X},   {"Y", HidNpadButton_Y},   {"L", HidNpadButton_L},         {"R", HidNpadButton_R},
    {"ZL", HidNpadButton_ZL}, {"ZR", HidNpadButton_ZR}, {"-", HidNpadButton_Minus},     {"L3", HidNpadButton_StickL},
    {"R3", HidNpadButton_StickR},
};
#define BIND_KEY_COUNT ((int)(sizeof BIND_KEYS / sizeof BIND_KEYS[0]))
static const char *bindKeyName(u64 bit)
{
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (BIND_KEYS[i].bit == bit) return BIND_KEYS[i].name;
    return "?";
}
static u64 bindAll(void)
{
    u64 m = 0;
    for (int i = 0; i < BIND_COUNT; i++) m |= g_bind[i];
    return m;
}
static bool g_ctl_page;   // Settings > Controls is showing
static int g_ctl_sel;     // its row (BIND_COUNT = Reset)
static bool g_ctl_listen; // waiting for the button to put on that row
#define EQ_SAVED_MAX 12
static struct {
    char name[32];
    float db[15];
} g_eq_saved[EQ_SAVED_MAX];
static int g_eq_saved_count;
static bool g_settings_page;  // the Settings page is showing instead of a list
static int g_set_sel;
static int g_set_col;  // on the Equaliser row: 0 the on/off switch, 1 Edit
static int g_head_sel = -1;   // header: Play (0), Shuffle Play (1), sort (2); -1 in the list
static bool g_seek_grab;  // the position knob is picked up (A), moved with left/right
static int g_full_return = 1;  // SCREEN_BROWSE: where leaving the fullscreen player goes

static void eqApply(void) { eqSet(g_eq, g_eq_on); }

static int sortCount(JobKind k)
{
    if (k <= JOB_NONE || k >= JOB_KINDS) return 0;
    int n = 0;
    while (n < MAX_SORTS && SORTS[k][n] != SORT_KEYS) n++;
    return n;
}

static SortKey sortKeyOf(JobKind k) { return k < JOB_KINDS && sortCount(k) ? SORTS[k][g_sort[k]] : SORT_ORDER; }

static const char *sortName(JobKind k, SortKey key)
{
    switch (key) {
    case SORT_ORDER: return k == JOB_ALBUM ? "Track number" : k == JOB_SEARCH ? "Best match" : "Playlist order";
    case SORT_PLAYED: return "Last played";
    case SORT_ADDED: return "Date added";
    case SORT_UPDATED: return "Last updated";
    case SORT_TITLE: return k == JOB_FAV_ALBUMS ? "Album" : k == JOB_PLAYLISTS ? "Name" : "Title";
    case SORT_ARTIST: return k == JOB_PLAYLISTS ? "Creator" : "Artist";
    case SORT_ALBUM: return "Album";
    case SORT_DURATION: return "Length";
    case SORT_RELEASED: return "Release date";
    default: return "";
    }
}

static const char *sortDirName(SortKey key, bool rev)
{
    switch (key) {
    case SORT_ORDER: return rev ? "reversed" : "";
    case SORT_PLAYED: case SORT_ADDED: case SORT_UPDATED: case SORT_RELEASED: return rev ? "oldest" : "newest";
    case SORT_DURATION: return rev ? "longest" : "shortest";
    default: return rev ? "Z-A" : "A-Z";
    }
}

static void saveSettings(void)
{
    json_t *sorts = json_array();
    for (int k = 0; k < JOB_KINDS; k++) {
        json_array_append_new(sorts, json_integer(sortCount((JobKind)k) ? SORTS[k][g_sort[k]] : 0));
        json_array_append_new(sorts, json_boolean(g_sort_rev[k]));
    }
    json_t *eq = json_array();
    for (int i = 0; i < EQ_BANDS; i++) json_array_append_new(eq, json_real(g_eq[i]));
    json_t *saved = json_array();
    for (int p = 0; p < g_eq_saved_count; p++) {
        json_t *db = json_array();
        for (int i = 0; i < EQ_BANDS; i++) json_array_append_new(db, json_real(g_eq_saved[p].db[i]));
        json_array_append_new(saved, json_pack("{s:s, s:o}", "name", g_eq_saved[p].name, "db", db));
    }
    json_t *o = json_pack("{s:o, s:i, s:o, s:b, s:i, s:b, s:i, s:i, s:o, s:i}", "sort", sorts, "vis", g_vis_style, "eq",
                          eq, "eq_on", g_eq_on, "norm", g_norm, "shuffle", g_shuffle, "repeat", g_repeat, "norm_mode",
                          g_norm_mode, "eq_saved", saved, "theme", themeGet());
    json_t *binds = json_array();
    for (int i = 0; i < BIND_COUNT; i++) json_array_append_new(binds, json_string(bindKeyName(g_bind[i])));
    json_object_set_new(o, "binds", binds);
    json_object_set_new(o, "ss_on", json_boolean(g_ss_on));
    json_object_set_new(o, "ss_min", json_integer(g_ss_min));
    json_object_set_new(o, "ss_style", json_string(ssStyleName(g_ss_style)));
    if (json_dump_file(o, SETTINGS_FILE, JSON_COMPACT) != 0) LOG("settings: couldn't save");
    json_decref(o);
}

static void loadSettings(void)
{
    json_t *o = json_load_file(SETTINGS_FILE, 0, NULL);
    json_t *sorts = json_object_get(o, "sort");
    for (int k = 0; k < JOB_KINDS; k++) {
        SortKey key = (SortKey)json_integer_value(json_array_get(sorts, (size_t)k * 2));
        for (int i = 0; i < sortCount((JobKind)k); i++)
            if (SORTS[k][i] == key && json_array_get(sorts, (size_t)k * 2)) g_sort[k] = i;
        g_sort_rev[k] = json_is_true(json_array_get(sorts, (size_t)k * 2 + 1));
    }
    g_vis_style = (int)json_integer_value(json_object_get(o, "vis"));
    if (g_vis_style < 0 || g_vis_style >= VIS_STYLES) g_vis_style = 0;
    json_t *eq = json_object_get(o, "eq");
    for (int i = 0; i < EQ_BANDS; i++) g_eq[i] = (float)json_number_value(json_array_get(eq, (size_t)i));
    g_eq_on = json_is_true(json_object_get(o, "eq_on"));
    eqApply();
    g_norm = (int)json_integer_value(json_object_get(o, "norm")) % 3;
    g_norm_mode = g_norm ? g_norm : json_integer_value(json_object_get(o, "norm_mode")) == 2 ? 2 : 1;
    json_t *saved = json_object_get(o, "eq_saved");
    g_eq_saved_count = 0;
    for (size_t p = 0; p < json_array_size(saved) && g_eq_saved_count < EQ_SAVED_MAX; p++) {
        json_t *e = json_array_get(saved, p);
        const char *nm = json_string_value(json_object_get(e, "name"));
        snprintf(g_eq_saved[g_eq_saved_count].name, sizeof g_eq_saved[0].name, "%s", nm ? nm : "My EQ");
        for (int i = 0; i < EQ_BANDS; i++)
            g_eq_saved[g_eq_saved_count].db[i] = (float)json_number_value(json_array_get(json_object_get(e, "db"), (size_t)i));
        g_eq_saved_count++;
    }
    g_shuffle = json_is_true(json_object_get(o, "shuffle"));
    g_repeat = (int)json_integer_value(json_object_get(o, "repeat")) % 3;
    themeSet((int)json_integer_value(json_object_get(o, "theme")));
    json_t *binds = json_object_get(o, "binds");
    for (int i = 0; i < BIND_COUNT && json_array_size(binds) == BIND_COUNT; i++) {
        const char *nm = json_string_value(json_array_get(binds, (size_t)i));
        for (int k = 0; nm && k < BIND_KEY_COUNT; k++)
            if (strcmp(BIND_KEYS[k].name, nm) == 0) g_bind[i] = BIND_KEYS[k].bit;
    }
    // Two actions on one button would be ambiguous: fall back to the defaults.
    for (int i = 0; i < BIND_COUNT; i++)
        for (int j = i + 1; j < BIND_COUNT; j++)
            if (g_bind[i] == g_bind[j]) memcpy(g_bind, BIND_DEFAULTS, sizeof g_bind);
    if (json_object_get(o, "ss_on")) g_ss_on = json_is_true(json_object_get(o, "ss_on"));
    int ssm = (int)json_integer_value(json_object_get(o, "ss_min"));
    for (int i = 0; i < SS_MIN_COUNT; i++)
        if (SS_MINUTES[i] == ssm) g_ss_min = ssm;
    const char *sst = json_string_value(json_object_get(o, "ss_style"));
    for (int i = 0; sst && i < SS_STYLES; i++)
        if (strcmp(ssStyleName(i), sst) == 0) g_ss_style = i;
    playerSetNormalise(g_norm);
    playerSetShuffle(g_shuffle);
    playerSetRepeat(g_repeat);
    json_decref(o);
}

// Sorts the view by its page's setting, keeping the same item selected.
static void viewSort(View *v)
{
    if (!v->list.count || v->job >= JOB_KINDS) return;
    char sel_id[64] = "";
    if (v->sel >= 0 && v->sel < v->list.count) snprintf(sel_id, sizeof sel_id, "%s", v->list.items[v->sel].id);
    sortItems(v->list.items, v->list.count, sortKeyOf(v->job), g_sort_rev[v->job]);
    for (int i = 0; i < v->list.count; i++)
        if (strcmp(v->list.items[i].id, sel_id) == 0) {
            v->sel = i;
            break;
        }
}

#define MAX_VIEWS 8
static View g_views[MAX_VIEWS];
static int g_view_count;

enum { SCREEN_LOGIN, SCREEN_BROWSE, SCREEN_PLAYER, SCREEN_VIS, SCREEN_EQ, SCREEN_QUEUE };
static int g_queue_back = SCREEN_BROWSE;  // where B goes from the Queue screen
static int g_eq_back = SCREEN_BROWSE;  // where B goes from the equaliser
static int g_screen = SCREEN_LOGIN;

enum { MENU_TRACKS, MENU_ALBUMS, MENU_PLAYLISTS, MENU_SEARCH, MENU_SETTINGS, MENU_ACCOUNT, MENU_EXIT, MENU_COUNT };
static bool g_quit;  // Exit chosen: leave the main loop
static const char *g_menu_names[MENU_COUNT] = {"My Tracks", "My Albums", "Playlists", "Search",
                                               "Settings",  "Switch User", "Exit"};
static int g_menu = 0;
static bool g_focus_list = false;
// No quality setting: the Switch outputs 16-bit / 48 kHz, so the best stream worth fetching
// is 16-bit FLAC (AAC when the sign-in can't stream FLAC).
static void useBestQuality(void) { playerSetQuality(tidalIsLossless() ? "LOSSLESS" : "HIGH"); }
static char g_toast[256];
static u64 g_toast_at, g_toast_until;

// Fades: popups and notices fade in and out, full-screen pages crossfade.
#define FADE_IN_S 0.12f
#define FADE_OUT_S 0.15f
#define PAGE_FADE_S 0.18f
static float g_dt;      // seconds since the frame before
static bool g_hit_off;  // drawing something that is fading out: it takes no touches
static float fadeTo(float *a, bool on)
{
    *a = on ? fminf(1.f, *a + g_dt / FADE_IN_S) : fmaxf(0.f, *a - g_dt / FADE_OUT_S);
    return *a;
}

static void toast(const char *msg)
{
    u64 now = armGetSystemTick();
    snprintf(g_toast, sizeof g_toast, "%s", msg);
    if (now >= g_toast_until) g_toast_at = now;  // one already showing just changes its words
    g_toast_until = now + armNsToTicks(3000000000ull);
    LOG("ui: %s", msg);
}

// Holding A (or a finger) on a track, album or playlist: after HOLD_S a popup to queue it.
#define HOLD_S 0.5f
static u64 g_hold_at;  // when A went down on the item (0: not held)
static bool g_hold_fired;
static u64 g_frame, g_hold_frame;

// Popups: POP_ADD (Play next / Add to queue) and POP_QITEM (an entry on the Queue screen).
enum { POP_NONE, POP_ADD, POP_QITEM };
static int g_pop, g_pop_sel;
static Item g_pop_item;
static int g_pop_section, g_pop_index;
// An album or playlist being fetched to go into the queue.
static u32 g_qadd_seq;
static bool g_qadd_next;
static char g_qadd_name[192];
#define JOB_VIEW_QUEUE (-2)  // a job whose tracks go into the queue, not into a view

// The Queue screen: g_q_sel runs over the user's queue, then the rest of the context.
static int g_q_sel;
static bool g_q_head;  // on Clear queue
static float g_q_scroll, g_q_scroll_target;
// Settings page scrolling (it is taller than the screen).
static float g_set_scroll, g_set_scroll_target;

static void openView(const char *title, JobKind job, const char *arg, bool replace_all)
{
    if (replace_all) {
        for (int i = 0; i < g_view_count; i++) itemListFree(&g_views[i].list);
        g_view_count = 0;
    }
    if (g_view_count == MAX_VIEWS) {
        itemListFree(&g_views[1].list);
        memmove(&g_views[1], &g_views[2], sizeof(View) * (MAX_VIEWS - 2));
        g_view_count--;
    }
    View *v = &g_views[g_view_count++];
    memset(v, 0, sizeof *v);
    g_settings_page = false;
    g_head_sel = -1;
    snprintf(v->title, sizeof v->title, "%s", title);
    v->job = job;
    snprintf(v->arg, sizeof v->arg, "%s", arg ? arg : "");
    v->loading = true;
    v->grid = job == JOB_FAV_ALBUMS || job == JOB_PLAYLISTS;
    submit(job, arg, g_view_count - 1);
    v->seq = g_seq;
}

static void kbdOpen(void);
static int g_kbd_mode;  // what the on-screen keyboard is for: 0 search, 1 a new playlist's name
static void pickCreate(const char *name);

// The system keyboard. On kaiHEN it has failed with LibAppletBadExit. libnx gives
// that same code when the user cancels, so a quick return counts as "didn't open".
// When it doesn't open it is tried again telling it we're an older system (games
// built for older firmware still get a keyboard); after that our own is used.
static int g_swkbd_state;  // 0 untried, 1 works, -1 doesn't

static const char *g_swkbd_ok = "Search";  // the keyboard's OK button
static bool systemKeyboard(const char *title, char *out, size_t size)
{
    if (g_swkbd_state < 0) return false;
    u32 real = hosversionGet() | (hosversionIsAtmosphere() ? BIT(31) : 0);
    static const u32 versions[] = {0, MAKEHOSVERSION(10, 0, 0), MAKEHOSVERSION(5, 1, 0)};
    for (int i = 0; i < 3; i++) {
        if (versions[i]) hosversionSet(versions[i] | (real & BIT(31)));
        u64 t0 = armGetSystemTick();
        SwkbdConfig kbd;
        out[0] = 0;
        Result rc = swkbdCreate(&kbd, 0);
        if (R_SUCCEEDED(rc)) {
            swkbdConfigMakePresetDefault(&kbd);
            swkbdConfigSetHeaderText(&kbd, title);
            swkbdConfigSetOkButtonText(&kbd, g_swkbd_ok);
            swkbdConfigSetStringLenMax(&kbd, 120);
            rc = swkbdShow(&kbd, out, size);
            swkbdClose(&kbd);
        }
        hosversionSet(real);
        double secs = armTicksToNs(armGetSystemTick() - t0) / 1e9;
        LOG("ui: system keyboard (try %d) -> 0x%x after %.2f s", i, rc, secs);
        if (R_SUCCEEDED(rc) || secs > 1.0) {  // it opened (typed, or cancelled)
            g_swkbd_state = 1;
            if (R_FAILED(rc)) out[0] = 0;
            return true;
        }
        if (g_swkbd_state == 1) return false;
    }
    g_swkbd_state = -1;
    return false;
}


// sign_out: forget the current session now; otherwise it stays until the new one is approved.
static void startLogin(bool sign_out)
{
    g_profile_done = false;
    if (sign_out) {
        playerStop();
        tidalSignOut();
    }
    g_screen = SCREEN_LOGIN;
    mutexLock(&g_job_lock);
    memset(&g_login, 0, sizeof g_login);
    g_login_result = 0;
    mutexUnlock(&g_job_lock);
    submit(JOB_LOGIN_START, NULL, -1);
}

static void openMenu(int m)
{
    switch (m) {
    case MENU_TRACKS: openView("My Tracks", JOB_FAV_TRACKS, NULL, true); break;
    case MENU_ALBUMS: openView("My Albums", JOB_FAV_ALBUMS, NULL, true); break;
    case MENU_PLAYLISTS: openView("Playlists", JOB_PLAYLISTS, NULL, true); break;
    case MENU_SEARCH: {
        char q[256] = "";
        if (!harnessTakeText(q, sizeof q) && !systemKeyboard("Search TIDAL", q, sizeof q)) {
            kbdOpen();  // ours, when the system one won't open
            break;
        }
        if (q[0]) {
            char title[300];
            snprintf(title, sizeof title, "Search: %s", q);
            openView(title, JOB_SEARCH, q, true);
            g_focus_list = true;
        }
        break;
    }
    case MENU_SETTINGS:
        g_settings_page = true;
        g_ctl_page = g_ctl_listen = false;
        g_set_sel = 0;
        g_set_col = 0;
        break;
    // Switch User keeps this account until the new one is approved, so B on the sign-in screen cancels.
    case MENU_ACCOUNT: startLogin(false); break;
    case MENU_EXIT: g_quit = true; break;
    default: break;
    }
}

static void activateItem(View *v, int index)
{
    if (!v || (v->loading && !v->list.count) || index < 0 || index >= v->list.count) return;
    v->sel = index;
    Item *it = &v->list.items[index];
    if (it->kind == ITEM_TRACK) {
        if (!it->available) {
            toast("This track isn't available to stream");
            return;
        }
        playerPlayList(v->list.items, v->list.count, index);
        playerSetContextName(v->title);
    } else if (it->kind == ITEM_ALBUM || it->kind == ITEM_PLAYLIST) {
        char cover[64];
        snprintf(cover, sizeof cover, "%s", it->cover);
        openView(it->title, it->kind == ITEM_ALBUM ? JOB_ALBUM : JOB_PLAYLIST, it->id, false);
        View *nv = &g_views[g_view_count - 1];
        snprintf(nv->cover, sizeof nv->cover, "%s", cover);
        if (it->kind == ITEM_ALBUM) {
            Item *src = NULL;  // it may have moved if openView dropped a view; find it again
            View *pv = g_view_count > 1 ? &g_views[g_view_count - 2] : NULL;
            for (int i = 0; pv && i < pv->list.count; i++)
                if (strcmp(pv->list.items[i].id, nv->arg) == 0) src = &pv->list.items[i];
            if (src && src->released) snprintf(nv->sub, sizeof nv->sub, "%s  ·  %d", src->artist, src->released / 10000);
            else if (src) snprintf(nv->sub, sizeof nv->sub, "%s", src->artist);
        }
    } else if (it->kind == ITEM_ARTIST) {
        char cover[64];
        snprintf(cover, sizeof cover, "%s", it->cover);
        openView(it->title, JOB_ARTIST, it->id, false);
        snprintf(g_views[g_view_count - 1].cover, sizeof g_views[0].cover, "%s", cover);
    } else if (it->kind == ITEM_MENU && v->job == JOB_ARTIST) {
        char title[300], cover[64];
        snprintf(title, sizeof title, "%s: top tracks", v->title);
        snprintf(cover, sizeof cover, "%s", v->cover);
        openView(title, JOB_ARTIST_TOP, it->id, false);
        snprintf(g_views[g_view_count - 1].cover, sizeof g_views[0].cover, "%s", cover);
    }
}

// ---------------------------------------------------------------- touch targets

enum { ACT_NONE, ACT_MENU, ACT_ITEM, ACT_BACK, ACT_PLAYPAUSE, ACT_NEXT, ACT_PREV, ACT_OPEN_PLAYER, ACT_CLOSE,
       ACT_VIS, ACT_SEEK, ACT_LOGIN_QUICK, ACT_LOGIN_RETRY, ACT_LIST_AREA, ACT_SORT_MENU,
       ACT_SORT_PICK, ACT_SORT_CLOSE, ACT_VIS_UI, ACT_VIS_STYLE, ACT_EQ_BAND, ACT_EQ_PRESET, ACT_EQ_TOGGLE,
       ACT_EQ_OPEN, ACT_EQ_BACK, ACT_SHUFFLE, ACT_REPEAT, ACT_PLAY_ALL, ACT_SHUFFLE_ALL, ACT_SETTING,
       ACT_NORM, ACT_EQ_SAVE, ACT_THEME, ACT_CTL_OPEN, ACT_CTL_ROW, ACT_CTL_BACK, ACT_SS, ACT_QUEUE_OPEN,
       ACT_POP_PICK, ACT_POP_CLOSE, ACT_Q_ITEM, ACT_Q_CLEAR, ACT_Q_BACK, ACT_Q_AREA, ACT_LIKE, ACT_PICK_ROW,
       ACT_PICK_CLOSE };

static bool g_sort_menu;  // the sort list is open
static int g_sort_sel;    // highlighted row in it

typedef struct { int x, y, w, h, act, arg; } Hit;
static Hit g_hits[256];
static int g_hit_count;

static void hit(int x, int y, int w, int h, int act, int arg)
{
    if (g_hit_off) return;
    if (g_hit_count < 256) g_hits[g_hit_count++] = (Hit){x, y, w, h, act, arg};
}

static const Hit *hitAt(int x, int y)
{
    for (int i = g_hit_count - 1; i >= 0; i--) {
        const Hit *h = &g_hits[i];
        if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
    }
    return NULL;
}

// ---------------------------------------------------------------- drawing helpers

#define LIST_X 300
#define LIST_TOP 92
#define LIST_BOTTOM 606
#define LIST_W 950
#define ROW_H 76
#define LIST_COLS 2
#define COL_GAP 34
#define COL_W ((LIST_W - COL_GAP) / LIST_COLS)
#define THUMB_S 60
#define GRID_COLS 5
#define TILE 168
#define TILE_GAP 27
#define TILE_H 252

static void fmtTime(double s, char *out, size_t size)
{
    if (s < 0) s = 0;
    int t = (int)s;
    snprintf(out, size, "%d:%02d", t / 60, t % 60);
}

static void drawArt(const char *cover, int x, int y, int size, bool large)
{
    Art a;
    if (cover && (large ? artLarge(cover, &a) : artThumbSized(cover, size, &a))) {
        gfxImage(x, y, size, size, a.rgba, a.w, a.h);
    } else {
        gfxRect(x, y, size, size, C_SEL);
        // A note glyph so empty tiles don't look broken.
        gfxCircle(x + size / 2 - size / 10, y + size * 6 / 10, size / 9, RGB(70, 76, 92));
        gfxRect(x + size / 2 - size / 10 + size / 9 - 3, y + size / 4, 4, size * 35 / 100, RGB(70, 76, 92));
    }
}

// Icons are drawn so their visual centre sits on (cx, cy).
static void drawPlayIcon(int cx, int cy, int s, uint32_t c)
{
    // A triangle looks centred when its box sits a little right of centre.
    float l = cx - s * 0.36f, r = cx + s * 0.5f;
    gfxTriF(l, cy - s / 2.f, l, cy + s / 2.f, r, (float)cy, c);
}

static void drawPauseIcon(int cx, int cy, int s, uint32_t c)
{
    float bw = s * 0.3f, gap = s * 0.22f;
    gfxRectF(cx - gap / 2 - bw, cy - s / 2.f, bw, (float)s, c);
    gfxRectF(cx + gap / 2, cy - s / 2.f, bw, (float)s, c);
}

static void drawSkipIcon(int cx, int cy, int s, bool next, uint32_t c)
{
    float d = next ? 1.f : -1.f, h = s / 2.f, bar = s * 0.16f;
    float back = cx - d * s * 0.42f, tip = cx + d * (s * 0.42f - bar);
    gfxTriF(back, cy - h, back, cy + h, tip, (float)cy, c);
    gfxRectF(next ? tip : tip - bar, cy - h, bar, (float)s, c);
}

static void drawArrowHead(float x, float y, float dx, float dy, float size, uint32_t c)
{
    float len = sqrtf(dx * dx + dy * dy);
    dx /= len;
    dy /= len;
    float bx = x - dx * size, by = y - dy * size, nx = -dy * size * 0.62f, ny = dx * size * 0.62f;
    gfxTriF(x + dx * 1.f, y + dy * 1.f, bx + nx, by + ny, bx - nx, by - ny, c);
}

// Two paths that swap sides along smooth S-curves, each ending in an open arrow.
static void drawShuffleIcon(int cx, int cy, int s, uint32_t c)
{
    float h = s * 0.3f, t = s * 0.1f > 2.f ? s * 0.1f : 2.f, a = s * 0.19f;
    float x0 = cx - s * 0.5f, x1 = cx - s * 0.3f, x2 = cx + s * 0.22f, x3 = cx + s * 0.48f;
    for (int k = 0; k < 2; k++) {
        float ya = k ? cy + h : cy - h, yb = k ? cy - h : cy + h;
        gfxLine(x0, ya, x1, ya, t, c);
        float px = x1, py = ya;
        for (int i = 1; i <= 12; i++) {
            float u = i / 12.f, e = u * u * (3 - 2 * u);
            float nx = x1 + (x2 - x1) * u, ny = ya + (yb - ya) * e;
            gfxLine(px, py, nx, ny, t, c);
            px = nx, py = ny;
        }
        gfxLine(x2, yb, x3, yb, t, c);
        gfxLine(x3 - a, yb - a, x3, yb, t, c);
        gfxLine(x3 - a, yb + a, x3, yb, t, c);
    }
}

// A loop with an arrow; mode REPEAT_ONE adds a 1 inside. bg is the colour behind it.
static void drawRepeatIcon(int cx, int cy, int s, int mode, uint32_t c, uint32_t bg)
{
    // As big as the shuffle icon; the 1 sits inside with room to spare.
    int w = (int)(s * 1.08f), h = (int)(s * 0.84f), t = s / 9 > 2 ? s / 9 : 2, r = h / 2;
    int x = cx - w / 2, y = cy - h / 2;
    gfxRoundRect(x, y, w, h, r, c);
    gfxRoundRect(x + t, y + t, w - 2 * t, h - 2 * t, r - t, bg);
    // A gap in the top edge with an arrow pointing right into it.
    gfxRect(cx - s / 6, y - 1, s / 3, t + 2, bg);
    drawArrowHead(cx + s / 6.f + 1, y + t / 2.f, 1, 0, s * 0.24f, c);
    if (mode == REPEAT_ONE) gfxTextC(x, y + 1, w, h, s * 42 / 100, FONT_BOLD, c, "1");
}

static uint32_t lerpCol(uint32_t a, uint32_t b, int t)  // t 0..255 from a to b
{
    int ar = a & 255, ag = (a >> 8) & 255, ab = (a >> 16) & 255;
    int br = b & 255, bg = (b >> 8) & 255, bb = (b >> 16) & 255;
    return RGB(ar + (br - ar) * t / 255, ag + (bg - ag) * t / 255, ab + (bb - ab) * t / 255);
}

// The app's logo mark in an s x s box: a rounded tile in the theme colour (lighter at the top)
// with three waves on it, the top one bold and the lower two thinner and softer.
static void drawLogoWaves(int x, int y, int s, uint32_t c)
{
    const float PI = 3.14159265f, sc = gfxScale(), rad = s * 0.27f;
    // A deep tile so the waves' blue-to-white gradient shows against it.
    uint32_t top = lerpCol(c, RGB(0, 0, 0), 150), bot = lerpCol(c, RGB(0, 0, 0), 205);
    int rows = (int)(s * sc);
    for (int j = 0; j < rows; j++) {  // one real pixel row at a time, so the corners stay smooth
        float yy = j / sc, d = 0;
        if (yy < rad) d = rad - sqrtf(rad * rad - (rad - yy) * (rad - yy));
        else if (yy > s - rad) d = rad - sqrtf(rad * rad - (yy - s + rad) * (yy - s + rad));
        gfxRectF(x + d, y + yy, s - 2 * d, 1.f / sc, lerpCol(top, bot, j * 255 / (rows > 1 ? rows - 1 : 1)));
    }
    // Three identical waves, evenly spaced, all the same thickness and colour.
    // Crests light blue, troughs dark blue (shades of the theme colour).
    uint32_t hi = lerpCol(c, RGB(255, 255, 255), 150), lo = lerpCol(c, RGB(0, 0, 0), 90);
    float t = s * 0.08f < 1.5f ? 1.5f : s * 0.08f, amp = s * 0.085f;
    for (int k = 0; k < 3; k++) {
        float cy = y + s * (0.30f + 0.20f * k), px = 0, py = 0;
        for (int i = 0; i <= 28; i++) {
            float u = i / 28.f, nx = x + s * (0.18f + 0.64f * u);
            float ny = cy - s * 0.0f - amp * sinf(u * 2.f * PI);
            // Colour by height, the same on each wave.
            float h = (cy - (py + ny) * 0.5f) / (2.f * amp) + 0.5f;
            if (i) gfxLine(px, py, nx, ny, t, lerpCol(lo, hi, (int)(fminf(1.f, fmaxf(0.f, h)) * 255)));
            px = nx, py = ny;
        }
    }
}

// A QR code of text, at most size px. Two codes can be on screen: each is cached.
static void drawQr(const char *text, int x, int y, int size)
{
    static struct {
        char text[640];
        uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(25)];
        bool ok;
    } cache[2];
    static int next;
    int slot = -1;
    for (int i = 0; i < 2; i++)
        if (strcmp(cache[i].text, text) == 0) slot = i;
    if (slot < 0) {
        slot = next;
        next ^= 1;
        uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(25)];
        cache[slot].ok = qrcodegen_encodeText(text, tmp, cache[slot].qr, qrcodegen_Ecc_LOW, 1, 25,
                                              qrcodegen_Mask_AUTO, true);
        snprintf(cache[slot].text, sizeof cache[slot].text, "%s", text);
    }
    if (!cache[slot].ok) return;
    const uint8_t *qr = cache[slot].qr;
    int n = qrcodegen_getSize(qr);
    int cell = size / (n + 6);
    if (cell < 1) cell = 1;
    int total = cell * (n + 6);
    gfxRoundRect(x, y, total, total, 10, RGB(255, 255, 255));
    int ox = x + cell * 3, oy = y + cell * 3;
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++)
            if (qrcodegen_getModule(qr, i, j)) gfxRect(ox + i * cell, oy + j * cell, cell, cell, RGB(0, 0, 0));
}

static void drawButton(int x, int y, int w, int h, const char *label, bool primary, int act)
{
    gfxRoundRect(x, y, w, h, h / 2, primary ? C_ACCENT : C_SEL);
    gfxTextC(x, y, w, h, 22, FONT_BOLD, primary ? C_ON_ACCENT : C_TEXT, label);
    hit(x, y, w, h, act, 0);
}

// ---------------------------------------------------------------- login screen

static void drawLogin(bool waiting, const TidalLogin *l, int result)
{
    drawLogoWaves(80, 52, 54, C_ACCENT);
    gfxText(146, 54, 44, FONT_BOLD, C_ACCENT, "SW2Tide");
    gfxText(80, 116, 22, FONT_REGULAR, C_DIM, "An unofficial TIDAL player. Sign in with your TIDAL account: you get");
    gfxText(80, 146, 22, FONT_REGULAR, C_DIM, "lossless FLAC where your plan includes it.");
    if (result < 0) {
        gfxTextFit(80, 200, 24, FONT_REGULAR, C_ERR, l->error[0] ? l->error : "Sign-in failed", 1100);
        drawButton(80, 250, 220, 56, "Try again", true, ACT_LOGIN_RETRY);
    } else if (!l->user_code[0]) {
        gfxText(80, 200, 24, FONT_REGULAR, C_TEXT, waiting ? "Getting a sign-in code..." : "Press A to sign in.");
    } else {
        gfxText(80, 200, 24, FONT_REGULAR, C_TEXT, "Scan the code, or on your phone or computer open:");
        char url[160];
        snprintf(url, sizeof url, "https://%s", l->url);
        gfxText(80, 240, 38, FONT_BOLD, C_TEXT, url);
        gfxText(80, 310, 24, FONT_REGULAR, C_TEXT, "and check that it shows this code:");
        gfxText(80, 350, 64, FONT_BOLD, C_ACCENT, l->user_code);
        gfxText(80, 450, 20, FONT_REGULAR, C_DIM, "This screen moves on once you approve it.");
        drawQr(url, 860, 150, 340);
    }
    if (tidalSignedIn()) gfxText(80, 620, 18, FONT_REGULAR, C_DIM, "B back");
    gfxText(80, 660, 18, FONT_REGULAR, C_DIM, VERSION_STRING "    + exit");
}

// ---------------------------------------------------------------- browse screen

static int viewCols(const View *v) { return v->grid ? GRID_COLS : LIST_COLS; }
static int viewRowH(const View *v) { return v->grid ? TILE_H : ROW_H; }
static int contentHeight(const View *v)
{
    return (v->list.count + viewCols(v) - 1) / viewCols(v) * viewRowH(v);
}

static void clampScroll(View *v)
{
    float max = (float)(contentHeight(v) - (LIST_BOTTOM - LIST_TOP));
    if (max < 0) max = 0;
    if (v->scroll_target < 0) v->scroll_target = 0;
    if (v->scroll_target > max) v->scroll_target = max;
}

static void keepSelectionVisible(View *v)
{
    int h = viewRowH(v);
    int top = (v->sel / viewCols(v)) * h;
    int area = LIST_BOTTOM - LIST_TOP;
    if (top < v->scroll_target) v->scroll_target = (float)top;
    if (top + h > v->scroll_target + area) v->scroll_target = (float)(top + h - area);
    clampScroll(v);
}

// How far a hold has got, 0..1, for the fill under the item; nothing for a quick press.
static float holdFrac(void)
{
    if (!g_hold_at || g_hold_fired || g_hold_frame + 1 < g_frame) return 0;
    float s = armTicksToNs(armGetSystemTick() - g_hold_at) / 1e9f;
    float f = (s - 0.12f) / (HOLD_S - 0.12f);
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

static void drawList(View *v, const PlayerStatus *ps)
{
    int y0 = LIST_TOP - (int)v->scroll;
    int first = (int)v->scroll / ROW_H * LIST_COLS;
    if (first < 0) first = 0;
    for (int i = first; i < v->list.count; i++) {
        int r = i / LIST_COLS, c = i % LIST_COLS;
        int x0 = LIST_X + c * (COL_W + COL_GAP), y = y0 + r * ROW_H;
        if (y > LIST_BOTTOM) break;
        Item *it = &v->list.items[i];
        bool sel = i == v->sel;
        if (sel) gfxRoundRect(x0 - 10, y, COL_W + 20, ROW_H - 6, 10, g_focus_list ? C_ACCENT_DARK : C_SEL);
        float hf = sel ? holdFrac() : 0;
        if (hf > 0) gfxRoundRect(x0, y + ROW_H - 13, (int)(COL_W * hf), 4, 2, C_ACCENT);
        bool playing = it->kind == ITEM_TRACK && ps->state != PLAYER_STOPPED && strcmp(ps->track.id, it->id) == 0;
        if (v->job == JOB_ALBUM && it->track_no) {
            // On an album every cover is the same: show the track number instead.
            char no[16];
            bool discs = false;  // a multi-disc album numbers every track disc-track
            for (int k = 0; k < v->list.count && !discs; k++) discs = v->list.items[k].disc > 1;
            if (discs) snprintf(no, sizeof no, "%d-%d", it->disc ? it->disc : 1, it->track_no);
            else snprintf(no, sizeof no, "%d", it->track_no);
            gfxTextC(x0, y + 5, THUMB_S, THUMB_S, 24, FONT_BOLD, playing ? C_ACCENT : C_DIM, no);
        } else if (it->kind == ITEM_MENU && !it->cover[0]) {
            // A link to more (e.g. "More top tracks"): an arrow, not an empty cover.
            int cx = x0 + THUMB_S / 2, cy = y + 5 + THUMB_S / 2;
            gfxRoundRect(x0, y + 5, THUMB_S, THUMB_S, 8, C_SEL);
            gfxTri(cx - 5, cy - 11, cx - 5, cy + 11, cx + 8, cy, C_ACCENT);
        } else {
            drawArt(it->cover, x0, y + 5, THUMB_S, false);
        }
        uint32_t tc = !it->available ? C_DIM : playing ? C_ACCENT : C_TEXT;
        const char *kind = it->kind == ITEM_ALBUM ? "ALBUM" : it->kind == ITEM_PLAYLIST ? "PLAYLIST"
                           : it->kind == ITEM_ARTIST ? "ARTIST" : NULL;
        int tx = x0 + THUMB_S + 14;
        int dur_w = 0;
        char t[16] = "";
        if (it->duration && it->kind == ITEM_TRACK) {
            fmtTime(it->duration, t, sizeof t);
            dur_w = gfxTextWidth(16, FONT_REGULAR, t);
            gfxText(x0 + COL_W - dur_w, y + (v->job == JOB_ALBUM ? 26 : 12), 16, FONT_REGULAR, C_DIM, t);
        }
        int x = tx;
        if (kind) x += gfxText(x, y + 13, 13, FONT_BOLD, C_ACCENT, kind) + 8;
        if (v->job == JOB_ALBUM) {  // the header has artist and album: just the name
            gfxTextFit(x, y + 22, 22, playing ? FONT_BOLD : FONT_REGULAR, tc, it->title, x0 + COL_W - x - dur_w - 12);
        } else {
            gfxTextFit(x, y + 8, 22, playing ? FONT_BOLD : FONT_REGULAR, tc, it->title, x0 + COL_W - x - dur_w - 12);
            gfxTextFit(tx, y + 38, 17, FONT_REGULAR, C_DIM, it->subtitle, COL_W - THUMB_S - 14);
        }
        if (y + ROW_H > LIST_TOP && y < LIST_BOTTOM) hit(x0 - 10, y, COL_W + 20, ROW_H - 6, ACT_ITEM, i);
    }
    // Covers a screenful below (and half one above) load behind the ones on screen.
    int per = ((LIST_BOTTOM - LIST_TOP) / ROW_H + 1) * LIST_COLS;
    for (int i = first + per; i < first + 2 * per && i < v->list.count; i++) artPrefetch(v->list.items[i].cover, THUMB_S);
    for (int i = first - per / 2; i < first && i < v->list.count; i++)
        if (i >= 0) artPrefetch(v->list.items[i].cover, THUMB_S);
}

static void drawGrid(View *v)
{
    int y0 = LIST_TOP - (int)v->scroll;
    int first = ((int)v->scroll / TILE_H - 1) * GRID_COLS;
    if (first < 0) first = 0;
    for (int i = first; i < v->list.count; i++) {
        int r = i / GRID_COLS, c = i % GRID_COLS;
        int x = LIST_X + c * (TILE + TILE_GAP), y = y0 + r * TILE_H + 8;
        if (y + TILE_H < LIST_TOP - 10) continue;
        if (y > LIST_BOTTOM) break;
        Item *it = &v->list.items[i];
        bool sel = i == v->sel;
        if (sel) gfxRoundRect(x - 8, y - 8, TILE + 16, TILE_H - 4, 12, g_focus_list ? C_ACCENT_DARK : C_SEL);
        float hf = sel ? holdFrac() : 0;
        if (hf > 0) gfxRoundRect(x, y + TILE_H - 26, (int)(TILE * hf), 4, 2, C_ACCENT);
        drawArt(it->cover, x, y, TILE, false);
        gfxTextFit(x, y + TILE + 8, 20, FONT_BOLD, C_TEXT, it->title, TILE);
        gfxTextFit(x, y + TILE + 36, 16, FONT_REGULAR, C_DIM, it->subtitle, TILE);
        if (y + TILE_H > LIST_TOP && y < LIST_BOTTOM) hit(x - 8, y - 8, TILE + 16, TILE_H - 4, ACT_ITEM, i);
    }
    // The next two rows of tiles load behind the ones on screen.
    int per = ((LIST_BOTTOM - LIST_TOP) / TILE_H + 2) * GRID_COLS;
    for (int i = first + per; i < first + per + 2 * GRID_COLS && i < v->list.count; i++)
        artPrefetch(v->list.items[i].cover, TILE);
}

// White, with a gap of the background colour, so it shows around accent buttons too.
static uint32_t bgOfRing = RGB(10, 11, 14);
static void focusRing(int x, int y, int w, int h, int r)
{
    gfxRoundRect(x - 6, y - 6, w + 12, h + 12, r + 6, C_TEXT);
    gfxRoundRect(x - 3, y - 3, w + 6, h + 6, r + 3, bgOfRing);
}

// A controller button name in a small rounded box, e.g. "ZL"; returns its width.
// "-" is drawn as a bar so it matches the console's minus button.
static int drawBadgeH(int x, int y, int h, const char *name, uint32_t bg, uint32_t fg)
{
    int px = h * 64 / 100;
    bool minus = strcmp(name, "-") == 0;
    int w = minus ? h + 4 : gfxTextWidth(px, FONT_BOLD, name) + h / 2 + 2;
    if (w < h) w = h;
    gfxRoundRect(x, y, w, h, h / 4 + 1, bg);
    if (minus) gfxRectF(x + w * 0.28f, y + h / 2.f - h * 0.06f, w * 0.44f, h * 0.12f, fg);
    else gfxTextC(x, y, w, h, px, FONT_BOLD, fg, name);
    return w;
}

static int drawButtonBadge(int x, int y, const char *name) { return drawBadgeH(x, y, 22, name, C_TEXT, RGB(14, 15, 19)); }

// A small dim hint badge centred under a control at (cx, y).
static void drawHintBadge(int cx, int y, const char *name)
{
    int h = 18, w = strcmp(name, "-") == 0 ? h + 4 : gfxTextWidth(h * 64 / 100, FONT_BOLD, name) + h / 2 + 2;
    if (w < h) w = h;
    drawBadgeH(cx - w / 2, y, h, name, RGB(52, 56, 68), RGB(190, 194, 204));
}

// The back button: a pill with a left arrow and the B button inside. Returns its width.
static int drawBackPill(int x, int y, int h, uint32_t bg)
{
    int bh = 22, bw = gfxTextWidth(bh * 64 / 100, FONT_BOLD, "B") + bh / 2 + 2;
    if (bw < bh) bw = bh;
    int w = 40 + bw + 14, cy = y + h / 2;
    gfxRoundRect(x, y, w, h, h / 2, bg);
    gfxTri(x + 28, cy - 11, x + 28, cy + 11, x + 15, cy, C_TEXT);
    drawBadgeH(x + 40, cy - bh / 2, bh, "B", C_TEXT, RGB(14, 15, 19));
    return w;
}

// The sort button in the header; returns its left edge.
static int drawSortPill(const View *v, int right)
{
    int n = sortCount(v->job);
    if (n < 2) return right;
    SortKey key = sortKeyOf(v->job);
    bool rev = g_sort_rev[v->job];
    const char *name = sortName(v->job, key), *dir = sortDirName(key, rev);
    const char *zl = bindKeyName(g_bind[BIND_SORT]);
    int bw = gfxTextWidth(14, FONT_BOLD, zl) + 12;
    int w = gfxTextWidth(18, FONT_BOLD, name) + (*dir ? gfxTextWidth(16, FONT_REGULAR, dir) + 10 : 0) + 64 + bw + 10;
    int x = right - w, y = 30;
    if (g_focus_list && g_head_sel == 2 && !g_sort_menu) {
        bgOfRing = C_BG;
        focusRing(x, y, w, 40, 20);
    }
    gfxRoundRect(x, y, w, 40, 20, g_sort_menu ? C_ACCENT_DARK : C_SEL);
    drawButtonBadge(x + w - bw - 14, y + 9, zl);
    // Up/down arrows: which way the list runs.
    gfxTri(x + 14, y + 17, x + 26, y + 17, x + 20, y + 9, rev ? C_ACCENT : C_DIM);
    gfxTri(x + 14, y + 23, x + 26, y + 23, x + 20, y + 31, rev ? C_DIM : C_ACCENT);
    int tx = x + 38;
    tx += gfxTextV(tx, y, 40, 18, FONT_BOLD, C_TEXT, name) + 10;
    if (*dir) gfxTextV(tx, y, 40, 16, FONT_REGULAR, C_DIM, dir);
    hit(x - 6, y - 10, w + 12, 60, ACT_SORT_MENU, 0);
    return x;
}

static void drawSortMenu(const View *v, float a)
{
    int n = sortCount(v->job);
    int w = 380, rh = 52, x = LIST_X + LIST_W - w, y = 80, h = n * rh + 70;
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_SORT_CLOSE, 0);  // tap outside closes
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 16, C_SEL);
    gfxRoundRect(x, y, w, h, 14, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    gfxText(x + 20, y + 14, 16, FONT_BOLD, C_DIM, "SORT BY");
    for (int i = 0; i < n; i++) {
        int ry = y + 46 + i * rh;
        SortKey key = SORTS[v->job][i];
        bool cur = i == g_sort[v->job], sel = i == g_sort_sel;
        if (sel) gfxRoundRect(x + 8, ry, w - 16, rh - 6, 10, C_ACCENT_DARK);
        gfxTextV(x + 24, ry, rh - 6, 22, cur ? FONT_BOLD : FONT_REGULAR, cur ? C_ACCENT : C_TEXT, sortName(v->job, key));
        const char *dir = sortDirName(key, cur && g_sort_rev[v->job]);
        if (cur) {
            const char *d = dir;
            int dw = gfxTextWidth(15, FONT_REGULAR, d);
            gfxTextV(x + w - 24 - dw, ry, rh - 6, 15, FONT_REGULAR, C_DIM, d);
        }
        hit(x + 8, ry, w - 16, rh - 6, ACT_SORT_PICK, i);
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

// A ring around something the controller is on.

static const char *settingValue(int row)
{
    static const char *norm[] = {"Off", "Track", "Album"};
    return row == 0 ? (g_eq_on ? "On" : "Off") : norm[g_norm];
}

// Shuffle and repeat live on the now-playing controls, not here.
// Screensaver work is on hold: its Settings row and trigger are off unless built with -DSW2_SCREENSAVER.
#ifdef SW2_SCREENSAVER
#define SETTING_ROWS 5
#else
#define SETTING_ROWS 4
#endif
#define SET_ROW_SS 4

static void settingChange(int row, int dir)
{
    if (row == 0) {  // the equaliser has its own page
        (void)dir;
        g_eq_back = SCREEN_BROWSE;
        g_screen = SCREEN_EQ;
        return;
    }
    // dir 0: switch on/off; 1 or 2: choose Track or Album (and switch on).
    if (dir == 0) g_norm = g_norm ? 0 : g_norm_mode;
    else g_norm = g_norm_mode = dir;
    playerSetNormalise(g_norm);
    saveSettings();
    LOG("ui: setting %d = %s", row, settingValue(row));
}

// An on/off switch; returns nothing, adds a hit with act/arg.
static void drawSwitch(int x, int y, bool on, bool focus, int act, int arg)
{
    int w = 92, h = 48;
    if (focus) focusRing(x, y, w, h, h / 2);
    gfxRoundRect(x, y, w, h, h / 2, on ? C_ACCENT : C_SEL);
    gfxCircle(on ? x + w - h / 2 : x + h / 2, y + h / 2, h / 2 - 6, on ? C_ON_ACCENT : C_DIM);
    gfxTextC(on ? x : x + h - 8, y, w - h + 8, h, 16, FONT_BOLD, on ? C_ON_ACCENT : C_TEXT, on ? "On" : "Off");
    hit(x - 6, y - 10, w + 12, h + 20, act, arg);
}

// A pill button; lit when focused, accent when chosen, dim when disabled.
static void drawPillButton(int x, int y, int w, int h, const char *label, bool focus, bool chosen, bool dim, int act,
                           int arg)
{
    if (focus) focusRing(x, y, w, h, h / 2);
    uint32_t bgc = chosen ? (dim ? g_theme.chosen_dim_bg : C_ACCENT) : C_SEL;
    uint32_t fg = chosen ? (dim ? g_theme.chosen_dim_fg : C_ON_ACCENT) : dim ? C_DIM : C_TEXT;
    gfxRoundRect(x, y, w, h, h / 2, bgc);
    gfxTextC(x, y, w, h, 20, FONT_BOLD, fg, label);
    hit(x - 4, y - 10, w + 8, h + 20, act, arg);
}

// Settings > Controls: one row per remappable action, then Reset.
static void drawControls(void)
{
    int bkw = drawBackPill(LIST_X - 4, 28, 40, C_SEL);
    hit(LIST_X - 10, 16, bkw + 12, 64, ACT_CTL_BACK, 0);
    gfxText(LIST_X - 4 + bkw + 16, 28, 32, FONT_BOLD, C_TEXT, "Controls");
    const int rh = 56;
    for (int i = 0; i <= BIND_COUNT; i++) {
        int y = LIST_TOP + 4 + i * rh + (i == BIND_COUNT ? 10 : 0);
        bool sel = g_focus_list && i == g_ctl_sel;
        gfxRoundRect(LIST_X - 10, y, LIST_W + 20, rh - 8, 12, sel ? C_ACCENT_DARK : C_PANEL);
        hit(LIST_X - 10, y, LIST_W + 20, rh - 8, ACT_CTL_ROW, i);
        if (i == BIND_COUNT) {
            gfxTextV(LIST_X + 14, y, rh - 8, 20, FONT_BOLD, C_TEXT, "Reset to defaults");
            continue;
        }
        gfxTextV(LIST_X + 14, y, rh - 8, 20, FONT_REGULAR, C_TEXT, BIND_NAMES[i]);
        int right = LIST_X + LIST_W - 4;
        if (sel && g_ctl_listen) {
            const char *t = "Press a button    B cancels";
            int tw = gfxTextWidth(18, FONT_BOLD, t);
            gfxTextV(right - tw - 6, y, rh - 8, 18, FONT_BOLD, C_TEXT, t);
        } else {
            int bw = gfxTextWidth(18, FONT_BOLD, bindKeyName(g_bind[i])) + 30;
            if (bw < 44) bw = 44;
            drawBadgeH(right - bw, y + (rh - 8 - 30) / 2, 30, bindKeyName(g_bind[i]), C_TEXT, RGB(14, 15, 19));
        }
    }
    gfxTextFit(LIST_X, LIST_TOP + 4 + (BIND_COUNT + 1) * rh + 22, 16, FONT_REGULAR, C_DIM,
               "A then a button to change one. Taking a button from another action swaps the two. A, B, the d-pad and + stay fixed.",
               LIST_W);
}

// The next button pressed goes on Controls row g_ctl_sel; a button another action has swaps.
static void ctlCapture(u64 down)
{
    if (down & HidNpadButton_B) {
        g_ctl_listen = false;
        return;
    }
    for (int k = 0; k < BIND_KEY_COUNT; k++) {
        if (!(down & BIND_KEYS[k].bit)) continue;
        u64 old = g_bind[g_ctl_sel];
        for (int i = 0; i < BIND_COUNT; i++)
            if (g_bind[i] == BIND_KEYS[k].bit) g_bind[i] = old;
        g_bind[g_ctl_sel] = BIND_KEYS[k].bit;
        g_ctl_listen = false;
        saveSettings();
        LOG("ui: %s -> %s", BIND_NAMES[g_ctl_sel], BIND_KEYS[k].name);
        return;
    }
}

// Controls on each settings row, left to right (Left/Right move between them).
static int settingCols(int row) { return row == 0 ? 2 : row == 2 ? THEME_COUNT : row == 3 ? 1 : 3; }

// Settings rows: top (before scrolling) and height.
static int settingRowY(int i) { return LIST_TOP + 6 + i * 116 + (i > 2 ? 50 : 0); }
static int settingRowH(int i) { return i == 2 ? 150 : 100; }
static float settingScrollMax(void)
{
    float m = (float)(settingRowY(SETTING_ROWS - 1) + settingRowH(SETTING_ROWS - 1) - (LIST_BOTTOM - 4));
    return m > 0 ? m : 0;
}

// Screensaver row: column 0 the style, 1 the minutes, 2 the switch.
static void ssSettingChange(int col)
{
    if (col == 0) g_ss_style = (g_ss_style + 1) % SS_STYLES;
    else if (col == 1) {
        int k = 0;
        for (int i = 0; i < SS_MIN_COUNT; i++)
            if (SS_MINUTES[i] == g_ss_min) k = i;
        g_ss_min = SS_MINUTES[(k + 1) % SS_MIN_COUNT];
    } else g_ss_on = !g_ss_on;
    saveSettings();
    LOG("ui: screensaver %s, %d min, %s", g_ss_on ? "on" : "off", g_ss_min, ssStyleName(g_ss_style));
}

static void drawSettings(void)
{
    static const char *names[] = {"Equaliser", "Volume normalisation", "Theme", "Controls", "Screensaver"};
    static const char *notes[] = {"15-band equaliser with presets. Edit sets the bands and saves your own.",
                                  "Plays every track at a similar loudness, using TIDAL's ReplayGain. Album keeps "
                                  "the differences between tracks of one album.",
                                  "Colour of highlights, buttons and the visualiser.",
                                  "Choose which buttons play, skip, sort and open the player.",
                                  "A visualiser after a while with no input. Any button wakes it."};
    if (g_ctl_page) {
        drawControls();
        return;
    }
    // Scrolls to keep the row the controller is on in view (touch drags it too).
    static int last_sel = -1;
    if (g_set_sel != last_sel && g_focus_list) {
        int top = settingRowY(g_set_sel) - LIST_TOP - 6, bot = settingRowY(g_set_sel) + settingRowH(g_set_sel) - (LIST_BOTTOM - 4);
        if (top < g_set_scroll_target) g_set_scroll_target = (float)top;
        if (bot > g_set_scroll_target) g_set_scroll_target = (float)bot;
    }
    last_sel = g_set_sel;
    if (g_set_scroll_target < 0) g_set_scroll_target = 0;
    if (g_set_scroll_target > settingScrollMax()) g_set_scroll_target = settingScrollMax();
    g_set_scroll += (g_set_scroll_target - g_set_scroll) * 0.35f;
    if (fabsf(g_set_scroll_target - g_set_scroll) < 0.5f) g_set_scroll = g_set_scroll_target;
    hit(LIST_X - 12, LIST_TOP, LIST_W + 40, LIST_BOTTOM - LIST_TOP, ACT_LIST_AREA, 0);
    for (int i = 0; i < SETTING_ROWS; i++) {
        // The Theme row is taller: its swatches get a line of their own.
        int y = settingRowY(i) - (int)g_set_scroll, h = settingRowH(i);
        if (y + h < LIST_TOP - 10 || y > LIST_BOTTOM) continue;
        bool sel = g_focus_list && i == g_set_sel;
        gfxRoundRect(LIST_X - 10, y, LIST_W + 20, h, 14, sel ? C_ACCENT_DARK : C_PANEL);
        int tw = gfxTextV(LIST_X + 14, y + 10, 40, 24, FONT_BOLD, C_TEXT, names[i]);
        if (i == 2) gfxTextV(LIST_X + 14 + tw + 14, y + 10, 40, 20, FONT_REGULAR, C_DIM, themeName(themeGet()));
        if (i == SET_ROW_SS) {
            char sum[64];
            if (g_ss_on) snprintf(sum, sizeof sum, "%s after %d min", ssStyleName(g_ss_style), g_ss_min);
            else snprintf(sum, sizeof sum, "Off");
            gfxTextV(LIST_X + 14 + tw + 14, y + 10, 40, 20, FONT_REGULAR, C_DIM, sum);
        }
        gfxTextFit(LIST_X + 14, y + 56, 17, FONT_REGULAR, C_DIM, notes[i], i == 2 ? LIST_W - 28 : LIST_W - 420);
        hit(LIST_X - 10, y, LIST_W + 20, h, ACT_SETTING, i);
        bgOfRing = sel ? C_ACCENT_DARK : C_PANEL;
        int bh = 48, by = y + (h - bh) / 2, right = LIST_X + LIST_W - 4;
        if (i == 0) {
            // [On/Off]  [Edit]
            // [Edit]  [On/Off]: switches line up on the right edge.
            int sx = right - 92;
            drawSwitch(sx, by, g_eq_on, sel && g_set_col == 1, ACT_EQ_TOGGLE, 0);
            drawPillButton(sx - 24 - 120, by, 120, bh, "Edit", sel && g_set_col == 0, false, false, ACT_EQ_OPEN, 0);
        } else if (i == 3) {
            drawPillButton(right - 120, by, 120, bh, "Edit", sel && g_set_col == 0, false, false, ACT_CTL_OPEN, 0);
        } else if (i == SET_ROW_SS) {
            // [Style] [Minutes]  [On/Off]; A (or a tap) steps the style and the minutes on.
            int sx = right - 92, mw = 110, mx = sx - 24 - mw, stw = 170, stx = mx - 10 - stw;
            char mins[16];
            snprintf(mins, sizeof mins, "%d min", g_ss_min);
            drawSwitch(sx, by, g_ss_on, sel && g_set_col == 2, ACT_SS, 2);
            drawPillButton(stx, by, stw, bh, ssStyleName(g_ss_style), sel && g_set_col == 0, false, !g_ss_on, ACT_SS, 0);
            drawPillButton(mx, by, mw, bh, mins, sel && g_set_col == 1, false, !g_ss_on, ACT_SS, 1);
        } else if (i == 2) {
            // One swatch per theme; the chosen one has a white ring.
            int r = 19, gap = 14, x0 = LIST_X + 14, cy = y + 112;
            for (int t = 0; t < THEME_COUNT; t++) {
                int cx = x0 + t * (2 * r + gap) + r;
                if (sel && g_set_col == t) focusRing(cx - r - 4, cy - r - 4, 2 * r + 8, 2 * r + 8, r + 4);
                if (t == themeGet()) {
                    gfxCircle(cx, cy, r + 3, C_TEXT);
                    gfxCircle(cx, cy, r, sel ? C_ACCENT_DARK : C_PANEL);
                    themeDrawSwatch(t, cx, cy, r - 4);
                } else {
                    themeDrawSwatch(t, cx, cy, r);
                }
                hit(cx - r - gap / 2, cy - r - 10, 2 * r + gap, 2 * r + 20, ACT_THEME, t);
            }
        } else if (i == 1) {
            // [On/Off]  [Track][Album]
            // [Track][Album]  [On/Off]
            int aw = 110, sx = right - 92, ax = sx - 24 - aw, tx = ax - 10 - aw;
            drawSwitch(sx, by, g_norm != 0, sel && g_set_col == 2, ACT_NORM, 0);
            drawPillButton(tx, by, aw, bh, "Track", sel && g_set_col == 0, g_norm_mode == 1, g_norm == 0, ACT_NORM, 1);
            drawPillButton(ax, by, aw, bh, "Album", sel && g_set_col == 1, g_norm_mode == 2, g_norm == 0, ACT_NORM, 2);
        }
    }
    // The title over rows scrolled up under it.
    gfxRect(270, 0, SCREEN_W - 270, LIST_TOP - 6, C_BG);
    hit(270, 0, SCREEN_W - 270, LIST_TOP - 6, ACT_NONE, 0);
    gfxText(LIST_X, 28, 32, FONT_BOLD, C_TEXT, "Settings");
    {  // the version, quietly in the top right
        const char *v = "Version " APP_VERSION;
        gfxText(LIST_X + LIST_W - gfxTextWidth(16, FONT_REGULAR, v), 40, 16, FONT_REGULAR, C_DIM, v);
    }
}

static bool viewHasPlayButtons(const View *v)
{
    return v && (v->job == JOB_ALBUM || v->job == JOB_PLAYLIST) && v->list.count > 0;
}

// Play and Shuffle Play at the top of an album or playlist; returns the left edge.
static int drawPlayButtons(int right)
{
    int h = 40, y = 30;
    int sw = gfxTextWidth(18, FONT_BOLD, "Shuffle Play") + 62, pw = gfxTextWidth(18, FONT_BOLD, "Play") + 62;
    int sx = right - sw, px = sx - 10 - pw;
    bool focus = g_focus_list && g_head_sel >= 0 && g_head_sel < 2;
    bgOfRing = C_BG;
    if (focus) focusRing(g_head_sel == 0 ? px : sx, y, g_head_sel == 0 ? pw : sw, h, h / 2);
    gfxRoundRect(px, y, pw, h, h / 2, C_ACCENT);
    drawPlayIcon(px + 26, y + h / 2, 16, C_ON_ACCENT);
    gfxTextV(px + 44, y, h, 18, FONT_BOLD, C_ON_ACCENT, "Play");
    hit(px, y - 8, pw, h + 16, ACT_PLAY_ALL, 0);
    gfxRoundRect(sx, y, sw, h, h / 2, C_SEL);
    drawShuffleIcon(sx + 26, y + h / 2, 20, C_TEXT);
    gfxTextV(sx + 46, y, h, 18, FONT_BOLD, C_TEXT, "Shuffle Play");
    hit(sx, y - 8, sw, h + 16, ACT_SHUFFLE_ALL, 0);
    return px;
}

static void drawBrowse(void)
{
    View *v = g_view_count && !g_settings_page ? &g_views[g_view_count - 1] : NULL;
    PlayerStatus ps;
    playerStatus(&ps);

    // Content first; the header, sidebar and bottom bar are drawn over its edges.
    if (v && v->list.count) {
        hit(LIST_X - 12, LIST_TOP, LIST_W + 40, LIST_BOTTOM - LIST_TOP, ACT_LIST_AREA, 0);
        v->scroll += (v->scroll_target - v->scroll) * 0.35f;
        if (fabsf(v->scroll_target - v->scroll) < 0.5f) v->scroll = v->scroll_target;
        if (v->grid) drawGrid(v);
        else drawList(v, &ps);
    }
    gfxRect(270, 0, SCREEN_W - 270, LIST_TOP - 6, C_BG);

    // Sidebar
    gfxRect(0, 0, 270, 610, C_PANEL);
    drawLogoWaves(24, 16, 42, C_ACCENT);  // waves' middle on the title's capitals
    gfxText(78, 22, 34, FONT_BOLD, C_ACCENT, "SW2Tide");
    char who[96];
    mutexLock(&g_job_lock);
    snprintf(who, sizeof who, "%s", g_profile_name[0] ? g_profile_name : tidalUserName()[0] ? tidalUserName() : "TIDAL");
    if (g_avatar) gfxImage(28, 64, 30, 30, g_avatar, AVATAR_PX, AVATAR_PX);
    mutexUnlock(&g_job_lock);
    char *at = strchr(who, '@');
    if (at) *at = 0;
    if (!g_avatar) {  // no picture: the first letter in a circle
        char ini[2] = {who[0] >= 'a' && who[0] <= 'z' ? who[0] - 32 : who[0], 0};
        gfxCircle(43, 79, 15, C_ACCENT_DARK);
        gfxTextC(28, 64, 30, 30, 16, FONT_BOLD, C_TEXT, ini);
    }
    gfxTextFit(68, 69, 18, FONT_BOLD, C_TEXT, who, 190);
    for (int i = 0; i < MENU_COUNT; i++) {
        int y = 112 + i * 60;
        bool sel = i == g_menu;
        if (sel) gfxRoundRect(14, y, 242, 50, 10, g_focus_list ? C_SEL : C_ACCENT_MID);
        const char *name = i == MENU_ACCOUNT && !tidalIsLossless() ? "Get lossless" : g_menu_names[i];
        gfxTextV(32, y, 50, 24, sel ? FONT_BOLD : FONT_REGULAR, C_TEXT, name);
        hit(14, y, 242, 50, ACT_MENU, i);
    }

    // Header
    if (g_settings_page) {
        drawSettings();
        return;
    }
    int tx = LIST_X;
    if (g_view_count > 1) {
        int bw = drawBackPill(LIST_X - 4, 28, 40, C_SEL);
        hit(LIST_X - 10, 16, bw + 12, 64, ACT_BACK, 0);
        tx = LIST_X - 4 + bw + 16;
    }
    if (!v) {
        gfxText(LIST_X, 30, 32, FONT_BOLD, C_TEXT, "Welcome");
        return;
    }
    int right = LIST_X + LIST_W + 20;
    if (v->list.count) {
        char count[48];
        if (v->more) snprintf(count, sizeof count, "%d of %d...", v->list.count, v->list.total);
        else snprintf(count, sizeof count, "%d / %d", v->sel + 1, v->list.count);
        int cw = gfxTextWidth(18, FONT_REGULAR, count);
        gfxText(right - cw, 40, 18, FONT_REGULAR, v->more ? C_ACCENT : C_DIM, count);
        right = drawSortPill(v, right - cw - 20) - 16;
    }
    if (viewHasPlayButtons(v)) right = drawPlayButtons(right) - 16;
    // Album / playlist artwork by the title (a playlist without its own: its first track's).
    const char *hc = v->cover[0] ? v->cover : (v->job == JOB_PLAYLIST && v->list.count) ? v->list.items[0].cover : "";
    if ((v->job == JOB_ALBUM || v->job == JOB_PLAYLIST || v->job == JOB_ARTIST || v->job == JOB_ARTIST_TOP) && hc[0]) {
        drawArt(hc, tx, 22, 52, false);
        tx += 52 + 14;
    }
    if (v->sub[0]) {
        gfxTextFit(tx, 18, 28, FONT_BOLD, C_TEXT, v->title, right - tx);
        gfxTextFit(tx, 54, 17, FONT_REGULAR, C_DIM, v->sub, right - tx);
    } else {
        gfxTextFit(tx, 28, 32, FONT_BOLD, C_TEXT, v->title, right - tx);
    }
    if (v->loading && !v->list.count) {
        gfxText(LIST_X, LIST_TOP + 10, 22, FONT_REGULAR, C_DIM, "Loading...");
    } else if (v->list.count == 0) {
        gfxTextFit(LIST_X, LIST_TOP + 10, 22, FONT_REGULAR, v->list.error[0] ? C_ERR : C_DIM,
                   v->list.error[0] ? v->list.error : "Nothing here.", LIST_W);
    } else {
        int area = LIST_BOTTOM - LIST_TOP, total = contentHeight(v);
        if (total > area) {
            int bar = area * area / total;
            if (bar < 30) bar = 30;
            int y = LIST_TOP + (int)((area - bar) * v->scroll / (total - area));
            gfxRect(LIST_X + LIST_W + 20, y, 4, bar, C_SEL);
        }
    }
}

// ---------------------------------------------------------------- now playing bar

static double g_drag_seek = -1;  // seek position being dragged (seconds), -1 when not

static void drawProgress(int x, int y, int w, int h, const PlayerStatus *ps, bool knob)
{
    double pos = g_drag_seek >= 0 ? g_drag_seek : ps->position;
    gfxRoundRect(x, y, w, h, h / 2, C_SEL);
    if (ps->buffered_pct > 0 && ps->buffered_pct < 100) gfxRect(x, y, w * ps->buffered_pct / 100, h, RGB(60, 66, 80));
    int fw = ps->duration > 0 ? (int)(w * (pos / ps->duration)) : 0;
    if (fw > w) fw = w;
    if (fw > 0) gfxRoundRect(x, y, fw, h, h / 2, C_ACCENT);
    if (knob && ps->duration > 0) gfxCircle(x + fw, y + h / 2, h + 5, C_TEXT);
    hit(x - 10, y - 22, w + 20, h + 44, ACT_SEEK, 0);
}

// Shuffle, previous, play/pause, next and repeat centred on (cx, cy); gap between centres,
// play's radius pr, icon size is. sel: which BAR_ item has the controller ring (-1 none).
static void drawTransport(int cx, int cy, int gap, int pr, int is, const PlayerStatus *ps, int sel, uint32_t bg,
                          bool hints)
{
    static const int order[] = {BAR_SHUFFLE, BAR_PREV, BAR_PLAY, BAR_NEXT, BAR_REPEAT};
    for (int k = 0; k < 5; k++) {
        int item = order[k], x = cx + (k - 2) * gap;
        int r = item == BAR_PLAY ? pr : is * 9 / 10;
        if (item == sel) {  // white ring, a gap, then a lit disc behind the small icons
            gfxCircle(x, cy, r + 7, C_TEXT);
            gfxCircle(x, cy, r + 4, bg);
            if (item != BAR_PLAY) gfxCircle(x, cy, r, C_SEL);
        }
        int hr = item == BAR_PLAY ? pr + 4 : is;
        switch (item) {
        case BAR_SHUFFLE:
            drawShuffleIcon(x, cy, is * 9 / 10, ps->shuffle ? C_ACCENT : C_DIM);
            if (ps->shuffle) gfxCircle(x, cy + is * 7 / 10, 2, C_ACCENT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_SHUFFLE, 0);
            break;
        case BAR_PREV:
            drawSkipIcon(x, cy, is, false, C_TEXT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_PREV, 0);
            break;
        case BAR_PLAY:
            gfxCircle(x, cy, pr, C_ACCENT);
            if (ps->state == PLAYER_PLAYING || ps->state == PLAYER_LOADING) drawPauseIcon(x, cy, pr * 4 / 5, C_ON_ACCENT);
            else drawPlayIcon(x, cy, pr * 4 / 5, C_ON_ACCENT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_PLAYPAUSE, 0);
            break;
        case BAR_NEXT:
            drawSkipIcon(x, cy, is, true, C_TEXT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_NEXT, 0);
            break;
        case BAR_REPEAT:
            drawRepeatIcon(x, cy, is, ps->repeat, ps->repeat ? C_ACCENT : C_DIM, item == sel ? C_SEL : bg);
            if (ps->repeat) gfxCircle(x, cy + is * 7 / 10, 2, C_ACCENT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_REPEAT, 0);
            break;
        }
        if (hints) {
            const char *b = item == BAR_PREV ? "L" : item == BAR_PLAY ? "Y" : item == BAR_NEXT ? "R" : NULL;
            if (b) drawHintBadge(x, cy + (item == BAR_PLAY ? pr : is * 9 / 10) + 8, b);
        }
    }
}

// The standard heart icon's centre line (in a 512 box, y down): four cubic Beziers, from
// the notch round the right lobe to the point and back up the left.
static const float HEART_BEZ[4][8] = {
    {256, 110, 300, 30, 470, 30, 485, 150},
    {485, 150, 495, 240, 380, 340, 256, 460},
    {256, 460, 132, 340, 17, 240, 27, 150},
    {27, 150, 42, 30, 212, 30, 256, 110},
};
#define HEART_SEG 20
#define HEART_PTS (4 * HEART_SEG)
// Fills px/py with the path at scale k, centred on (x, cy).
static void heartPath(float x, float cy, float k, float *px, float *py)
{
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int c = 0; c < 4; c++) {
        const float *b = HEART_BEZ[c];
        for (int i = 0; i < HEART_SEG; i++) {
            float t = (float)i / HEART_SEG, u = 1 - t;
            float w0 = u * u * u, w1 = 3 * u * u * t, w2 = 3 * u * t * t, w3 = t * t * t;
            float hx = w0 * b[0] + w1 * b[2] + w2 * b[4] + w3 * b[6], hy = w0 * b[1] + w1 * b[3] + w2 * b[5] + w3 * b[7];
            int n = c * HEART_SEG + i;
            px[n] = hx, py[n] = hy;
            minx = fminf(minx, hx), maxx = fmaxf(maxx, hx), miny = fminf(miny, hy), maxy = fmaxf(maxy, hy);
        }
    }
    float mx = (minx + maxx) / 2, my = (miny + maxy) / 2;
    for (int i = 0; i < HEART_PTS; i++) px[i] = x + (px[i] - mx) * k, py[i] = cy + (py[i] - my) * k;
}

static void discF(float cx, float cy, float r, uint32_t c)
{
    for (int i = 0; i < 16; i++) {
        float a0 = i * 6.2831853f / 16, a1 = (i + 1) * 6.2831853f / 16;
        gfxTriF(cx, cy, cx + r * cosf(a0), cy + r * sinf(a0), cx + r * cosf(a1), cy + r * sinf(a1), c);
    }
}

// A heart centred on (x, cy), w across: an even outline thick wide (round joins), filled when fill.
static void heartShape(float x, float cy, float w, float thick, bool fill, uint32_t c)
{
    float px[HEART_PTS], py[HEART_PTS];
    heartPath(x, cy, (w - thick) / 458.f, px, py);  // the centre line is 458 wide in its box
    int n = HEART_PTS;
    if (fill)
        for (int i = 0; i < n; i++) gfxTriF(x, cy, px[i], py[i], px[(i + 1) % n], py[(i + 1) % n], c);
    float hw = thick / 2;
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        float dx = px[j] - px[i], dy = py[j] - py[i], l = sqrtf(dx * dx + dy * dy);
        if (l < 1e-4f) continue;
        float nx = -dy / l * hw, ny = dx / l * hw;
        gfxTriF(px[i] + nx, py[i] + ny, px[j] + nx, py[j] + ny, px[j] - nx, py[j] - ny, c);
        gfxTriF(px[i] + nx, py[i] + ny, px[j] - nx, py[j] - ny, px[i] - nx, py[i] - ny, c);
        discF(px[i], py[i], hw, c);
    }
}

// The like button: an outline heart, or a filled one in the accent colour when the track is liked.
static void drawLikeButton(int x, int cy, int is, bool liked, bool sel, uint32_t bg)
{
    int r = is * 9 / 10;
    if (sel) {  // the same ring as the transport buttons
        gfxCircle(x, cy, r + 7, C_TEXT);
        gfxCircle(x, cy, r + 4, bg);
        gfxCircle(x, cy, r, C_SEL);
    }
    float s = is * 1.4f, t = s * 0.075f < 2.f ? 2.f : s * 0.075f;
    heartShape(x, cy, s, t, liked, liked ? C_ACCENT : C_DIM);
    hit(x - is, cy - is, 2 * is, 2 * is, ACT_LIKE, 0);
}

// The Queue button: a list with a play mark, and how many are queued.
static void drawQueueButton(int x, int y, int w, int h, const PlayerStatus *ps, bool focus)
{
    if (focus) focusRing(x, y, w, h, 10);
    gfxRoundRect(x, y, w, h, 10, C_SEL);
    int lx = x + w / 2 - 15, ly = y + h / 2 - 11;
    gfxRect(lx, ly, 20, 4, C_TEXT);
    gfxRect(lx, ly + 9, 20, 4, C_TEXT);
    gfxRect(lx, ly + 18, 12, 4, C_TEXT);
    gfxTri(lx + 18, ly + 12, lx + 18, ly + 24, lx + 28, ly + 18, C_ACCENT);
    if (ps->queue_count > 0) {
        char n[8];
        snprintf(n, sizeof n, "%d", ps->queue_count > 99 ? 99 : ps->queue_count);
        int bw = gfxTextWidth(13, FONT_BOLD, n) + 10;
        if (bw < 20) bw = 20;
        gfxRoundRect(x + w - bw + 6, y - 6, bw, 20, 10, C_ACCENT);
        gfxTextC(x + w - bw + 6, y - 6, bw, 20, 13, FONT_BOLD, C_ON_ACCENT, n);
    }
    hit(x - 4, y - 10, w + 8, h + 20, ACT_QUEUE_OPEN, 0);
}

// The visualiser button: a little screen (white) showing a wave (theme colour), like the queue button.
static void drawVisButton(int x, int y, int w, int h, int r, bool focus, int act)
{
    if (focus) focusRing(x, y, w, h, r);
    gfxRoundRect(x, y, w, h, r, C_SEL);
    float k = h / 44.f;
    int sw = (int)(34 * k), sh = (int)(24 * k), sx = x + (w - sw) / 2, sy = y + (h - sh) / 2 - (int)(2 * k);
    int t = (int)(3 * k) < 2 ? 2 : (int)(3 * k);
    gfxRoundRect(sx, sy, sw, sh, (int)(5 * k), C_TEXT);
    gfxRoundRect(sx + t, sy + t, sw - 2 * t, sh - 2 * t, (int)(3 * k), C_SEL);
    gfxRect(x + w / 2 - (int)(6 * k), sy + sh + (int)(2 * k), (int)(12 * k), t, C_TEXT);  // its stand
    float px = 0, py = 0, cy = sy + sh / 2.f, amp = sh * 0.24f;
    for (int i = 0; i <= 16; i++) {
        float u = i / 16.f, nx = sx + t + 2 * k + u * (sw - 2 * t - 4 * k);
        float ny = cy + amp * sinf(u * 6.2832f * 1.5f) * sinf(u * 3.1416f);
        if (i) gfxLine(px, py, nx, ny, 2.6f * k, C_ACCENT);
        px = nx, py = ny;
    }
    hit(x - 4, y - 10, w + 8, h + 20, act, 0);
}

static void drawNowPlaying(void)
{
    PlayerStatus ps;
    playerStatus(&ps);
    bool bar = g_focus_bar && (g_screen == SCREEN_BROWSE || g_screen == SCREEN_EQ || g_screen == SCREEN_QUEUE);
    // While the controller is on these controls the bar lights up, so it's clear where it is.
    const uint32_t bg = bar ? RGB(24, 27, 34) : RGB(10, 11, 14);
    bgOfRing = bg;
    gfxRect(0, 610, SCREEN_W, 110, bg);
    gfxRect(0, 610, SCREEN_W, bar ? 3 : 1, bar ? C_ACCENT : C_SEL);
    hit(0, 610, SCREEN_W, 110, ACT_NONE, 0);  // nothing under the bar takes a touch
    const int px = 124, pw = 400, cy = 665;  // progress bar; the controls' centre line, the bar's middle
    if (ps.state == PLAYER_STOPPED && !ps.track.id[0]) {
        gfxTextV(30, 610, 110, 20, FONT_REGULAR, C_DIM, "Nothing playing");
    } else {
        hit(0, 612, 600, 60, ACT_OPEN_PLAYER, 0);
        drawArt(ps.track.cover, 20, 622, 86, false);
        gfxTextFit(px, 622, 22, FONT_BOLD, C_TEXT, ps.track.title, 520);
        if (g_seek_grab && bar)
            gfxText(px, 652, 17, FONT_BOLD, C_ACCENT, "Left/Right move    A drop    B cancel");
        else if (ps.state == PLAYER_ERROR)
            gfxTextFit(px, 652, 17, FONT_REGULAR, C_ERR, ps.error, 520);
        else
            gfxTextFit(px, 652, 17, FONT_REGULAR, C_DIM, ps.track.subtitle, 520);
        if (bar && g_bar_sel == BAR_SEEK) focusRing(px - 10, 684, pw + 20, 26, 13);
        drawProgress(px, 694, pw, 6, &ps, bar && g_bar_sel == BAR_SEEK);
        char a[16], b[16], t[40];
        fmtTime(g_drag_seek >= 0 ? g_drag_seek : ps.position, a, sizeof a);
        fmtTime(ps.duration, b, sizeof b);
        snprintf(t, sizeof t, "%s / %s", a, b);
        gfxTextV(px + pw + 14, 687, 20, 16, FONT_REGULAR, g_seek_grab ? C_ACCENT : C_DIM,
                 ps.state == PLAYER_LOADING ? "Loading..." : t);
    }
    drawTransport(818, cy, 72, 28, 24, &ps, bar ? g_bar_sel : -1, bg, false);
    drawLikeButton(1040, cy, 24, ps.track.id[0] && tidalIsFav(ITEM_TRACK, ps.track.id), bar && g_bar_sel == BAR_LIKE, bg);
    drawQueueButton(1110, cy - 22, 64, 44, &ps, bar && g_bar_sel == BAR_QUEUE);
    // Opens the fullscreen player.
    const int vx = 1190, vy = cy - 22, vw = 64, vh = 44;
    drawVisButton(vx, vy, vw, vh, 10, bar && g_bar_sel == BAR_VIS, ACT_OPEN_PLAYER);
}

// ---------------------------------------------------------------- fullscreen player

static float g_levels[VIS_BANDS_MAX], g_peaks[VIS_BANDS_MAX];

static uint32_t mix(uint32_t a, uint32_t b, int t)
{
    int ar = a & 255, ag = (a >> 8) & 255, ab = (a >> 16) & 255;
    int br = b & 255, bg = (b >> 8) & 255, bb = (b >> 16) & 255;
    return RGB(ar + (br - ar) * t / 255, ag + (bg - ag) * t / 255, ab + (bb - ab) * t / 255);
}

static void drawBars(int x, int y, int w, int h, int bands, bool mirror, uint32_t tint)
{
    PlayerStatus ps;
    playerStatus(&ps);
    visUpdate(g_levels, g_peaks, bands, ps.state == PLAYER_PLAYING);
    float bw = (float)w / bands;
    for (int b = 0; b < bands; b++) {
        int bx = x + (int)(b * bw), bwi = (int)bw - 3;
        if (bwi < 2) bwi = 2;
        int lh = (int)(g_levels[b] * (mirror ? h / 2 : h));
        uint32_t col = themeBarColour(tint, b, bands);
        if (mirror) {
            int mid = y + h / 2;
            if (lh > 0) {
                gfxRect(bx, mid - lh, bwi, lh, col);
                gfxRectAlpha(bx, mid, bwi, lh * 2 / 3, col, 90);
            }
            int ph = (int)(g_peaks[b] * h / 2);
            if (ph > 1) gfxRect(bx, mid - ph - 4, bwi, 3, C_TEXT);
        } else {
            if (lh > 0) gfxGradient(bx, y + h - lh, bwi, lh, col, mix(col, RGB(0, 0, 0), 120));
            int ph = (int)(g_peaks[b] * h);
            if (ph > 1) gfxRect(bx, y + h - ph - 4, bwi, 3, C_TEXT);
        }
    }
}

static void drawPlayer(void)
{
    PlayerStatus ps;
    playerStatus(&ps);
    Art big;
    bool have = artLarge(ps.track.cover, &big);
    uint32_t tint = have ? big.average : RGB(30, 40, 50);
    int cs = 460, cx0 = 90, cy0 = 100;
    int x = 620, w = 600;
    uint32_t bg = mix(tint, C_BG, 150);

    // The still part (background, cover, titles) costs ~15 ms a frame at 4K, so it is drawn
    // once per track and copied back each frame; only the moving parts are drawn on top.
    uint64_t key = 1469598103934665603ull;
    {
        int st = ps.state == PLAYER_ERROR ? 2 : ps.state == PLAYER_LOADING ? 1 : 0;
        const char *parts[] = {ps.track.id, ps.track.title, ps.track.subtitle, st == 2 ? ps.error : ""};
        for (int i = 0; i < 4; i++)
            for (const char *c = parts[i]; c && *c; c++) key = (key ^ (unsigned char)*c) * 1099511628211ull;
        uint64_t nums[] = {(uint64_t)st, (uint64_t)ps.index, (uint64_t)ps.count + ((uint64_t)ps.from_queue << 32), tint,
                           (uint64_t)(uintptr_t)big.rgba};
        for (int i = 0; i < 5; i++) key = (key ^ nums[i]) * 1099511628211ull;
    }
    if (!have || !gfxSnapshotRestore(key)) {
        gfxGradient(0, 0, SCREEN_W, SCREEN_H, mix(tint, C_BG, 150), C_BG);
        if (have) gfxImage(cx0, cy0, cs, cs, big.rgba, big.w, big.h);
        else drawArt(ps.track.cover, cx0, cy0, cs, false);
        gfxTextFit(x, 130, 42, FONT_BOLD, C_TEXT, ps.track.id[0] ? ps.track.title : "Nothing playing", w);
        if (ps.state == PLAYER_ERROR) gfxTextFit(x, 192, 22, FONT_REGULAR, C_ERR, ps.error, w);
        else gfxTextFit(x, 192, 24, FONT_REGULAR, C_DIM, ps.state == PLAYER_LOADING ? "Loading..." : ps.track.subtitle, w);
        if (ps.from_queue) {
            gfxText(x, 236, 18, FONT_REGULAR, C_DIM, "Playing from your queue");
        } else if (ps.count > 1) {
            char q[200];
            if (ps.context[0]) snprintf(q, sizeof q, "Track %d of %d  ·  %s", ps.index + 1, ps.count, ps.context);
            else snprintf(q, sizeof q, "Track %d of %d", ps.index + 1, ps.count);
            gfxTextFit(x, 236, 18, FONT_REGULAR, C_DIM, q, w);
        }
        if (have) gfxSnapshotSave(key);  // without the cover it may still change (thumbnail arriving)
    }
    int bkw = drawBackPill(30, 28, 40, RGB(40, 44, 56));
    hit(20, 14, bkw + 20, 70, ACT_CLOSE, 0);
    hit(cx0, cy0, cs, cs, ACT_VIS, 0);
    bool bar = g_focus_bar && g_screen == SCREEN_PLAYER;
    bgOfRing = bg;
    if (bar && g_bar_sel == BAR_SEEK) focusRing(x - 14, 374, w + 28, 20, 10);
    drawProgress(x, 380, w, 8, &ps, true);
    char a[16], b[16];
    fmtTime(g_drag_seek >= 0 ? g_drag_seek : ps.position, a, sizeof a);
    fmtTime(ps.duration, b, sizeof b);
    gfxText(x, 400, 20, FONT_REGULAR, C_DIM, a);
    gfxText(x + w - gfxTextWidth(20, FONT_REGULAR, b), 400, 20, FONT_REGULAR, C_DIM, b);
    if (g_seek_grab && bar) gfxText(x, 330, 18, FONT_BOLD, C_ACCENT, "Left/Right move    A drop    B cancel");

    drawTransport(x + w / 2 - 130, 486, 88, 44, 34, &ps, bar ? g_bar_sel : -1, bg, false);
    drawLikeButton(x + w - 180, 486, 30, ps.track.id[0] && tidalIsFav(ITEM_TRACK, ps.track.id), bar && g_bar_sel == BAR_LIKE,
                   bg);
    drawQueueButton(x + w - 64 - 14 - 64, 486 - 26, 64, 52, &ps, bar && g_bar_sel == BAR_QUEUE);
    // The visualisers: the last control on the row, like on the now playing bar.
    {
        const int vw = 64, vh = 52, vx = x + w - vw, vy = 486 - vh / 2;
        drawVisButton(vx, vy, vw, vh, 12, bar && g_bar_sel == BAR_VIS, ACT_VIS);
    }

    drawBars(90, 590, 1130, 100, 64, false, tint);
    hit(90, 580, 1130, 120, ACT_VIS, 0);
}

static u64 g_vis_ui_until;  // the style buttons show until then
static u64 g_vis_title_at;  // when the title was last brought up
static char g_vis_track[64];

static uint32_t hsv(float h, float s, float v)
{
    h = fmodf(h, 360.f);
    if (h < 0) h += 360.f;
    float c = v * s, x = c * (1 - fabsf(fmodf(h / 60.f, 2) - 1)), m = v - c;
    float r = 0, g = 0, b = 0;
    if (h < 60) r = c, g = x;
    else if (h < 120) r = x, g = c;
    else if (h < 180) g = c, b = x;
    else if (h < 240) g = x, b = c;
    else if (h < 300) r = x, b = c;
    else r = c, b = x;
    return RGB((int)((r + m) * 255), (int)((g + m) * 255), (int)((b + m) * 255));
}

static void drawBarsVis(const PlayerStatus *ps)
{
    Art big;
    bool have = artLarge(ps->track.cover, &big);
    uint32_t tint = have ? big.average : RGB(30, 40, 50);
    gfxClear(RGB(6, 7, 9));
    drawBars(20, 60, SCREEN_W - 40, 620, 96, true, mix(tint, C_TEXT, 60));
    if (have) gfxImage(24, 18, 56, 56, big.rgba, big.w, big.h);
    gfxTextFit(96, 20, 22, FONT_BOLD, C_TEXT, ps->track.title, 900);
    gfxTextFit(96, 50, 16, FONT_REGULAR, C_DIM, ps->track.subtitle, 900);
    if (ps->duration > 0) {
        int w = (int)((SCREEN_W - 40) * ps->position / ps->duration);
        gfxRect(20, 700, SCREEN_W - 40, 3, RGB(30, 32, 40));
        gfxRect(20, 700, w, 3, C_ACCENT);
    }
}

// Orbit: light on black that never sits still, for OLED screens. A ring of
// spokes (one per band, mirrored) drifts slowly round the screen, swells with
// the bass, turns faster when the music is busy and shifts hue over time.
// Old frames fade out, which leaves short trails.
static void drawOrbitVis(const PlayerStatus *ps, bool fresh)
{
    static float t, rot, hue, bass_s, energy_s;
    enum { BANDS = 72 };
    if (fresh) gfxClear(RGB(0, 0, 0));
    visUpdate(g_levels, g_peaks, BANDS, ps->state == PLAYER_PLAYING);
    float bass = 0, energy = 0;
    for (int b = 0; b < 8; b++) bass += g_levels[b];
    for (int b = 0; b < BANDS; b++) energy += g_levels[b];
    bass /= 8;
    energy /= BANDS;
    bass_s += (bass - bass_s) * (bass > bass_s ? 0.5f : 0.12f);
    energy_s += (energy - energy_s) * 0.05f;
    t += 1.f / 60;
    rot += 0.0016f + energy_s * 0.018f;
    hue += 0.12f + energy_s * 0.5f;

    gfxFade(206);
    float cx = SCREEN_W / 2 + 300 * sinf(t * 0.071f) + 60 * sinf(t * 0.23f);
    float cy = SCREEN_H / 2 + 150 * sinf(t * 0.097f + 1.3f) + 30 * sinf(t * 0.31f);
    float r0 = 70 + bass_s * 120;
    const float span = 230;
    for (int i = 0; i < BANDS * 2; i++) {
        int b = i < BANDS ? i : BANDS * 2 - 1 - i;
        float a = rot + (float)i * (float)M_PI / BANDS;
        float ca = cosf(a), sa = sinf(a);
        float lv = g_levels[b];
        float r1 = r0 + 6 + lv * span;
        uint32_t col = hsv(hue + b * 2.0f, 0.85f - lv * 0.25f, 0.35f + 0.6f * lv);
        gfxLineLight(cx + ca * r0, cy + sa * r0, cx + ca * r1, cy + sa * r1, 3, col);
        float rp = r0 + 14 + g_peaks[b] * span;
        gfxDotLight((int)(cx + ca * rp), (int)(cy + sa * rp), 2, hsv(hue + b * 2.0f + 40, 0.5f, 0.85f));
        // A thin inner ring that breathes with the bass.
        float ri = r0 - 10 - bass_s * 18;
        gfxDotLight((int)(cx + ca * ri), (int)(cy + sa * ri), 1, hsv(hue + 180, 0.6f, 0.25f + bass_s * 0.5f));
    }

}

// The ambient scenes.
static void drawAmbientVis(const PlayerStatus *ps, bool fresh)
{
    Art big;
    bool have = artLarge(ps->track.cover, &big);
    ambientDraw(g_vis_style - 2, ps->state == PLAYER_PLAYING, have ? big.average : RGB(60, 90, 160), fresh);
}

static bool g_vis_fresh;  // defined below: true on a visualiser's first frame
static u64 g_vis_name_at;  // when the style's name label was last brought up

// Left/Right (and Up/Down) on a visualiser: the next or previous style, named briefly at the top.
static void visStep(int step)
{
    g_vis_style = (g_vis_style + step + VIS_STYLES) % VIS_STYLES;
    g_vis_fresh = true;
    g_vis_ui_until = 0;
    g_vis_name_at = armGetSystemTick();
    saveSettings();
}

// The style's name between arrows, with a dot for each style, fading out after a moment.
static void drawVisName(void)
{
    static const char *names[VIS_STYLES] = {"Bars", "Orbit", "Plasma", "Warp", "Wave"};
    float age = armTicksToNs(armGetSystemTick() - g_vis_name_at) / 1e9f;
    if (!g_vis_name_at || age > 1.8f) return;
    int alpha = age < 1.2f ? 255 : (int)((1.8f - age) / 0.6f * 255);
    uint32_t fg = mix(RGB(0, 0, 0), C_TEXT, alpha), dim = mix(RGB(0, 0, 0), C_DIM, alpha);
    int w = 300, h = 84, x = (SCREEN_W - w) / 2, y = 26;
    gfxRectAlpha(x, y, w, h, RGB(0, 0, 0), alpha / 2);
    gfxTextC(x, y + 6, w, 46, 26, FONT_BOLD, fg, names[g_vis_style]);
    gfxTriF(x + 26, y + 29, x + 38, y + 20, x + 38, y + 38, dim);
    gfxTriF(x + w - 26, y + 29, x + w - 38, y + 20, x + w - 38, y + 38, dim);
    for (int i = 0; i < VIS_STYLES; i++) {
        int dx = SCREEN_W / 2 + (i - VIS_STYLES / 2) * 18;
        gfxRect(dx - 3, y + 62, 6, 6, i == g_vis_style ? mix(RGB(0, 0, 0), C_ACCENT, alpha) : dim);
    }
}

// A now playing card for 10 s when the track changes (or the visualiser opens): cover, title, artist.
// It fades in and out like the other notifications.
static void drawVisCard(const PlayerStatus *ps, bool fresh)
{
    u64 now = armGetSystemTick();
    if (fresh || strcmp(g_vis_track, ps->track.id) != 0) {
        snprintf(g_vis_track, sizeof g_vis_track, "%s", ps->track.id);
        g_vis_title_at = now;
    }
    float age = armTicksToNs(now - g_vis_title_at) / 1e9f;
    const float SHOW = 10.f, OUT = 0.25f;
    if (age >= SHOW || !ps->track.id[0]) return;
    float a = fminf(1.f, fminf(age / FADE_IN_S, (SHOW - age) / OUT));
    const int art = 104, pad = 16, x = 40;
    int tw = gfxTextWidth(26, FONT_BOLD, ps->track.title), sw = gfxTextWidth(20, FONT_REGULAR, ps->track.subtitle);
    int text = tw > sw ? tw : sw;
    if (text < 220) text = 220;
    if (text > 760) text = 760;
    int w = pad + art + 20 + text + 28, h = art + pad * 2, y = SCREEN_H - 40 - h;
    if (a < 1.f) gfxLayerBegin(x, y, w, h);
    gfxRoundRect(x, y, w, h, 18, RGB(28, 31, 40));
    gfxRoundRect(x, y, 6, h, 3, C_ACCENT);
    drawArt(ps->track.cover, x + pad, y + pad, art, false);
    int tx = x + pad + art + 20;
    gfxText(tx, y + pad + 4, 15, FONT_BOLD, C_ACCENT, "NOW PLAYING");
    gfxTextFit(tx, y + pad + 30, 26, FONT_BOLD, C_TEXT, ps->track.title, text);
    gfxTextFit(tx, y + pad + 68, 20, FONT_REGULAR, C_DIM, ps->track.subtitle, text);
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

static void drawVis(bool fresh)
{
    PlayerStatus ps;
    playerStatus(&ps);
    if (g_vis_style == 1) drawOrbitVis(&ps, fresh);
    else if (g_vis_style >= 2) drawAmbientVis(&ps, fresh);
    else drawBarsVis(&ps);
    drawVisCard(&ps, fresh);
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_VIS_UI, 0);
    if (armGetSystemTick() >= g_vis_ui_until) drawVisName();
    if (armGetSystemTick() < g_vis_ui_until) {
        static const char *names[VIS_STYLES] = {"Bars", "Orbit", "Plasma", "Warp", "Wave"};
        int x = SCREEN_W - (VIS_STYLES + 1) * 150 - 20;
        for (int i = 0; i < VIS_STYLES; i++) {
            bool cur = i == g_vis_style;
            gfxRoundRect(x + i * 150, 20, 140, 50, 25, cur ? C_ACCENT : C_SEL);
            gfxTextC(x + i * 150, 20, 140, 50, 20, FONT_BOLD, cur ? C_ON_ACCENT : C_TEXT, names[i]);
            hit(x + i * 150, 14, 140, 62, ACT_VIS_STYLE, i);
        }
        int cx = x + VIS_STYLES * 150;
        gfxRoundRect(cx, 20, 140, 50, 25, C_SEL);
        gfxTextC(cx, 20, 140, 50, 20, FONT_BOLD, C_TEXT, "Close");
        hit(cx, 14, 140, 62, ACT_CLOSE, 0);
    }
}

// ---------------------------------------------------------------- equaliser

static const struct {
    const char *name;
    float db[EQ_BANDS];
} EQ_PRESETS[] = {
    {"Flat", {0}},
    {"Bass", {6, 6, 5, 4, 3, 1.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
    {"Treble", {0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 6}},
    {"Vocal", {-2, -2, -1, -1, 0, 1, 2, 3, 3, 3, 2, 1, 0, -1, -1}},
    {"Rock", {4, 4, 3, 2, 0, -1, -2, -1, 0, 1, 2, 3, 4, 4, 4}},
    {"Electronic", {5, 5, 4, 2, 0, -1, -1, 0, 0, 1, 2, 3, 3, 4, 4}},
    {"Loudness", {6, 5, 4, 2, 0, 0, -1, -1, 0, 0, 1, 2, 3, 4, 4}},
};
#define EQ_PRESET_COUNT ((int)(sizeof EQ_PRESETS / sizeof EQ_PRESETS[0]))

#define EQ_X 90
#define EQ_COL 73
#define EQ_TOP 214
#define EQ_H 288  // 24 dB

// Presets: the built-in ones, then the ones the user saved.
static int eqPresetTotal(void) { return EQ_PRESET_COUNT + g_eq_saved_count; }
static const float *eqPresetDb(int p) { return p < EQ_PRESET_COUNT ? EQ_PRESETS[p].db : g_eq_saved[p - EQ_PRESET_COUNT].db; }
static const char *eqPresetName(int p) { return p < EQ_PRESET_COUNT ? EQ_PRESETS[p].name : g_eq_saved[p - EQ_PRESET_COUNT].name; }

static int eqPresetIndex(void)
{
    for (int p = 0; p < eqPresetTotal(); p++) {
        bool same = true;
        for (int i = 0; i < EQ_BANDS; i++)
            if (fabsf(eqPresetDb(p)[i] - g_eq[i]) > 0.01f) same = false;
        if (same) return p;
    }
    return -1;
}

// ZR / the Save button: saves the current bands under a name, or, when they are
// one of the user's saved equalisers, deletes that one.
static void eqSaveOrDelete(void)
{
    int cur = eqPresetIndex();
    char msg[96];
    if (cur >= EQ_PRESET_COUNT) {
        int k = cur - EQ_PRESET_COUNT;
        snprintf(msg, sizeof msg, "Deleted %s", g_eq_saved[k].name);
        memmove(&g_eq_saved[k], &g_eq_saved[k + 1], (size_t)(g_eq_saved_count - k - 1) * sizeof g_eq_saved[0]);
        g_eq_saved_count--;
    } else if (cur >= 0) {
        snprintf(msg, sizeof msg, "Move a band first, then save your own");
    } else if (g_eq_saved_count >= EQ_SAVED_MAX) {
        snprintf(msg, sizeof msg, "%d saved already: delete one first", EQ_SAVED_MAX);
    } else {
        char name[64] = "";
        if (!harnessTakeText(name, sizeof name)) {
            g_swkbd_ok = "Save";
            bool shown = systemKeyboard("Name this equaliser", name, sizeof name);
            g_swkbd_ok = "Search";
            if (shown && !name[0]) return;  // cancelled
        }
        if (!name[0]) snprintf(name, sizeof name, "My EQ %d", g_eq_saved_count + 1);
        snprintf(g_eq_saved[g_eq_saved_count].name, sizeof g_eq_saved[0].name, "%s", name);
        memcpy(g_eq_saved[g_eq_saved_count].db, g_eq, sizeof g_eq);
        g_eq_saved_count++;
        snprintf(msg, sizeof msg, "Saved %s", name);
    }
    saveSettings();
    toast(msg);
    LOG("ui: eq %s", msg);
}

static void eqUsePreset(int p)
{
    if (p < 0 || p >= eqPresetTotal()) return;
    memcpy(g_eq, eqPresetDb(p), sizeof g_eq);
    if (p) g_eq_on = true;
    eqApply();
    saveSettings();
}

static void eqSetBand(int band, float db)
{
    if (band < 0 || band >= EQ_BANDS) return;
    db = roundf(db * 2) / 2;  // half-dB steps
    if (db > EQ_MAX_DB) db = EQ_MAX_DB;
    if (db < -EQ_MAX_DB) db = -EQ_MAX_DB;
    g_eq[band] = db;
    g_eq_sel = band;
    g_eq_on = true;
    eqApply();
}

static float eqDbFromY(int y) { return EQ_MAX_DB - (float)(y - EQ_TOP) * (2 * EQ_MAX_DB) / EQ_H; }

static void drawEq(void)
{
    gfxClear(C_BG);
    int bkw = drawBackPill(26, 28, 40, C_SEL);
    hit(16, 16, bkw + 20, 64, ACT_EQ_BACK, 0);
    gfxText(26 + bkw + 16, 26, 34, FONT_BOLD, C_TEXT, "Equaliser");

    // On/off (a switch, as in Settings)
    bool row_on = !g_focus_bar;
    bgOfRing = C_BG;
    drawSwitch(SCREEN_W - 40 - 92, 26, g_eq_on, row_on && g_eq_row == 0, ACT_EQ_TOGGLE, 0);
    int x;

    // Presets (built-in, then saved), scrolled so the focused one shows; Save/Delete on the right.
    int cur = eqPresetIndex();
    if (g_eq_col > eqPresetTotal()) g_eq_col = eqPresetTotal();
    bool mine = cur >= EQ_PRESET_COUNT;
    const char *sv = mine ? "Delete" : "Save";
    int sw = gfxTextWidth(18, FONT_BOLD, sv) + 48, sx = 1240 - sw;
    if (row_on && g_eq_row == 1 && g_eq_col == eqPresetTotal()) focusRing(sx, 98, sw, 40, 20);
    gfxRoundRect(sx, 98, sw, 40, 20, mine ? RGB(90, 40, 44) : cur < 0 ? C_ACCENT_DARK : C_SEL);
    gfxTextC(sx, 98, sw, 40, 18, FONT_BOLD, cur >= 0 && !mine ? C_DIM : C_TEXT, sv);
    hit(sx, 92, sw, 52, ACT_EQ_SAVE, 0);
    int show = row_on && g_eq_row == 1 && g_eq_col < eqPresetTotal() ? g_eq_col : cur;
    int lim = sx - 16, total = eqPresetTotal(), pws[EQ_PRESET_COUNT + EQ_SAVED_MAX], end = 0, cur_end = 0;
    for (int p = 0; p < total; p++) {
        char nm[40];
        snprintf(nm, sizeof nm, "%s", eqPresetName(p));
        int tw = gfxTextWidth(18, FONT_BOLD, nm);
        pws[p] = (tw > 160 ? 160 : tw) + 32;
        end += pws[p] + 10;
        if (p == show) cur_end = end;
    }
    int shift = cur_end > lim - 90 ? cur_end - (lim - 90) : 0;
    x = 90 - shift;
    for (int p = 0; p < total; p++) {
        int pw = pws[p];
        if (x >= 90 && x + pw <= lim) {
            bool on = p == cur;
            if (row_on && g_eq_row == 1 && g_eq_col == p) focusRing(x, 98, pw, 40, 20);
            gfxRoundRect(x, 98, pw, 40, 20, on ? C_ACCENT_DARK : C_SEL);
            int tw = gfxTextWidth(18, FONT_BOLD, eqPresetName(p));
            if (tw <= 160) gfxTextC(x, 98, pw, 40, 18, FONT_BOLD, on ? C_ACCENT : C_TEXT, eqPresetName(p));
            else gfxTextFit(x + 16, 106, 18, FONT_BOLD, on ? C_ACCENT : C_TEXT, eqPresetName(p), pw - 24);
            hit(x, 92, pw, 52, ACT_EQ_PRESET, p);
        }
        x += pw + 10;
    }

    // Sliders
    int zero = EQ_TOP + EQ_H / 2;
    gfxRect(EQ_X, zero, EQ_COL * EQ_BANDS, 1, RGB(50, 54, 66));
    uint32_t fill = g_eq_on ? C_ACCENT : RGB(80, 86, 100);
    for (int i = 0; i < EQ_BANDS; i++) {
        int cx = EQ_X + i * EQ_COL + EQ_COL / 2;
        if (i == g_eq_sel && g_eq_row == 2 && row_on) {
            bgOfRing = C_BG;
            if (!g_eq_grab) focusRing(cx - EQ_COL / 2 + 3, EQ_TOP - 56, EQ_COL - 6, EQ_H + 110, 12);
            gfxRoundRect(cx - EQ_COL / 2 + 3, EQ_TOP - 56, EQ_COL - 6, EQ_H + 110, 12, g_eq_grab ? C_ACCENT_DARK : C_PANEL);
        }
        gfxRoundRect(cx - 3, EQ_TOP, 6, EQ_H, 3, C_SEL);
        int y = zero - (int)(g_eq[i] * EQ_H / (2 * EQ_MAX_DB));
        if (y < zero) gfxRect(cx - 3, y, 6, zero - y, fill);
        else if (y > zero) gfxRect(cx - 3, zero, 6, y - zero, fill);
        gfxCircle(cx, y, i == g_eq_sel ? 14 : 11, i == g_eq_sel ? C_TEXT : RGB(200, 204, 214));
        char t[16];
        snprintf(t, sizeof t, "%+.1f", g_eq[i]);
        if (fabsf(g_eq[i]) < 0.05f) snprintf(t, sizeof t, "0");
        int tw = gfxTextWidth(16, FONT_BOLD, t);
        gfxText(cx - tw / 2, EQ_TOP - 44, 16, FONT_BOLD, i == g_eq_sel ? C_ACCENT : C_DIM, t);
        float f = EQ_FREQS[i];
        if (f >= 1000) snprintf(t, sizeof t, f == (int)(f / 1000) * 1000 ? "%.0fk" : "%.1fk", f / 1000);
        else snprintf(t, sizeof t, "%.0f", f);
        tw = gfxTextWidth(16, FONT_REGULAR, t);
        gfxText(cx - tw / 2, EQ_TOP + EQ_H + 18, 16, FONT_REGULAR, i == g_eq_sel ? C_TEXT : C_DIM, t);
        hit(cx - EQ_COL / 2, EQ_TOP - 40, EQ_COL, EQ_H + 80, ACT_EQ_BAND, i);
    }
    gfxText(1200, EQ_TOP - 8, 14, FONT_REGULAR, C_DIM, "+12 dB");
    gfxText(1200, zero - 10, 14, FONT_REGULAR, C_DIM, "0");
    gfxText(1200, EQ_TOP + EQ_H - 10, 14, FONT_REGULAR, C_DIM, "-12 dB");
    char eqhint[160];
    snprintf(eqhint, sizeof eqhint, "%s",
             g_eq_grab ? "Up/Down 0.5 dB    Left/Right band    A or B done"
             : g_eq_row == 2 ? "A adjusts the band    Up to presets    Drag a slider to set it"
             : "A chooses    Left/Right move    Up/Down rows");
    gfxText(90, 572, 16, FONT_REGULAR, C_DIM, eqhint);
}

// ---------------------------------------------------------------- on-screen keyboard

static const char *KBD_ROWS[4] = {"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.-"};
enum { KEY_SHIFT = 40, KEY_SPACE, KEY_BACK, KEY_DONE, KEY_COUNT };
static bool g_kbd;
static char g_kbd_text[128];
static int g_kbd_sel = 11;  // 'q'
static bool g_kbd_shift;

static void kbdOpen(void)
{
    g_kbd = true;
    g_kbd_mode = 0;
    g_kbd_text[0] = 0;
    g_kbd_sel = 11;
    g_kbd_shift = false;
}

static void kbdSubmit(void)
{
    g_kbd = false;
    if (!g_kbd_text[0]) return;
    if (g_kbd_mode == 1) {
        pickCreate(g_kbd_text);
        return;
    }
    char title[300];
    snprintf(title, sizeof title, "Search: %s", g_kbd_text);
    openView(title, JOB_SEARCH, g_kbd_text, true);
    g_focus_list = true;
}

static void kbdPress(int key)
{
    size_t n = strlen(g_kbd_text);
    if (key < 40) {
        char c = KBD_ROWS[key / 10][key % 10];
        if (g_kbd_shift && c >= 'a' && c <= 'z') c -= 32;
        if (n + 1 < sizeof g_kbd_text) {
            g_kbd_text[n] = c;
            g_kbd_text[n + 1] = 0;
        }
        g_kbd_shift = false;
    } else if (key == KEY_SHIFT) {
        g_kbd_shift = !g_kbd_shift;
    } else if (key == KEY_SPACE) {
        if (n && n + 1 < sizeof g_kbd_text && g_kbd_text[n - 1] != ' ') strcat(g_kbd_text, " ");
    } else if (key == KEY_BACK) {
        if (n) g_kbd_text[n - 1] = 0;
    } else if (key == KEY_DONE) {
        kbdSubmit();
    }
}

#define KB_X 95
#define KB_Y 360
#define KB_W 100
#define KB_H 58
#define KB_GAP 10

static void kbdKeyRect(int key, int *x, int *y, int *w)
{
    if (key < 40) {
        *x = KB_X + (key % 10) * (KB_W + KB_GAP);
        *y = KB_Y + (key / 10) * (KB_H + KB_GAP);
        *w = KB_W;
        return;
    }
    *y = KB_Y + 4 * (KB_H + KB_GAP);
    static const int xs[] = {0, 2, 7, 8}, ws[] = {2, 5, 1, 2};
    int i = key - KEY_SHIFT;
    *x = KB_X + xs[i] * (KB_W + KB_GAP);
    *w = ws[i] * KB_W + (ws[i] - 1) * KB_GAP;
}

enum { ACT_KEY = 100 };

static void hit(int x, int y, int w, int h, int act, int arg);

static void drawKeyboard(float a)
{
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(150 * a));
    if (a < 1.f) gfxLayerBegin(60, 240, SCREEN_W - 120, 470);
    gfxRoundRect(60, 240, SCREEN_W - 120, 470, 18, C_PANEL);
    gfxText(95, 256, 20, FONT_BOLD, C_DIM, g_kbd_mode == 1 ? "Name the new playlist" : "Search TIDAL");
    gfxRoundRect(95, 290, 1090, 54, 10, C_BG);
    int tw = gfxTextFit(112, 300, 28, FONT_REGULAR, C_TEXT, g_kbd_text[0] ? g_kbd_text : "", 1040);
    if ((armGetSystemTick() / 12000000ull) % 2) gfxRect(114 + tw, 302, 3, 32, C_ACCENT);
    for (int k = 0; k < KEY_COUNT; k++) {
        if (k >= 40 && k < KEY_SHIFT) continue;
        int x, y, w;
        kbdKeyRect(k, &x, &y, &w);
        bool sel = k == g_kbd_sel;
        uint32_t bg = sel ? C_ACCENT : (k == KEY_DONE ? C_ACCENT_DARK : C_SEL);
        gfxRoundRect(x, y, w, KB_H, 10, bg);
        char label[16];
        if (k < 40) {
            char c = KBD_ROWS[k / 10][k % 10];
            if (g_kbd_shift && c >= 'a' && c <= 'z') c -= 32;
            snprintf(label, sizeof label, "%c", c);
        } else {
            snprintf(label, sizeof label, "%s", k == KEY_SHIFT ? (g_kbd_shift ? "SHIFT on" : "Shift")
                                                : k == KEY_SPACE ? "Space" : k == KEY_BACK ? "Del" : "Search");
        }
        gfxTextC(x, y, w, KB_H, 24, FONT_BOLD, sel ? C_ON_ACCENT : C_TEXT, label);
        hit(x, y, w, KB_H, ACT_KEY, k);
    }
    gfxText(95, 690, 16, FONT_REGULAR, C_DIM, "A type   B delete   Y space   L shift   + search   tap outside to cancel");
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

static void kbdMove(int dx, int dy)
{
    int k = g_kbd_sel;
    if (k < 40) {
        int r = k / 10, c = k % 10;
        if (dx) c = (c + dx + 10) % 10;
        if (dy) {
            r += dy;
            if (r < 0) r = 0;
            if (r > 3) {
                k = c < 2 ? KEY_SHIFT : c < 7 ? KEY_SPACE : c < 8 ? KEY_BACK : KEY_DONE;
                g_kbd_sel = k;
                return;
            }
        }
        g_kbd_sel = r * 10 + c;
    } else {
        if (dx) {
            k += dx;
            if (k < KEY_SHIFT) k = KEY_DONE;
            if (k > KEY_DONE) k = KEY_SHIFT;
            g_kbd_sel = k;
        }
        if (dy < 0) {
            static const int col[] = {0, 4, 7, 8};
            g_kbd_sel = 30 + col[k - KEY_SHIFT];
        }
    }
}

// ---------------------------------------------------------------- input

typedef struct {
    bool down;
    int x, y, sx, sy;
    bool moved;
    int act;
    float start_scroll;
    float vel;
    int last_y;
    int arg;  // of the target touched first
    u64 t0;           // when it went down
    bool long_fired;  // held still long enough: a popup opened, the lift does nothing
} Touch;

static Touch g_touch;

static bool g_vis_fresh = true;  // Orbit starts from black

// Chooses sort i for the view's kind of page; choosing the current one flips it.
static void pickSort(View *v, int i)
{
    JobKind k = v->job;
    if (i < 0 || i >= sortCount(k)) return;
    if (i == g_sort[k]) {
        g_sort_rev[k] = !g_sort_rev[k];
    } else {
        g_sort[k] = i;
        g_sort_rev[k] = false;
        g_sort_menu = false;
    }
    viewSort(v);
    keepSelectionVisible(v);
    saveSettings();
    char msg[96];
    const char *dir = sortDirName(SORTS[k][i], g_sort_rev[k]);
    snprintf(msg, sizeof msg, "Sorted by %s%s%s", sortName(k, SORTS[k][i]), *dir ? ", " : "", dir);
    LOG("ui: %s", msg);
}

// ---------------------------------------------------------------- play queue

// Combined index on the Queue screen (user queue, then context) to section and index.
static int queueSection(int k, int *index)
{
    PlayerStatus ps;
    playerStatus(&ps);
    if (k < ps.queue_count) {
        *index = k;
        return QUEUE_USER;
    }
    *index = k - ps.queue_count;
    return QUEUE_CONTEXT;
}

static void queueActivate(int k)
{
    int i, sec = queueSection(k, &i);
    playerQueueJump(sec, i);
    g_q_sel = 0;
    g_q_head = false;
    g_q_scroll_target = 0;
}

static void popOpen(int kind, const Item *it)
{
    g_pop = kind;
    g_pop_sel = 0;
    g_pop_item = *it;
    LOG("ui: popup %d for %s", kind, it->title);
}

// A long press on item index of view v.
static void popForItem(View *v, int index)
{
    if (!v || index < 0 || index >= v->list.count) return;
    Item *it = &v->list.items[index];
    if (it->kind != ITEM_TRACK && it->kind != ITEM_ALBUM && it->kind != ITEM_PLAYLIST) return;
    v->sel = index;
    popOpen(POP_ADD, it);
}

// A long press on Queue screen entry k.
static void popForQueue(int k)
{
    int i, sec = queueSection(k, &i);
    Item it;
    if (playerQueueItems(sec, i, &it, 1) <= i) return;
    g_q_sel = k;
    g_pop_section = sec;
    g_pop_index = i;
    popOpen(POP_QITEM, &it);
}

static const char *const POP_Q_ROWS[] = {"Play", "Move up", "Move down", "Remove", "Cancel"};
// POP_ADD's rows for g_pop_item: their PR_ ids and words; returns how many.
enum { PR_NEXT, PR_QUEUE, PR_LIKE, PR_PLAYLIST, PR_CANCEL };
static int popAddRows(int *ids, const char **rows)
{
    int n = 0;
    ids[n] = PR_NEXT, rows[n++] = "Play next";
    ids[n] = PR_QUEUE, rows[n++] = "Add to queue";
    ids[n] = PR_LIKE, rows[n++] = tidalIsFav(g_pop_item.kind, g_pop_item.id) ? "Unlike" : "Like";
    if (g_pop_item.kind != ITEM_PLAYLIST) ids[n] = PR_PLAYLIST, rows[n++] = "Add to playlist";
    ids[n] = PR_CANCEL, rows[n++] = "Cancel";
    return n;
}
static int popRows(void)
{
    int ids[5];
    const char *rows[5];
    return g_pop == POP_ADD ? popAddRows(ids, rows) : 5;
}
static void pickOpen(const Item *it);
static float g_pop_a;  // fade
static int g_pop_shown;  // the kind on screen (still there while it fades out)

static void popPick(int row)
{
    int kind = g_pop;
    g_pop = POP_NONE;
    char msg[300];
    int pr = -1;
    if (kind == POP_ADD) {
        int ids[5];
        const char *rows[5];
        int n = popAddRows(ids, rows);
        if (row >= 0 && row < n) pr = ids[row];
    }
    if (pr == PR_LIKE) {
        likeToggle(&g_pop_item);
    } else if (pr == PR_PLAYLIST) {
        pickOpen(&g_pop_item);
    } else if (kind == POP_ADD && (pr == PR_NEXT || pr == PR_QUEUE)) {
        bool next = pr == PR_NEXT;
        Item *it = &g_pop_item;
        if (it->kind == ITEM_TRACK) {
            if (!it->available) {
                toast("This track isn't available to stream");
                return;
            }
            playerQueueAdd(it, 1, next);
            snprintf(msg, sizeof msg, next ? "Playing next: %s" : "Added to queue: %s", it->title);
            toast(msg);
        } else {
            // Its tracks first; they go into the queue when the worker has them.
            submit(it->kind == ITEM_ALBUM ? JOB_ALBUM : JOB_PLAYLIST, it->id, JOB_VIEW_QUEUE);
            g_qadd_seq = g_seq;
            g_qadd_next = next;
            snprintf(g_qadd_name, sizeof g_qadd_name, "%s", it->title);
            snprintf(msg, sizeof msg, "Getting the tracks of %s...", it->title);
            toast(msg);
        }
    } else if (kind == POP_QITEM) {
        PlayerStatus ps;
        playerStatus(&ps);
        int base = g_pop_section == QUEUE_USER ? 0 : ps.queue_count;
        if (row == 0) {
            playerQueueJump(g_pop_section, g_pop_index);
            g_q_sel = 0;
            g_q_scroll_target = 0;
        } else if (row == 1 || row == 2) {
            int d = row == 1 ? -1 : 1, n = playerQueueItems(g_pop_section, 0, NULL, 0);
            if (g_pop_index + d >= 0 && g_pop_index + d < n) {
                playerQueueMove(g_pop_section, g_pop_index, d);
                g_q_sel = base + g_pop_index + d;
            }
        } else if (row == 3) {
            playerQueueRemove(g_pop_section, g_pop_index);
            snprintf(msg, sizeof msg, "Removed %s", g_pop_item.title);
            toast(msg);
        }
    }
}

static void drawPopup(int kind, float a)
{
    const char *add_rows[5];
    int add_ids[5];
    const char *const *rows = POP_Q_ROWS;
    int n = 5;
    if (kind == POP_ADD) n = popAddRows(add_ids, add_rows), rows = add_rows;
    int w = 460, rh = 56, h = 104 + n * rh, x = (SCREEN_W - w) / 2,
        y = (SCREEN_H - h) / 2 - 20;
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(140 * a));
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_POP_CLOSE, 0);  // a tap outside closes it
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    drawArt(g_pop_item.cover, x + 20, y + 20, 56, false);
    gfxTextFit(x + 90, y + 22, 22, FONT_BOLD, C_TEXT, g_pop_item.title, w - 110);
    gfxTextFit(x + 90, y + 52, 17, FONT_REGULAR, C_DIM, g_pop_item.subtitle, w - 110);
    for (int i = 0; i < n; i++) {
        int ry = y + 92 + i * rh;
        if (i == g_pop_sel) gfxRoundRect(x + 10, ry, w - 20, rh - 6, 12, C_ACCENT_DARK);
        gfxTextV(x + 30, ry, rh - 6, 22, i == g_pop_sel ? FONT_BOLD : FONT_REGULAR, i == n - 1 ? C_DIM : C_TEXT, rows[i]);
        hit(x + 10, ry, w - 20, rh - 6, ACT_POP_PICK, i);
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

// ---------------------------------------------------------------- Add to playlist

// The picker: "New playlist", then the user's own playlists.
static bool g_pick;
static int g_pick_sel, g_pick_top;
static float g_pick_a;
static Item g_pick_item;
#define PICK_VIS 7

static void pickOpen(const Item *it)
{
    g_pick = true;
    g_pick_sel = g_pick_top = 0;
    g_pick_item = *it;
    mutexLock(&g_do_lock);
    if (g_mypl_state != 2) g_mypl_state = 1;  // a list from before stays up while it refreshes
    mutexUnlock(&g_do_lock);
    DoJob j = {.kind = DO_MY_PL};
    doPost(&j);
    LOG("ui: add to playlist: %s", it->title);
}

static int pickRows(void)
{
    mutexLock(&g_do_lock);
    int n = 1 + (g_mypl_state == 2 ? g_mypl.count : 0);
    mutexUnlock(&g_do_lock);
    return n;
}

// Makes a playlist called name and adds g_pick_item to it.
static void pickCreate(const char *name)
{
    if (!name || !name[0]) return;
    DoJob j = {.kind = DO_PL_ADD};
    j.item = g_pick_item;
    snprintf(j.pl_name, sizeof j.pl_name, "%s", name);
    doPost(&j);
    char msg[300];
    snprintf(msg, sizeof msg, "Making %s...", name);
    toast(msg);
}

static void pickChoose(int row)
{
    if (row == 0) {  // New playlist: a name first
        g_pick = false;
        char name[128] = "";
        if (!harnessTakeText(name, sizeof name)) {
            g_swkbd_ok = "Create";
            bool shown = systemKeyboard("Name the new playlist", name, sizeof name);
            g_swkbd_ok = "Search";
            if (!shown) {  // ours
                kbdOpen();
                g_kbd_mode = 1;
                return;
            }
        }
        pickCreate(name);
        return;
    }
    DoJob j = {.kind = DO_PL_ADD};
    j.item = g_pick_item;
    mutexLock(&g_do_lock);
    bool ok = g_mypl_state == 2 && row - 1 < g_mypl.count;
    if (ok) {
        snprintf(j.pl, sizeof j.pl, "%s", g_mypl.items[row - 1].id);
        snprintf(j.pl_name, sizeof j.pl_name, "%s", g_mypl.items[row - 1].title);
    }
    mutexUnlock(&g_do_lock);
    if (!ok) return;
    g_pick = false;
    doPost(&j);
    char msg[300];
    snprintf(msg, sizeof msg, "Adding to %s...", j.pl_name);
    toast(msg);
}

static void drawPicker(float a)
{
    int total = pickRows();
    if (g_pick_sel >= total) g_pick_sel = total - 1;
    if (g_pick_sel < g_pick_top) g_pick_top = g_pick_sel;
    if (g_pick_sel >= g_pick_top + PICK_VIS) g_pick_top = g_pick_sel - PICK_VIS + 1;
    int vis = total < PICK_VIS ? total : PICK_VIS;
    mutexLock(&g_do_lock);
    int state = g_mypl_state;
    bool note = state != 2 || g_mypl.count == 0;  // a line under the rows: loading, failed or none
    int w = 600, rh = 56, h = 104 + (vis + (note ? 1 : 0)) * rh + 8, x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2 - 20;
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(140 * a));
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_PICK_CLOSE, 0);
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    drawArt(g_pick_item.cover, x + 20, y + 20, 56, false);
    gfxText(x + 90, y + 22, 22, FONT_BOLD, C_TEXT, "Add to playlist");
    gfxTextFit(x + 90, y + 52, 17, FONT_REGULAR, C_DIM, g_pick_item.title, w - 110);
    for (int k = 0; k < vis; k++) {
        int i = g_pick_top + k, ry = y + 92 + k * rh;
        bool sel = i == g_pick_sel;
        if (sel) gfxRoundRect(x + 10, ry, w - 20, rh - 6, 12, C_ACCENT_DARK);
        if (i == 0) {
            gfxTextV(x + 30, ry, rh - 6, 22, FONT_BOLD, sel ? C_TEXT : C_ACCENT, "+  New playlist");
        } else if (i - 1 < g_mypl.count) {
            const Item *p = &g_mypl.items[i - 1];
            char n[24];
            snprintf(n, sizeof n, "%.20s", p->subtitle);  // "12 tracks"
            char *dot = strstr(n, "  ");
            if (dot) *dot = 0;
            int nw = gfxTextWidth(17, FONT_REGULAR, n);
            gfxTextV(x + w - 30 - nw, ry, rh - 6, 17, FONT_REGULAR, C_DIM, n);
            gfxTextFit(x + 30, ry + 13, 22, sel ? FONT_BOLD : FONT_REGULAR, C_TEXT, p->title, w - 90 - nw);
        }
        hit(x + 10, ry, w - 20, rh - 6, ACT_PICK_ROW, i);
    }
    if (note) {
        char t[300];
        if (state == -1) snprintf(t, sizeof t, "Couldn't get your playlists: %.200s", g_mypl_err);
        else if (state == 2) snprintf(t, sizeof t, "You haven't made any playlists yet");
        else snprintf(t, sizeof t, "Getting your playlists...");
        gfxTextFit(x + 30, y + 92 + vis * rh + 14, 18, FONT_REGULAR, state == -1 ? C_ERR : C_DIM, t, w - 60);
    }
    mutexUnlock(&g_do_lock);
    if (total > PICK_VIS) {  // where in the list
        int track = vis * rh - 6, bar = track * PICK_VIS / total;
        gfxRect(x + w - 6, y + 92 + (track - bar) * g_pick_top / (total - PICK_VIS), 3, bar, C_DIM);
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

// The Queue screen, as TIDAL has it: now playing, "Next in queue", then "Next from: <list>".
#define Q_X 90
#define Q_W 1100
#define Q_TOP 100
#define Q_BOTTOM 604
#define Q_ROW 68

static void drawQueue(void)
{
    PlayerStatus ps;
    playerStatus(&ps);
    int nu = ps.queue_count, nc = playerQueueItems(QUEUE_CONTEXT, 0, NULL, 0), total = nu + nc;
    if (g_q_sel >= total) g_q_sel = total > 0 ? total - 1 : 0;
    if (nu == 0) g_q_head = false;
    gfxClear(C_BG);
    // Content y (before scrolling) of each part.
    const int np_y = 0, uq_head = 136, uq_y = uq_head + 40;
    int ctx_head = nu ? uq_y + nu * Q_ROW + 20 : uq_head, ctx_y = ctx_head + 40;
    int content_h = ctx_y + nc * Q_ROW + 10;
    // Keep the selection in view when it moves.
    static int last_sel = -1, last_total = -1;
    bool focus = !g_focus_bar && !g_q_head;
    if (total && (g_q_sel != last_sel || total != last_total) && focus) {
        int iy = g_q_sel < nu ? uq_y + g_q_sel * Q_ROW : ctx_y + (g_q_sel - nu) * Q_ROW;
        int area = Q_BOTTOM - Q_TOP;
        if (iy - 40 < g_q_scroll_target) g_q_scroll_target = (float)(iy - 40);
        if (iy + Q_ROW > g_q_scroll_target + area) g_q_scroll_target = (float)(iy + Q_ROW - area);
        if (g_q_sel == 0) g_q_scroll_target = 0;
    }
    last_sel = g_q_sel;
    last_total = total;
    float maxs = (float)(content_h - (Q_BOTTOM - Q_TOP));
    if (g_q_scroll_target > maxs) g_q_scroll_target = maxs;
    if (g_q_scroll_target < 0) g_q_scroll_target = 0;
    g_q_scroll += (g_q_scroll_target - g_q_scroll) * 0.35f;
    if (fabsf(g_q_scroll_target - g_q_scroll) < 0.5f) g_q_scroll = g_q_scroll_target;
    int oy = Q_TOP - (int)g_q_scroll;
    hit(0, Q_TOP, SCREEN_W, Q_BOTTOM - Q_TOP, ACT_Q_AREA, 0);

    // Now playing
    gfxText(Q_X, oy + np_y, 16, FONT_BOLD, C_DIM, "NOW PLAYING");
    if (ps.track.id[0]) {
        int y = oy + np_y + 32;
        drawArt(ps.track.cover, Q_X, y, 76, false);
        gfxTextFit(Q_X + 96, y + 8, 26, FONT_BOLD, C_ACCENT, ps.track.title, Q_W - 220);
        gfxTextFit(Q_X + 96, y + 44, 18, FONT_REGULAR, C_DIM, ps.track.subtitle, Q_W - 220);
        hit(Q_X - 10, y - 4, Q_W + 20, 84, ACT_OPEN_PLAYER, 0);
    } else {
        gfxTextV(Q_X, oy + np_y + 32, 76, 20, FONT_REGULAR, C_DIM, "Nothing playing");
    }
    // One section's rows; only the ones on screen are copied out of the player.
    for (int sec = 0; sec < 2; sec++) {
        int n = sec == QUEUE_USER ? nu : nc, head = sec == QUEUE_USER ? uq_head : ctx_head;
        int y0 = sec == QUEUE_USER ? uq_y : ctx_y, base = sec == QUEUE_USER ? 0 : nu;
        if (sec == QUEUE_USER && !n) continue;
        char title[200];
        if (sec == QUEUE_USER) snprintf(title, sizeof title, "NEXT IN QUEUE");
        else snprintf(title, sizeof title, "NEXT FROM: %s", ps.context[0] ? ps.context : "THIS LIST");
        for (char *c = title; *c; c++)
            if (*c >= 'a' && *c <= 'z') *c -= 32;
        gfxTextFit(Q_X, oy + head + 10, 16, FONT_BOLD, C_DIM, title, Q_W - 260);
        if (!n) {
            gfxText(Q_X, oy + head + 44, 20, FONT_REGULAR, C_DIM,
                    nu ? "Nothing more after the queue." : "Nothing else to play. Hold A on a track to queue it.");
            continue;
        }
        int first = ((int)g_q_scroll - y0) / Q_ROW - 1, last = first + (Q_BOTTOM - Q_TOP) / Q_ROW + 3;
        if (first < 0) first = 0;
        if (last > n) last = n;
        static Item rows[16];
        int cnt = last - first > 16 ? 16 : last - first;
        if (cnt > 0) playerQueueItems(sec, first, rows, cnt);
        for (int r = 0; r < cnt; r++) {
            int i = first + r, k = base + i, y = oy + y0 + i * Q_ROW;
            if (y + Q_ROW < Q_TOP - 10 || y > Q_BOTTOM) continue;
            Item *it = &rows[r];
            bool sel = k == g_q_sel && focus;
            if (sel) gfxRoundRect(Q_X - 10, y, Q_W + 20, Q_ROW - 6, 10, C_ACCENT_DARK);
            float hf = sel ? holdFrac() : 0;
            if (hf > 0) gfxRoundRect(Q_X, y + Q_ROW - 13, (int)(Q_W * hf), 4, 2, C_ACCENT);
            drawArt(it->cover, Q_X, y + 5, 52, false);
            char t[16] = "";
            int dw = 0;
            if (it->duration) {
                fmtTime(it->duration, t, sizeof t);
                dw = gfxTextWidth(16, FONT_REGULAR, t);
                gfxText(Q_X + Q_W - dw, y + 20, 16, FONT_REGULAR, C_DIM, t);
            }
            gfxTextFit(Q_X + 68, y + 6, 21, FONT_REGULAR, C_TEXT, it->title, Q_W - 90 - dw);
            gfxTextFit(Q_X + 68, y + 34, 16, FONT_REGULAR, C_DIM, it->subtitle, Q_W - 90 - dw);
            if (y + Q_ROW > Q_TOP && y < Q_BOTTOM) hit(Q_X - 10, y, Q_W + 20, Q_ROW - 6, ACT_Q_ITEM, k);
        }
    }
    // Header over the rows scrolled under it.
    gfxRect(0, 0, SCREEN_W, Q_TOP - 6, C_BG);
    hit(0, 0, SCREEN_W, Q_TOP - 6, ACT_NONE, 0);
    int bkw = drawBackPill(26, 28, 40, C_SEL);
    hit(16, 16, bkw + 20, 64, ACT_Q_BACK, 0);
    gfxText(26 + bkw + 16, 26, 34, FONT_BOLD, C_TEXT, "Queue");
    if (nu) {
        const char *cl = "Clear queue";
        int cw = gfxTextWidth(18, FONT_BOLD, cl) + 48, cx = Q_X + Q_W - cw;
        bgOfRing = C_BG;
        if (g_q_head && !g_focus_bar) focusRing(cx, 30, cw, 40, 20);
        gfxRoundRect(cx, 30, cw, 40, 20, C_SEL);
        gfxTextC(cx, 30, cw, 40, 18, FONT_BOLD, C_TEXT, cl);
        hit(cx - 4, 20, cw + 8, 60, ACT_Q_CLEAR, 0);
    }
}

// A press of A on an item: a quick press does what A always did (when let go); held for
// HOLD_S it opens the popup instead. 0 nothing yet, 1 a quick press, 2 held long enough.
static int holdA(u64 held, u64 pressed)
{
    if (g_hold_frame + 1 != g_frame) g_hold_at = 0;  // not on an item last frame: start over
    g_hold_frame = g_frame;
    u64 now = armGetSystemTick();
    if (pressed & HidNpadButton_A) {
        g_hold_at = now;
        g_hold_fired = false;
        return 0;
    }
    if (!g_hold_at) return 0;
    if (!(held & HidNpadButton_A)) {
        bool quick = !g_hold_fired;
        g_hold_at = 0;
        return quick ? 1 : 0;
    }
    if (!g_hold_fired && armTicksToNs(now - g_hold_at) >= (u64)(HOLD_S * 1e9f)) {
        g_hold_fired = true;
        return 2;
    }
    return 0;
}

static void doAction(int act, int arg)
{
    View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
    switch (act) {
    case ACT_MENU:
        g_menu = arg;
        g_focus_list = arg != MENU_SEARCH && arg != MENU_ACCOUNT && arg != MENU_EXIT;
        openMenu(arg);
        break;
    case ACT_ITEM:
        g_focus_list = true;
        activateItem(v, arg);
        break;
    case ACT_BACK:
        if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
        break;
    case ACT_PLAYPAUSE: playerToggle(); break;
    case ACT_SHUFFLE:
        g_shuffle = !g_shuffle;
        playerSetShuffle(g_shuffle);
        saveSettings();
        toast(g_shuffle ? "Shuffle on" : "Shuffle off");
        break;
    case ACT_REPEAT:
        g_repeat = (g_repeat + 1) % 3;
        playerSetRepeat(g_repeat);
        saveSettings();
        toast(g_repeat == REPEAT_ONE ? "Repeat one" : g_repeat == REPEAT_ALL ? "Repeat all" : "Repeat off");
        break;
    case ACT_PLAY_ALL:
    case ACT_SHUFFLE_ALL:
        if (viewHasPlayButtons(v)) {
            g_shuffle = act == ACT_SHUFFLE_ALL;
            playerSetShuffle(g_shuffle);
            saveSettings();
            playerPlayList(v->list.items, v->list.count, -1);
            playerSetContextName(v->title);
            g_focus_list = true;
            LOG("ui: %s %s", g_shuffle ? "shuffle" : "play", v->title);
        }
        break;
    case ACT_SETTING:
        g_focus_list = true;
        if (g_set_sel != arg) g_set_col = 0;
        g_set_sel = arg;
        break;
    case ACT_NORM:
        g_focus_list = true;
        g_set_sel = 1;
        g_set_col = (arg + 2) % 3;
        settingChange(1, arg);
        break;
    case ACT_THEME:
        g_focus_list = true;
        g_set_sel = 2;
        g_set_col = arg;
        themeSet(arg);
        saveSettings();
        LOG("ui: theme %s", themeName(arg));
        break;
    case ACT_EQ_SAVE: eqSaveOrDelete(); break;
    case ACT_CTL_OPEN:
        g_ctl_page = true;
        g_ctl_sel = 0;
        g_ctl_listen = false;
        g_focus_list = true;
        break;
    case ACT_CTL_BACK:
        g_ctl_page = g_ctl_listen = false;
        g_set_sel = 3;
        g_set_col = 0;
        break;
    case ACT_CTL_ROW:
        g_focus_list = true;
        if (arg >= BIND_COUNT) {
            memcpy(g_bind, BIND_DEFAULTS, sizeof g_bind);
            saveSettings();
            toast("Controls reset");
        } else {
            g_ctl_listen = true;
        }
        g_ctl_sel = arg;
        break;
    case ACT_NEXT: playerNext(); break;
    case ACT_PREV: playerPrev(); break;
    case ACT_SS:
        g_focus_list = true;
        g_set_sel = SET_ROW_SS;
        g_set_col = arg;
        ssSettingChange(arg);
        break;
    case ACT_QUEUE_OPEN:
        if (g_screen != SCREEN_QUEUE) {
            g_queue_back = g_screen;
            g_q_sel = 0;
            g_q_head = false;
            g_q_scroll = g_q_scroll_target = 0;
        }
        g_focus_bar = g_seek_grab = false;
        g_drag_seek = -1;
        g_screen = SCREEN_QUEUE;
        break;
    case ACT_Q_BACK:
        g_focus_bar = false;
        g_screen = g_queue_back == SCREEN_QUEUE ? SCREEN_BROWSE : g_queue_back;
        break;
    case ACT_Q_CLEAR:
        playerQueueClear();
        g_q_head = false;
        g_q_sel = 0;
        toast("Queue cleared");
        break;
    case ACT_Q_ITEM: queueActivate(arg); break;
    case ACT_POP_PICK: popPick(arg); break;
    case ACT_POP_CLOSE: g_pop = POP_NONE; break;
    case ACT_PICK_ROW:
        g_pick_sel = arg;
        pickChoose(arg);
        break;
    case ACT_PICK_CLOSE: g_pick = false; break;
    case ACT_LIKE: {
        PlayerStatus ps;
        playerStatus(&ps);
        if (ps.track.id[0]) {
            Item t = ps.track;
            t.kind = ITEM_TRACK;
            likeToggle(&t);
        }
        break;
    }
    case ACT_OPEN_PLAYER:
        if (g_screen != SCREEN_PLAYER && g_screen != SCREEN_VIS) g_full_return = g_screen;
        g_screen = SCREEN_PLAYER;
        break;
    case ACT_CLOSE:
        g_focus_bar = g_seek_grab = false;
        g_drag_seek = -1;
        g_screen = g_screen == SCREEN_VIS ? SCREEN_PLAYER : g_full_return; break;
    case ACT_VIS: g_screen = SCREEN_VIS; break;
    case ACT_VIS_UI:
        g_vis_ui_until = armGetSystemTick() > g_vis_ui_until ? armGetSystemTick() + armNsToTicks(4000000000ull) : 0;
        break;
    case ACT_VIS_STYLE:
        g_vis_style = arg;
        g_vis_ui_until = armGetSystemTick() + armNsToTicks(4000000000ull);
        g_vis_fresh = true;
        saveSettings();
        break;
    case ACT_SORT_MENU:
        g_sort_menu = !g_sort_menu;
        if (v) g_sort_sel = g_sort[v->job < JOB_KINDS ? v->job : 0];
        break;
    case ACT_SORT_CLOSE: g_sort_menu = false; break;
    case ACT_EQ_PRESET:
        eqUsePreset(arg);
        g_eq_row = 1, g_eq_col = arg;
        break;
    case ACT_EQ_TOGGLE:
        if (g_screen == SCREEN_BROWSE) g_focus_list = true, g_set_sel = 0, g_set_col = 1;
        g_eq_on = !g_eq_on;
        eqApply();
        saveSettings();
        break;
    case ACT_EQ_OPEN:
        g_eq_row = 2;
        g_eq_grab = false;
        if (g_screen != SCREEN_EQ) g_eq_back = g_screen;
        g_screen = SCREEN_EQ;
        break;
    case ACT_EQ_BACK:
        g_screen = g_eq_back;
        saveSettings();
        break;
    case ACT_SORT_PICK:
        if (v) pickSort(v, arg);
        break;
    case ACT_KEY:
        g_kbd_sel = arg;
        kbdPress(arg);
        break;
    case ACT_LOGIN_QUICK:
    case ACT_LOGIN_RETRY:
        mutexLock(&g_job_lock);
        memset(&g_login, 0, sizeof g_login);
        g_login_result = 0;
        mutexUnlock(&g_job_lock);
        submit(JOB_LOGIN_START, NULL, -1);
        break;
    default: break;
    }
}

static double seekFromX(const Hit *h, int x, double duration)
{
    int bx = h->x + 10, bw = h->w - 20;
    double f = (double)(x - bx) / bw;
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    return f * duration;
}

static const Hit *seekHit(void)
{
    for (int i = g_hit_count - 1; i >= 0; i--)
        if (g_hits[i].act == ACT_SEEK) return &g_hits[i];
    return NULL;
}

static void handleTouch(void)
{
    HidTouchScreenState ts = {0};
    bool touching = hidGetTouchScreenStates(&ts, 1) && ts.count > 0;
    int x = 0, y = 0;
    if (touching) {
        x = (int)ts.touches[0].x;
        y = (int)ts.touches[0].y;
        // Switch 2's screen may report 1920x1080 coordinates.
        static bool big;
        if (x > SCREEN_W || y > SCREEN_H) big = true;
        if (big) {
            x = x * 2 / 3;
            y = y * 2 / 3;
        }
    }
    View *v = (g_screen == SCREEN_BROWSE && g_view_count) ? &g_views[g_view_count - 1] : NULL;
    Touch *t = &g_touch;
    if (touching && !t->down) {
        const Hit *h = hitAt(x, y);
        *t = (Touch){true, x, y, x, y, false, h ? h->act : ACT_NONE, v ? v->scroll_target : 0, 0, y, h ? h->arg : 0};
        t->t0 = armGetSystemTick();
        if (g_screen == SCREEN_QUEUE) t->start_scroll = g_q_scroll_target;
        else if (v && g_settings_page) t->start_scroll = g_set_scroll_target;
        if (t->act == ACT_EQ_BAND) eqSetBand(t->arg, eqDbFromY(y));
        LOG("touch: down %d,%d (raw %u,%u) on %d", x, y, ts.touches[0].x, ts.touches[0].y, t->act);
        if (t->act == ACT_SEEK) {
            PlayerStatus ps;
            playerStatus(&ps);
            if (ps.duration > 0) g_drag_seek = seekFromX(h, x, ps.duration);
        }
        return;
    }
    if (touching) {
        t->x = x;
        t->y = y;
        if (abs(x - t->sx) > 16 || abs(y - t->sy) > 16) t->moved = true;
        if (!t->moved && !t->long_fired && !g_pop && (t->act == ACT_ITEM || t->act == ACT_Q_ITEM) &&
            armTicksToNs(armGetSystemTick() - t->t0) >= (u64)(HOLD_S * 1e9f)) {
            t->long_fired = true;
            if (t->act == ACT_ITEM) popForItem(v, t->arg);
            else popForQueue(t->arg);
        }
        bool settings_drag = v && g_settings_page && !g_ctl_page;
        if (t->long_fired) {
        } else if (t->moved && g_screen == SCREEN_QUEUE) {
            g_q_scroll_target = t->start_scroll - (float)(y - t->sy);
            g_q_scroll = g_q_scroll_target;
        } else if (t->moved && settings_drag) {
            g_set_scroll_target = t->start_scroll - (float)(y - t->sy);
            if (g_set_scroll_target < 0) g_set_scroll_target = 0;
            if (g_set_scroll_target > settingScrollMax()) g_set_scroll_target = settingScrollMax();
            g_set_scroll = g_set_scroll_target;
        } else if (t->act == ACT_EQ_BAND) {
            eqSetBand(t->arg, eqDbFromY(y));
        } else if (t->act == ACT_SEEK) {
            const Hit *h = seekHit();
            PlayerStatus ps;
            playerStatus(&ps);
            if (h && ps.duration > 0) g_drag_seek = seekFromX(h, x, ps.duration);
        } else if (t->moved && v && (t->act == ACT_LIST_AREA || t->act == ACT_ITEM)) {
            v->scroll_target = t->start_scroll - (float)(y - t->sy);
            clampScroll(v);
            v->scroll = v->scroll_target;
            t->vel = (float)(t->last_y - y);
        }
        t->last_y = y;
        return;
    }
    if (t->down) {
        t->down = false;
        if (t->act == ACT_EQ_BAND) {
            saveSettings();
            return;
        }
        if (t->act == ACT_SEEK) {
            if (g_drag_seek >= 0) {
                LOG("touch: seek to %.1f", g_drag_seek);
                playerSeek(g_drag_seek);
            }
            g_drag_seek = -1;
            return;
        }
        if (t->long_fired) {
            t->vel = 0;
        } else if (!t->moved) {
            t->vel = 0;
            const Hit *h = hitAt(t->sx, t->sy);
            if (g_kbd) {
                if (h && h->act == ACT_KEY) doAction(h->act, h->arg);
                else if (t->sy < 240) g_kbd = false;
            } else if (h && h->act != ACT_LIST_AREA && h->act != ACT_Q_AREA) {
                doAction(h->act, h->arg);
            }
        }
    }
    if (v && fabsf(t->vel) > 0.5f) {
        v->scroll_target += t->vel;
        clampScroll(v);
        v->scroll = v->scroll_target;
        t->vel *= 0.94f;
    }
}

static void moveSelection(View *v, int delta)
{
    int n = v->list.count;
    if (!n) return;
    int s = v->sel + delta;
    if (s < 0) s = 0;
    if (s >= n) s = n - 1;
    v->sel = s;
    keepSelectionVisible(v);
}

// ---------------------------------------------------------------- universal controls

static int barCount(void) { return BAR_VIS + 1; }

static void barFocus(bool on)
{
    if (g_seek_grab && !on) g_drag_seek = -1;
    g_seek_grab = false;
    if (on && !g_focus_bar) g_bar_sel = BAR_PLAY;
    g_focus_bar = on;
}

static void barInput(u64 down)
{
    if (g_seek_grab) {
        PlayerStatus ps;
        playerStatus(&ps);
        if (down & HidNpadButton_AnyLeft) g_drag_seek -= 5;
        if (down & HidNpadButton_AnyRight) g_drag_seek += 5;
        if (g_drag_seek < 0) g_drag_seek = 0;
        if (ps.duration > 0 && g_drag_seek > ps.duration - 1) g_drag_seek = ps.duration - 1;
        if (down & HidNpadButton_A) {  // drop it
            playerSeek(g_drag_seek);
            g_drag_seek = -1;
            g_seek_grab = false;
        }
        if (down & HidNpadButton_B) {  // put it back
            g_drag_seek = -1;
            g_seek_grab = false;
        }
        return;
    }
    int n = barCount();
    if ((down & HidNpadButton_AnyLeft) && g_bar_sel > 0) g_bar_sel--;
    else if ((down & HidNpadButton_AnyLeft) && g_screen == SCREEN_BROWSE) {
        barFocus(false);
        g_focus_list = false;
        return;
    }
    if ((down & HidNpadButton_AnyRight) && g_bar_sel < n - 1) g_bar_sel++;
    if (down & HidNpadButton_A) {
        if (g_bar_sel == BAR_SEEK) {
            PlayerStatus ps;
            playerStatus(&ps);
            if (ps.duration > 0) {
                g_seek_grab = true;
                g_drag_seek = ps.position;
            }
        } else {
            static const int acts[] = {ACT_NONE, ACT_SHUFFLE, ACT_PREV, ACT_PLAYPAUSE, ACT_NEXT, ACT_REPEAT, ACT_LIKE,
                                       ACT_QUEUE_OPEN, ACT_OPEN_PLAYER};
            int sel = g_bar_sel;
            doAction(sel == BAR_VIS && g_screen == SCREEN_PLAYER ? ACT_VIS : acts[sel], 0);
            if (sel == BAR_VIS || sel == BAR_QUEUE) barFocus(false);
        }
    }
    if (g_screen == SCREEN_PLAYER) {
        // Up to the position bar, Down back to the buttons, B closes the player.
        if ((down & HidNpadButton_AnyUp) && g_bar_sel != BAR_SEEK) g_bar_sel = BAR_SEEK;
        else if ((down & HidNpadButton_AnyDown) && g_bar_sel == BAR_SEEK) g_bar_sel = BAR_PLAY;
        if (down & HidNpadButton_B) {
            barFocus(false);
            doAction(ACT_CLOSE, 0);
        }
        return;
    }
    if (down & (HidNpadButton_B | HidNpadButton_AnyUp)) barFocus(false);
}

// Minus: fullscreen player, then the bars visualiser, then Orbit, then back.
static void cycleFullscreen(void)
{
    if (g_screen == SCREEN_PLAYER) {
        g_screen = SCREEN_VIS;  // the style used last; Left/Right change it there
    } else if (g_screen == SCREEN_VIS) {
        g_screen = g_full_return;
    } else {
        g_full_return = g_screen;
        g_screen = SCREEN_PLAYER;
    }
}

// Full-screen page changes crossfade: the frame shown last is kept when the page changes and mixed
// over the new page for PAGE_FADE_S.
static float g_page_t = 1.f;
static u64 g_page_key;

static u64 pageKey(void)
{
    u64 k = 1469598103934665603ull ^ (u64)(g_screen + 1);
    if (g_screen == SCREEN_BROWSE) {
        const View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
        k = k * 1099511628211ull ^ (u64)(g_settings_page * 2 + g_ctl_page + 1);
        if (v && !g_settings_page) {
            k = k * 1099511628211ull ^ (u64)(g_view_count * 64 + v->job);
            for (const char *c = v->arg; *c; c++) k = (k ^ (u8)*c) * 1099511628211ull;
        }
    }
    return k;
}

static void pageFadeBegin(void)
{
    u64 k = pageKey();
    if (k == g_page_key) return;
    if (g_page_key) {
        gfxPageCapture();  // the canvas still holds the last frame of the old page
        g_page_t = 0.f;
    }
    g_page_key = k;
}

static void pageFadeEnd(void)
{
    if (g_page_t >= PAGE_FADE_S) return;
    g_page_t += g_dt;
    float t = fminf(1.f, g_page_t / PAGE_FADE_S);
    t = t * t * (3.f - 2.f * t);
    gfxPageBlend((int)((1.f - t) * 255.f));
}

static float g_sort_a;  // sort menu fade

static void drawScreen(void)
{
    View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
    pageFadeBegin();
    if (g_screen != SCREEN_BROWSE) g_sort_a = 0.f;
    switch (g_screen) {
    case SCREEN_PLAYER: drawPlayer(); break;
    case SCREEN_VIS:
        drawVis(g_vis_fresh);
        g_vis_fresh = false;
        break;
    case SCREEN_EQ:
        drawEq();
        drawNowPlaying();
        break;
    case SCREEN_QUEUE:
        drawQueue();
        drawNowPlaying();
        break;
    default:
        gfxClear(C_BG);
        drawBrowse();
        drawNowPlaying();
        if (fadeTo(&g_sort_a, g_sort_menu && v) > 0.f && v) {
            g_hit_off = !g_sort_menu;
            drawSortMenu(v, g_sort_a);
            g_hit_off = false;
        }
        break;
    }
    pageFadeEnd();
}

// ---------------------------------------------------------------- screensaver

static bool g_ss_active, g_ss_fresh;
static int g_ss_cur;       // the style showing (Random picks one each time)
static u64 g_ss_last_input;

static void ssStart(void)
{
    g_ss_active = g_ss_fresh = true;
    g_ss_cur = g_ss_style == SS_RANDOM ? (int)(randomGet64() % VIS_STYLES) : g_ss_style;
    LOG("ui: screensaver on: %s", ssStyleName(g_ss_cur));
}

static void ssDraw(void)
{
    PlayerStatus ps;
    playerStatus(&ps);
    (void)ps;
    g_hit_count = 0;
    // The visualiser, drawn as the Visualiser screen draws it (without its style labels); with
    // nothing playing it idles.
    int keep_style = g_vis_style;
    u64 keep_name = g_vis_name_at, keep_ui = g_vis_ui_until;
    g_vis_style = g_ss_cur;
    g_vis_name_at = g_vis_ui_until = 0;
    drawVis(g_ss_fresh);
    g_vis_style = keep_style;
    g_vis_name_at = keep_name;
    g_vis_ui_until = keep_ui;
    g_ss_fresh = false;
}

// ---------------------------------------------------------------- main

static void initSockets(void)
{
    SocketInitConfig c = *socketGetDefaultInitConfig();
    c.tcp_tx_buf_size = 0x20000;
    c.tcp_rx_buf_size = 0x40000;
    c.tcp_tx_buf_max_size = 0x80000;
    c.tcp_rx_buf_max_size = 0x100000;
    c.sb_efficiency = 8;
    c.num_bsd_sessions = 8;
    c.bsd_service_type = BsdServiceType_Auto;
    if (R_FAILED(socketInitialize(&c))) socketInitializeDefault();
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    romfsInit();
    initSockets();
    nifmInitialize(NifmServiceType_User);
    harnessInit(VERSION_STRING);
    netInit();
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();
    appletSetMediaPlaybackState(true);
    // The system turns our audio down while a library applet (the keyboard) is
    // shown over us. Keep it at full level instead.
    {
        float mv = -1, lv = -1;
        appletGetExpectedMasterVolume(&mv, &lv);
        Result r1 = appletSetTransparentVolumeRate(1.0f);
        Result r2 = appletSetExpectedMasterVolume(1.0f, 1.0f);
        LOG("audio: master vol was %.2f/%.2f; transparent rate rc=0x%x, expected rc=0x%x", mv, lv, r1, r2);
    }

    bool gfx_ok = gfxInit();
    bool audio_ok = playerInit();
    playerProbeAudio();
    bool signed_in = tidalInit();
    artInit();
    LOG("init: gfx %d audio %d signed_in %d lossless %d ip %s", gfx_ok, audio_ok, signed_in, tidalIsLossless(),
        harnessAddress());
    useBestQuality();
    remove(APP_DIR "/history.json");  // a 0.3 test build kept one; TIDAL's history is used instead
    loadSettings();
    tidalSetProgress(onProgress, NULL);

    mutexInit(&g_job_lock);
    condvarInit(&g_job_cv);
    g_worker_run = true;
    threadCreate(&g_worker, workerMain, NULL, NULL, 0x40000, 0x2C, -2);
    threadStart(&g_worker);
    mutexInit(&g_do_lock);
    condvarInit(&g_do_cv);
    g_do_run = true;
    threadCreate(&g_do_thread, doMain, NULL, NULL, 0x40000, 0x2C, -2);
    threadStart(&g_do_thread);
    if (signed_in) {
        DoJob j = {.kind = DO_FAV_LOAD};
        doPost(&j);
    }

    bool login_waiting = false;
    int login_result = 0;
    u64 next_poll = 0;
    if (signed_in) {
        g_screen = SCREEN_BROWSE;
        openView("My Tracks", JOB_FAV_TRACKS, NULL, true);
    } else {
        submit(JOB_LOGIN_START, NULL, -1);
        login_waiting = true;
    }

    u64 prev = 0, repeat_at = 0;
    while (appletMainLoop() && !harnessQuitRequested()) {
        themeFrame();
        g_frame++;
        padUpdate(&pad);
        artFrame();
        u64 held = padGetButtons(&pad) | harnessHeldButtons();
        u64 down = held & ~prev;
        u64 fresh = down;
        u64 now = armGetSystemTick();
        {
            static u64 last;
            g_dt = last ? fminf(0.1f, armTicksToNs(now - last) / 1e9f) : 0.016f;
            last = now;
        }
        u64 rep_mask = HidNpadButton_AnyUp | HidNpadButton_AnyDown | HidNpadButton_AnyLeft | HidNpadButton_AnyRight;
        if (down & rep_mask) repeat_at = now + armNsToTicks(380000000ull);
        else if ((held & rep_mask) && now >= repeat_at) {
            down |= held & rep_mask;
            repeat_at = now + armNsToTicks(70000000ull);
        }
        prev = held;

        // Screensaver: starts after g_ss_min minutes with no buttons, stick or touch; the input
        // that wakes it is swallowed (buttons until let go, a touch until lifted).
        bool skip_touch = false;
        {
            static u64 swallow;
            static bool swallow_touch;
            HidTouchScreenState sst = {0};
            bool touching = hidGetTouchScreenStates(&sst, 1) && sst.count > 0;
            if (!g_ss_last_input || held || touching) g_ss_last_input = now;
            if (g_ss_active) {
                if (held || touching || !g_ss_on) {
                    g_ss_active = false;
                    swallow = held;
                    swallow_touch = touching;
                    g_hold_at = 0;
                    LOG("ui: screensaver off");
                } else {
                    gfxSetLowRes(true);  // like the Visualiser screen: 1080p keeps it at 60 fps
                    ssDraw();
                    gfxEndFrame();
                    continue;
                }
            }
            swallow &= held;
            down &= ~swallow;
            fresh &= ~swallow;
            if (swallow_touch && !touching) swallow_touch = false;
            skip_touch = swallow_touch;
            if (SETTING_ROWS > SET_ROW_SS && g_ss_on && g_screen != SCREEN_LOGIN && g_screen != SCREEN_VIS && !g_kbd &&
                now - g_ss_last_input >= armNsToTicks((u64)g_ss_min * 60000000000ull))
                ssStart();
        }
        if (((down & HidNpadButton_Plus) && !g_kbd) || g_quit) break;

        // Touch uses the targets of the frame drawn last.
        if (!skip_touch) handleTouch();

        {
            static int last_screen;
            if (g_screen == SCREEN_VIS && last_screen != SCREEN_VIS) {
                g_vis_fresh = true;
                g_vis_name_at = armGetSystemTick();  // say which one it is, and that it can change
            }
            last_screen = g_screen;
            // The visualisers redraw the whole screen every frame: 1080p keeps them smooth on a 4K canvas.
            gfxSetLowRes(g_screen == SCREEN_VIS);
            if (g_screen != SCREEN_PLAYER) gfxSnapshotDrop();
        }

        mutexLock(&g_job_lock);
        if (g_partial_count) {
            int vi = g_partial_view;
            if (vi >= 0 && vi < g_view_count && g_views[vi].seq == g_partial_seq) {
                View *v = &g_views[vi];
                Item *n = realloc(v->list.items, sizeof(Item) * (size_t)(v->list.count + g_partial_count));
                if (n) {
                    bool first = v->list.count == 0;
                    memcpy(n + v->list.count, g_partial, sizeof(Item) * (size_t)g_partial_count);
                    v->list.items = n;
                    v->list.count += g_partial_count;
                    v->list.total = g_partial_total;
                    v->more = v->list.count < v->list.total;
                    viewSort(v);
                    if (first) v->sel = 0;  // a new list starts at the top of its sort
                }
            }
            g_partial_count = 0;
        }
        if (g_done) {
            g_done = false;
            Job j = g_done_job;
            if (j.kind == JOB_LOGIN_START || j.kind == JOB_LOGIN_POLL) {
                login_waiting = false;
                login_result = g_login_result;
                if (login_result == 1) {
                    signed_in = true;
                    useBestQuality();
                } else if (login_result == -2) {
                    login_result = 0;
                    memset(&g_login, 0, sizeof g_login);
                    mutexUnlock(&g_job_lock);
                    submit(JOB_LOGIN_START, NULL, -1);
                    mutexLock(&g_job_lock);
                    login_waiting = true;
                } else if (login_result == 0) {
                    next_poll = now + armNsToTicks((u64)(g_login.interval ? g_login.interval : 3) * 1000000000ull);
                }
            } else if (j.view == JOB_VIEW_QUEUE && j.seq == g_qadd_seq) {
                int n = playerQueueAdd(g_done_list.items, g_done_list.count, g_qadd_next);
                char msg[300];
                if (n && g_qadd_next) snprintf(msg, sizeof msg, "Playing next: %d track%s", n, n == 1 ? "" : "s");
                else if (n) snprintf(msg, sizeof msg, "Added %d track%s to queue", n, n == 1 ? "" : "s");
                else snprintf(msg, sizeof msg, "Couldn't get the tracks of %s", g_qadd_name);
                toast(msg);
            } else if (j.view >= 0 && j.view < g_view_count && g_views[j.view].seq == j.seq) {
                View *v = &g_views[j.view];
                char sel_id[64] = "";
                if (v->sel < v->list.count) snprintf(sel_id, sizeof sel_id, "%s", v->list.items[v->sel].id);
                itemListFree(&v->list);
                v->list = g_done_list;
                g_done_list = (ItemList){0};
                v->loading = false;
                v->more = false;
                v->sel = -1;  // sort without following any item
                viewSort(v);
                v->sel = 0;
                for (int i = 0; sel_id[0] && i < v->list.count; i++)
                    if (strcmp(v->list.items[i].id, sel_id) == 0) v->sel = i;
                if (v->sel >= v->list.count) v->sel = 0;
                LOG("ui: %s: %d items%s%s", v->title, v->list.count, v->list.error[0] ? " - " : "", v->list.error);
            }
        }
        TidalLogin login = g_login;
        mutexUnlock(&g_job_lock);

        if (g_screen == SCREEN_LOGIN && signed_in && login_result == 1) {
            login_result = 0;
            g_screen = SCREEN_BROWSE;
            g_menu = 0;
            openView("My Tracks", JOB_FAV_TRACKS, NULL, true);
            DoJob j = {.kind = DO_FAV_LOAD};
            doPost(&j);
        }

        mutexLock(&g_do_lock);
        if (g_do_msg[0]) {
            toast(g_do_msg);
            g_do_msg[0] = 0;
        }
        mutexUnlock(&g_do_lock);

        g_hit_count = 0;
        if (g_kbd) {
            if (down & HidNpadButton_AnyLeft) kbdMove(-1, 0);
            if (down & HidNpadButton_AnyRight) kbdMove(1, 0);
            if (down & HidNpadButton_AnyUp) kbdMove(0, -1);
            if (down & HidNpadButton_AnyDown) kbdMove(0, 1);
            if (down & HidNpadButton_A) kbdPress(g_kbd_sel);
            if (down & HidNpadButton_Y) kbdPress(KEY_SPACE);
            if (down & HidNpadButton_L) kbdPress(KEY_SHIFT);
            if (down & (HidNpadButton_Plus | HidNpadButton_ZR)) kbdSubmit();
            if (down & HidNpadButton_B) {
                if (g_kbd_text[0]) kbdPress(KEY_BACK);
                else g_kbd = false;
            }
            char text[128];
            if (harnessTakeText(text, sizeof text)) {
                snprintf(g_kbd_text, sizeof g_kbd_text, "%s", text);
                kbdSubmit();
            }
            down = 0;  // the screen underneath gets no buttons
        }
        if (g_pop) {
            int n = popRows();
            if ((down & HidNpadButton_AnyUp) && g_pop_sel > 0) g_pop_sel--;
            if ((down & HidNpadButton_AnyDown) && g_pop_sel < n - 1) g_pop_sel++;
            if (fresh & HidNpadButton_A) popPick(g_pop_sel);
            else if (down & HidNpadButton_B) g_pop = POP_NONE;
            down = fresh = 0;  // the screen underneath gets no buttons
            g_hold_at = 0;
        }
        if (g_pick) {
            int n = pickRows();
            if ((down & HidNpadButton_AnyUp) && g_pick_sel > 0) g_pick_sel--;
            if ((down & HidNpadButton_AnyDown) && g_pick_sel < n - 1) g_pick_sel++;
            if (fresh & HidNpadButton_A) pickChoose(g_pick_sel);
            else if (down & HidNpadButton_B) g_pick = false;
            down = fresh = 0;
            g_hold_at = 0;
        }
        if (g_ctl_listen) {
            if (g_screen == SCREEN_BROWSE && g_settings_page && g_ctl_page) ctlCapture(down);
            else g_ctl_listen = false;
            down = 0;
        }
        if (g_screen != SCREEN_LOGIN && !g_sort_menu) {
            // The same buttons everywhere (remappable in Settings > Controls).
            if (down & g_bind[BIND_PLAY]) playerToggle();
            if ((down & g_bind[BIND_PREV]) && !g_seek_grab) playerPrev();
            if ((down & g_bind[BIND_NEXT]) && !g_seek_grab) playerNext();
            if (down & g_bind[BIND_FULL]) cycleFullscreen();
            bool has_bar = g_screen == SCREEN_BROWSE || g_screen == SCREEN_EQ || g_screen == SCREEN_PLAYER ||
                           g_screen == SCREEN_QUEUE;
            if (!has_bar) barFocus(false);
            if ((down & g_bind[BIND_BAR]) && has_bar && g_screen != SCREEN_PLAYER) barFocus(!g_focus_bar);
            if (g_screen == SCREEN_PLAYER && !g_focus_bar) barFocus(true);  // its controls always have the cursor
            if ((down & g_bind[BIND_SORT]) && g_screen == SCREEN_BROWSE) barFocus(false);  // ZL sorts from anywhere
            down &= ~(g_bind[BIND_PLAY] | g_bind[BIND_PREV] | g_bind[BIND_NEXT] | g_bind[BIND_FULL] | g_bind[BIND_BAR] |
                      0);
            if (g_focus_bar) {
                barInput(down);
                down = 0;  // the screen underneath gets nothing
            }
        }
        if (g_screen == SCREEN_LOGIN) {
            if (!login_waiting && login_result == 0 && login.device_code[0] && now >= next_poll) {
                submit(JOB_LOGIN_POLL, NULL, -1);
                login_waiting = true;
            }
            if ((down & HidNpadButton_B) && tidalSignedIn()) g_screen = SCREEN_BROWSE;
            if ((down & HidNpadButton_A) && login_result < 0) {
                login_result = 0;
                doAction(ACT_LOGIN_RETRY, 0);
                login_waiting = true;
            }
            pageFadeBegin();
            gfxClear(C_BG);
            drawLogin(login_waiting, &login, login_result);
            pageFadeEnd();
        } else if (g_screen == SCREEN_EQ) {
            int total = eqPresetTotal();
            if (g_eq_grab) {  // a band picked up
                if (down & HidNpadButton_AnyLeft) g_eq_sel = (g_eq_sel + EQ_BANDS - 1) % EQ_BANDS;
                if (down & HidNpadButton_AnyRight) g_eq_sel = (g_eq_sel + 1) % EQ_BANDS;
                if (down & HidNpadButton_AnyUp) eqSetBand(g_eq_sel, g_eq[g_eq_sel] + 0.5f);
                if (down & HidNpadButton_AnyDown) eqSetBand(g_eq_sel, g_eq[g_eq_sel] - 0.5f);
                if (down & (HidNpadButton_A | HidNpadButton_B)) {
                    g_eq_grab = false;
                    saveSettings();
                }
            } else if (g_eq_row == 2) {  // bands
                if (down & HidNpadButton_AnyLeft) g_eq_sel = (g_eq_sel + EQ_BANDS - 1) % EQ_BANDS;
                if (down & HidNpadButton_AnyRight) g_eq_sel = (g_eq_sel + 1) % EQ_BANDS;
                if (down & HidNpadButton_A) g_eq_grab = true;
                if (down & HidNpadButton_AnyUp) {
                    g_eq_row = 1;
                    int cur = eqPresetIndex();
                    g_eq_col = cur >= 0 ? cur : total;
                }
                if ((down & HidNpadButton_AnyDown) && (fresh & HidNpadButton_AnyDown)) barFocus(true);
                if (down & HidNpadButton_B) doAction(ACT_EQ_BACK, 0);
            } else if (g_eq_row == 1) {  // presets, then Save/Delete
                if ((down & HidNpadButton_AnyLeft) && g_eq_col > 0) g_eq_col--;
                if ((down & HidNpadButton_AnyRight) && g_eq_col < total) g_eq_col++;
                if (down & HidNpadButton_A) {
                    if (g_eq_col < total) eqUsePreset(g_eq_col);
                    else eqSaveOrDelete();
                }
                if (down & HidNpadButton_AnyUp) g_eq_row = 0;
                if (down & HidNpadButton_AnyDown) g_eq_row = 2;
                if (down & HidNpadButton_B) doAction(ACT_EQ_BACK, 0);
            } else {  // the on/off switch
                if (down & HidNpadButton_A) doAction(ACT_EQ_TOGGLE, 0);
                if (down & HidNpadButton_AnyDown) {
                    g_eq_row = 1;
                    int cur = eqPresetIndex();
                    g_eq_col = cur >= 0 ? cur : total;
                }
                if (down & HidNpadButton_B) doAction(ACT_EQ_BACK, 0);
            }
            static u64 eq_save_at;
            if (g_eq_grab && (down & (HidNpadButton_AnyUp | HidNpadButton_AnyDown))) eq_save_at = now + armNsToTicks(1500000000ull);
            if (eq_save_at && now >= eq_save_at) {
                eq_save_at = 0;
                saveSettings();
            }
            drawScreen();
        } else if (g_screen == SCREEN_QUEUE) {
            PlayerStatus ps;
            playerStatus(&ps);
            int total = ps.queue_count + playerQueueItems(QUEUE_CONTEXT, 0, NULL, 0);
            if (g_q_head) {
                if (down & HidNpadButton_A) doAction(ACT_Q_CLEAR, 0);
                if (down & HidNpadButton_AnyDown) g_q_head = false;
                if (down & HidNpadButton_B) doAction(ACT_Q_BACK, 0);
            } else {
                if (down & HidNpadButton_AnyUp) {
                    if (g_q_sel > 0) g_q_sel--;
                    else if ((fresh & HidNpadButton_AnyUp) && ps.queue_count) g_q_head = true;
                }
                if (down & HidNpadButton_AnyDown) {
                    if (g_q_sel < total - 1) g_q_sel++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                // ZR / ZL page down / up when no shortcut has them.
                if ((down & HidNpadButton_ZR) && !(bindAll() & HidNpadButton_ZR))
                    g_q_sel = g_q_sel + 7 < total ? g_q_sel + 7 : (total ? total - 1 : 0);
                if ((down & HidNpadButton_ZL) && !(bindAll() & HidNpadButton_ZL)) g_q_sel = g_q_sel > 7 ? g_q_sel - 7 : 0;
                int ha = total ? holdA(held, down) : 0;
                if (ha == 1) queueActivate(g_q_sel);
                else if (ha == 2) popForQueue(g_q_sel);
                if (down & HidNpadButton_B) doAction(ACT_Q_BACK, 0);
            }
            drawScreen();
        } else if (g_screen == SCREEN_PLAYER || g_screen == SCREEN_VIS) {
            PlayerStatus ps;
            playerStatus(&ps);
            if (down & HidNpadButton_A) playerToggle();
            if (g_screen == SCREEN_VIS) {
                // Left/Right (or Up/Down) step through the visualisers; fresh presses only, no auto-repeat.
                if (fresh & (HidNpadButton_AnyRight | HidNpadButton_AnyDown)) visStep(1);
                else if (fresh & (HidNpadButton_AnyLeft | HidNpadButton_AnyUp)) visStep(-1);
            } else {
                if (down & HidNpadButton_AnyRight) playerSeek(ps.position + 10);
                if (down & HidNpadButton_AnyLeft) playerSeek(ps.position - 10);
            }
            if (down & HidNpadButton_B) doAction(ACT_CLOSE, 0);
            drawScreen();
        } else {
            View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
            if (v && !g_sort_menu && !g_settings_page && (down & g_bind[BIND_SORT]) && sortCount(v->job) > 1) {
                g_sort_menu = true;
                g_sort_sel = g_sort[v->job];
                g_head_sel = -1;
                down &= ~g_bind[BIND_SORT];
            }
            if (v && g_sort_menu) {
                int n = sortCount(v->job);
                if ((down & HidNpadButton_AnyUp) && g_sort_sel > 0) g_sort_sel--;
                if ((down & HidNpadButton_AnyDown) && g_sort_sel < n - 1) g_sort_sel++;
                if (down & HidNpadButton_A) pickSort(v, g_sort_sel);
                if (down & (HidNpadButton_B | g_bind[BIND_SORT])) g_sort_menu = false;
            } else if (!g_focus_list) {
                // B from the sidebar heads home: My Tracks.
                if (down & HidNpadButton_B) {
                    bool home = !g_settings_page && g_view_count == 1 && g_views[0].job == JOB_FAV_TRACKS;
                    if (home && (fresh & HidNpadButton_B)) barFocus(true);  // and from home, onto Now Playing
                    if (!home) {
                        g_menu = MENU_TRACKS;
                        openView("My Tracks", JOB_FAV_TRACKS, NULL, true);
                    }
                    g_menu = MENU_TRACKS;
                }
                if ((down & HidNpadButton_AnyUp) && g_menu > 0) g_menu--;
                if (down & HidNpadButton_AnyDown) {
                    if (g_menu < MENU_COUNT - 1) g_menu++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);  // not on key repeat
                }
                if (down & HidNpadButton_A) doAction(ACT_MENU, g_menu);
                if ((down & HidNpadButton_AnyRight) && (g_settings_page || (v && v->list.count))) g_focus_list = true;
            } else if (g_settings_page && g_ctl_page) {
                if ((down & HidNpadButton_AnyUp) && g_ctl_sel > 0) g_ctl_sel--;
                if (down & HidNpadButton_AnyDown) {
                    if (g_ctl_sel < BIND_COUNT) g_ctl_sel++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                if ((down & HidNpadButton_AnyLeft) && (fresh & HidNpadButton_AnyLeft)) g_focus_list = false;
                if (down & HidNpadButton_A) doAction(ACT_CTL_ROW, g_ctl_sel);
                if (down & HidNpadButton_B) doAction(ACT_CTL_BACK, 0);
            } else if (g_settings_page) {
                if ((down & HidNpadButton_AnyUp) && g_set_sel > 0) g_set_sel--;
                if (down & HidNpadButton_AnyDown) {
                    if (g_set_sel < SETTING_ROWS - 1) g_set_sel++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                static int last_row = -1;
                if (g_set_sel != last_row && g_set_sel == 2) g_set_col = themeGet();  // onto the chosen theme
                last_row = g_set_sel;
                if (g_set_col >= settingCols(g_set_sel)) g_set_col = settingCols(g_set_sel) - 1;
                if (down & HidNpadButton_AnyRight) {
                    if (g_set_col < settingCols(g_set_sel) - 1) g_set_col++;
                } else if (down & HidNpadButton_AnyLeft) {
                    if (g_set_col > 0) g_set_col--;
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;  // on to the sidebar
                }
                if (down & HidNpadButton_A) {
                    if (g_set_sel == 0) doAction(g_set_col ? ACT_EQ_TOGGLE : ACT_EQ_OPEN, 0);
                    else if (g_set_sel == 2) doAction(ACT_THEME, g_set_col);
                    else if (g_set_sel == 3) doAction(ACT_CTL_OPEN, 0);
                    else if (g_set_sel == SET_ROW_SS) doAction(ACT_SS, g_set_col);
                    else doAction(ACT_NORM, (g_set_col + 1) % 3);  // columns: Track, Album, switch
                }
                if (down & HidNpadButton_B) g_focus_list = false;
            } else if (v && g_head_sel >= 0) {
                // On the header: Play, Shuffle Play (albums and playlists), then sort.
                bool play = viewHasPlayButtons(v), sort = sortCount(v->job) > 1;
                if (down & HidNpadButton_AnyLeft) {
                    if (g_head_sel > 0 && (play || g_head_sel != 2)) g_head_sel--;
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false, g_head_sel = -1;
                }
                if ((down & HidNpadButton_AnyRight) && (g_head_sel < 1 || (g_head_sel == 1 && sort))) g_head_sel++;
                if (down & HidNpadButton_AnyDown) g_head_sel = -1;
                if (down & HidNpadButton_A) {
                    if (g_head_sel == 2) {
                        g_sort_menu = true;
                        g_sort_sel = g_sort[v->job];
                    } else {
                        doAction(g_head_sel == 0 ? ACT_PLAY_ALL : ACT_SHUFFLE_ALL, 0);
                    }
                }
                if (down & HidNpadButton_B) {
                    g_head_sel = -1;
                    if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                    else g_focus_list = false;
                }
            } else if (v) {
                int cols = viewCols(v);
                g_head_sel = -1;
                bool top = v->sel < cols, bottom = v->sel / cols == (v->list.count - 1) / cols;
                if ((down & HidNpadButton_AnyUp) && top) {
                    if ((fresh & HidNpadButton_AnyUp) && viewHasPlayButtons(v)) g_head_sel = 0;
                    else if ((fresh & HidNpadButton_AnyUp) && sortCount(v->job) > 1) g_head_sel = 2;
                } else if (down & HidNpadButton_AnyUp) moveSelection(v, -cols);
                if ((down & HidNpadButton_AnyDown) && bottom && !v->more) {
                    if (fresh & HidNpadButton_AnyDown) barFocus(true);
                } else if (down & HidNpadButton_AnyDown) moveSelection(v, cols);
                if ((down & HidNpadButton_AnyRight) && v->sel % cols < cols - 1) moveSelection(v, 1);
                if (down & HidNpadButton_AnyLeft) {
                    if (v->sel % cols > 0) moveSelection(v, -1);
                    else g_focus_list = false;
                }
                // A quick press opens or plays (on release); held, the Play next / Add to queue popup.
                int ha = holdA(held, down);
                if (ha == 1) activateItem(v, v->sel);
                else if (ha == 2) popForItem(v, v->sel);
                if (down & HidNpadButton_B) {
                    if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                    else g_focus_list = false;
                }
            }
            if (g_screen != SCREEN_BROWSE) g_sort_menu = false;
            if (g_screen == SCREEN_LOGIN) {
                pageFadeBegin();
                gfxClear(C_BG);
                drawLogin(login_waiting, &login, login_result);
                pageFadeEnd();
            } else {
                drawScreen();
            }
        }
        {
            static float kbd_a;
            if (fadeTo(&kbd_a, g_kbd) > 0.f) {
                g_hit_off = !g_kbd;  // fading out: takes no touches
                drawKeyboard(kbd_a);
                g_hit_off = false;
            }
            if (g_pop) g_pop_shown = g_pop;
            if (fadeTo(&g_pop_a, g_pop != POP_NONE) > 0.f && g_pop_shown) {
                g_hit_off = !g_pop;
                drawPopup(g_pop_shown, g_pop_a);
                g_hit_off = false;
            }
            if (fadeTo(&g_pick_a, g_pick) > 0.f) {
                g_hit_off = !g_pick;
                drawPicker(g_pick_a);
                g_hit_off = false;
            }
            u64 tn = armGetSystemTick();
            if (tn < g_toast_until && tn >= g_toast_at) {
                float a = fminf(1.f, fminf(armTicksToNs(tn - g_toast_at) / 1e9f / FADE_IN_S,
                                           armTicksToNs(g_toast_until - tn) / 1e9f / 0.25f));
                int w = gfxTextWidth(22, FONT_REGULAR, g_toast) + 48;
                if (a < 1.f) gfxLayerBegin((SCREEN_W - w) / 2, 540, w, 50);
                gfxRoundRect((SCREEN_W - w) / 2, 540, w, 50, 12, RGB(50, 54, 66));
                gfxTextC((SCREEN_W - w) / 2, 540, w, 50, 22, FONT_REGULAR, C_TEXT, g_toast);
                if (a < 1.f) gfxLayerEnd((int)(a * 255));
            }
        }
        gfxEndFrame();
    }

    LOG("exiting");
    playerExit();
    g_worker_run = false;
    mutexLock(&g_job_lock);
    condvarWakeAll(&g_job_cv);
    mutexUnlock(&g_job_lock);
    threadWaitForExit(&g_worker);
    threadClose(&g_worker);
    g_do_run = false;
    mutexLock(&g_do_lock);
    condvarWakeAll(&g_do_cv);
    mutexUnlock(&g_do_lock);
    threadWaitForExit(&g_do_thread);
    threadClose(&g_do_thread);
    artExit();
    gfxExit();
    appletSetMediaPlaybackState(false);
    netExit();
    harnessExit();
    nifmExit();
    socketExit();
    romfsExit();
    harnessApplyNextLoad();
    return 0;
}
