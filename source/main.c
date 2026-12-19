// SW2Tide: an unofficial TIDAL player for Switch 2 homebrew (kaiHEN).
#include <switch.h>
#include <math.h>
#include <stdio.h>
#include <sys/stat.h>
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
#include "lyrics.h"
#include "qrcodegen.h"
#include "sort.h"
#include "theme.h"
#include "tidal.h"
#include "vis.h"
#include "ambient.h"
#include "updater.h"
#include "remote.h"
#include "bgplugin.h"
#include "link.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#ifndef APP_VERSION
#define APP_VERSION "0.92"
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

static void collageDropEmpty(ItemList *l);

typedef enum { JOB_NONE, JOB_FAV_TRACKS, JOB_FAV_ALBUMS, JOB_PLAYLISTS, JOB_ALBUM, JOB_PLAYLIST, JOB_SEARCH,
               JOB_LOGIN_START, JOB_LOGIN_POLL, JOB_ARTIST, JOB_ARTIST_TOP, JOB_FAV_ARTISTS, JOB_MIXES, JOB_MIX,
               JOB_HOME, JOB_RADIO, JOB_TEXT, JOB_PAGE, JOB_LINKS } JobKind;  // JOB_TEXT: a bio or credits page, fetched apart
// Search filter: the kinds of result asked for (SEARCH_* in tidal.h); none chosen when the filter
// closes means all of them again.
static int g_sfilter = SEARCH_ALL;
#define JOB_VIEW_QUEUE (-2)  // a job whose tracks go into the queue, not into a view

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
static u64 g_recent_at;
static void syncRecent(void)
{
    u64 now = armGetSystemTick();
    if (g_recent_at && now - g_recent_at < armNsToTicks(180000000000ull)) return;
    g_recent_at = now;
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

static void finishAccountJobs(void);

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
        case JOB_ALBUM:
            tidalAlbumTracks(job.arg, &list);
            if (job.view != JOB_VIEW_QUEUE && list.count) tidalAlbumRows(job.arg, &list);
            break;
        case JOB_PLAYLIST: tidalPlaylistTracks(job.arg, &list); break;
        case JOB_SEARCH: tidalSearch(job.arg, g_sfilter, &list); break;
        case JOB_ARTIST: tidalArtist(job.arg, &list); break;
        case JOB_ARTIST_TOP: tidalArtistTopTracks(job.arg, &list); break;
        case JOB_FAV_ARTISTS: tidalFavoriteArtists(&list); break;
        case JOB_MIXES: tidalMyMixes(&list); break;
        case JOB_MIX: tidalMixTracks(job.arg, &list); break;
        case JOB_RADIO:  // "a:<id>" is an artist's radio, else a track's
            if (!strncmp(job.arg, "a:", 2)) tidalArtistRadio(job.arg + 2, &list);
            else tidalTrackRadio(job.arg, &list);
            break;
        case JOB_HOME:
            syncProfile();
            tidalHome(atoi(job.arg), &list);
            if (atoi(job.arg) == 1) collageDropEmpty(&list);
            break;
        case JOB_PAGE: tidalPage(job.arg, &list); break;     // a genre or mood page, in rows
        case JOB_LINKS: tidalPageLinks(job.arg, &list); break;  // Explore's genres or moods
        case JOB_LOGIN_START: finishAccountJobs(); login_result = tidalLoginStart(&login) ? 0 : -1; break;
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

enum { TEXT_BIO, TEXT_CREDITS };  // text pages: an artist's bio, an album's credits
typedef enum { DO_FAV_LOAD, DO_FAV, DO_MY_PL, DO_PL_ADD, DO_TEXT, DO_PL_EDIT, DO_ARTISTS } DoKind;
// DO_PL_EDIT ops, on the user's own playlists.
enum { PLE_REMOVE, PLE_MOVE, PLE_RENAME, PLE_DELETE, PLE_INSERT };  // PLE_INSERT: undoes the last remove
typedef struct {
    DoKind kind;
    Item item;          // DO_FAV, DO_PL_ADD: what to like / add
    bool on;            // DO_FAV: like (true) or unlike; DO_TEXT: credits (true) or bio
    char pl[64];        // DO_PL_ADD: the playlist ("" = make one called pl_name first)
    char pl_name[192];  // DO_PL_EDIT PLE_RENAME: the new name
    int op, pos, dir;   // DO_PL_EDIT: what, the track's place (item is the track), -1 up / 1 down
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

// The text page asked for last (guarded by g_do_lock): 1 loading, 2 ready, -1 failed.
static int g_tx_kind = -1, g_tx_state;
static char g_tx_id[64], g_tx_err[256];
static char *g_tx;

// Which artist (Luke 18 Dec): the artists of the item "Go to artist" was chosen on, from DO_ARTISTS.
static ArtistRef g_ar[ARTISTS_MAX];
static int g_ar_n, g_ar_seq;  // guarded by g_do_lock; seq: the request wanted
static bool g_ar_ready;

static bool g_do_busy;
static void finishAccountJobs(void)
{
    mutexLock(&g_do_lock);
    while (g_do_count || g_do_busy) condvarWait(&g_do_cv, &g_do_lock);
    mutexUnlock(&g_do_lock);
}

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
        g_do_busy = true;
        mutexUnlock(&g_do_lock);
        char err[256] = "", msg[400];
        switch (j.kind) {
        case DO_FAV_LOAD:
            tidalFavLoad();
            // and the user's own playlists, so their pages know they can be edited
            /* fall through */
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
        case DO_PL_EDIT: {
            bool ok = false;
            const char *what = "";
            // The last track removed and where it was in TIDAL's list, for PLE_INSERT.
            static char rm_pl[64], rm_id[24];
            static int rm_at = -1;
            if (j.op == PLE_REMOVE) {
                int at = -1;
                ok = tidalPlaylistRemove(j.pl, j.pos, j.item.id, &at, err, sizeof err), what = "remove it";
                rm_at = ok ? at : -1;
                snprintf(rm_pl, sizeof rm_pl, "%s", j.pl);
                snprintf(rm_id, sizeof rm_id, "%s", j.item.id);
            } else if (j.op == PLE_INSERT) {
                what = "put it back";
                if (rm_at < 0 || strcmp(rm_pl, j.pl) || strcmp(rm_id, j.item.id)) snprintf(err, sizeof err, "it wasn't removed");
                else ok = tidalPlaylistInsert(j.pl, j.item.id, rm_at, err, sizeof err);
                if (ok) snprintf(msg, sizeof msg, "%s is back", j.item.title);
                rm_at = -1;
            } else if (j.op == PLE_MOVE) {
                ok = tidalPlaylistMove(j.pl, j.pos, j.item.id, j.dir, err, sizeof err), what = "move it";
            } else if (j.op == PLE_RENAME) {
                ok = tidalPlaylistRename(j.pl, j.pl_name, NULL, err, sizeof err), what = "rename it";
                if (ok) snprintf(msg, sizeof msg, "Renamed to %s", j.pl_name);
            } else if (j.op == PLE_DELETE) {
                ok = tidalPlaylistDelete(j.pl, err, sizeof err), what = "delete it";
                if (ok) snprintf(msg, sizeof msg, "Deleted %s", j.item.title);
            }
            if (!ok) snprintf(msg, sizeof msg, "Couldn't %s: %s. Open the playlist again to see it as it is.", what, err);
            if (!ok || (j.op != PLE_MOVE && j.op != PLE_REMOVE)) doSay(msg);  // (a remove offered undo itself)
            if (j.op == PLE_RENAME || j.op == PLE_DELETE) {  // the list again, as TIDAL has it now
                ItemList l = {0};
                bool lok = tidalMyPlaylists(&l);
                mutexLock(&g_do_lock);
                itemListFree(&g_mypl);
                g_mypl = l;
                g_mypl_state = lok ? 2 : -1;
                mutexUnlock(&g_do_lock);
            }
            break;
        }
        case DO_TEXT: {
            char *t = j.on ? tidalAlbumCredits(j.item.id, err, sizeof err) : tidalArtistBio(j.item.id, err, sizeof err);
            mutexLock(&g_do_lock);
            if (g_tx_kind == (j.on ? TEXT_CREDITS : TEXT_BIO) && strcmp(g_tx_id, j.item.id) == 0) {
                free(g_tx);
                g_tx = t;
                t = NULL;
                g_tx_state = g_tx ? 2 : -1;
                snprintf(g_tx_err, sizeof g_tx_err, "%s", err);
            }
            mutexUnlock(&g_do_lock);
            free(t);
            break;
        }
        case DO_ARTISTS: {
            ArtistRef a[ARTISTS_MAX];
            int n = tidalArtistsOf(j.item.kind, j.item.id, a);
            mutexLock(&g_do_lock);
            if (j.pos == g_ar_seq) {
                memcpy(g_ar, a, sizeof g_ar);
                g_ar_n = n;
                g_ar_ready = true;
            }
            mutexUnlock(&g_do_lock);
            break;
        }
        case DO_FAV: {
            const char *where = j.item.kind == ITEM_TRACK ? "My Tracks" : j.item.kind == ITEM_ALBUM ? "My Albums"
                              : j.item.kind == ITEM_ARTIST ? "My Artists" : "My Playlists";
            if (tidalSetFav(j.item.kind, j.item.id, j.on, err, sizeof err)) {
                snprintf(msg, sizeof msg, j.on ? "Added to %s" : "", where);  // (an unlike offered undo itself)
            } else {
                tidalFavMark(j.item.kind, j.item.id, !j.on);  // the heart goes back
                snprintf(msg, sizeof msg, "Couldn't %s: %s", j.on ? "like it" : "unlike it", err);
            }
            if (msg[0]) doSay(msg);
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
                else if (j.item.kind == ITEM_MIX) tidalMixTracks(j.item.id, &t);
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
                if (ok) {  // the list again, so the new one can be renamed and deleted straight away
                    ItemList l = {0};
                    bool lok = tidalMyPlaylists(&l);
                    mutexLock(&g_do_lock);
                    itemListFree(&g_mypl);
                    g_mypl = l;
                    g_mypl_state = lok ? 2 : -1;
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
        mutexLock(&g_do_lock);
        g_do_busy = false;
        condvarWakeAll(&g_do_cv);
        mutexUnlock(&g_do_lock);
    }
}

static void favDropFromViews(ItemKind kind, const char *id);

// One of the user's own playlists (g_mypl, fetched at sign-in): they can rename, delete and edit it.
static bool ownPlaylist(const char *id)
{
    bool own = false;
    mutexLock(&g_do_lock);
    for (int i = 0; g_mypl_state == 2 && i < g_mypl.count && !own; i++) own = strcmp(g_mypl.items[i].id, id) == 0;
    mutexUnlock(&g_do_lock);
    return own;
}

enum { UNDO_NONE, UNDO_QUEUE, UNDO_LIKE, UNDO_PL };
static void undoOffer(int kind, const Item *it, const char *msg);

// Likes or unlikes a track, album or playlist: the heart changes now, TIDAL is told in the background.
static void likeToggle(const Item *it)
{
    if (!it || !it->id[0]) return;
    bool on = !tidalIsFav(it->kind, it->id);
    tidalFavMark(it->kind, it->id, on);
    DoJob j = {.kind = DO_FAV, .on = on};
    j.item = *it;
    doPost(&j);
    if (!on) {
        favDropFromViews(it->kind, it->id);
        char m[200];
        snprintf(m, sizeof m, "Removed from %s", it->kind == ITEM_TRACK ? "My Tracks" : it->kind == ITEM_ALBUM ? "My Albums"
                                                  : it->kind == ITEM_ARTIST ? "My Artists" : "My Playlists");
        undoOffer(UNDO_LIKE, it, m);
    }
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
    bool autoplay;   // play it from the top as soon as it loads (track radio)
    char want[24];   // the item to put the cursor on when it loads (the track a full-screen player came from)
    u64 shown;       // when its items first appeared (they animate in), 0 not yet
    int shown_first; // the first one on screen then
} View;
static int albumTracks(const View *v);
static const char *trackSubYear(const Item *t, char *buf, int n);

// ---------------------------------------------------------------- sorting and settings

static char g_settings_file[192];
static long long g_settings_user;
static bool g_autoqueue = true;
static bool g_gapless = true, g_xfade_on;
static int g_xfade_s = 6;  // crossfade seconds
static const int XFADE_SECONDS[] = {1, 2, 4, 6, 8, 10, 12};
#define XFADE_COUNT 7
// 1 brings back Settings > Appearance > Load-in animation (with its Test page); 0 hides it and
// everything uses Zoom, as the web page does (Luke, 18 Dec: he may want it back).
#define ANIM_OPTION 0
static int g_anim = ANIM_ZOOM;  // how artwork and items come in as they load (gfx.h)
static const char *const ANIM_NAMES[ANIM_COUNT] = {"Off", "Fade", "Rise", "Slide", "Zoom", "Pop", "Flip", "Wipe", "Iris",
                                                   "Pixels", "Blinds"};
static bool g_vis_lyrics;  // the line being sung over the visualisers
static bool g_remote_on = true;  // the phone remote (remote.c) serves its page
static bool g_bg_on;  // the background player is installed
static bool g_bg_play = true;  // it carries on playing when the app closes while playing
// Sleep timer: the console sleeps this many minutes after the queue runs out (0 = off). Not
// with autoqueue, which keeps the music going.
static const int SLEEP_MINUTES[] = {0, 15, 30, 60};
#define SLEEP_COUNT 4
static int g_sleep_min;
#define JOB_KINDS (JOB_MIXES + 1)
#define MAX_SORTS 8

// The sorts each kind of page offers, first one is the default (TIDAL's own, where it has one).
// Last played only on the My pages: inside an album, playlist or mix it says little.
static const SortKey SORTS[JOB_KINDS][MAX_SORTS + 1] = {
    [JOB_FAV_TRACKS] = {SORT_ADDED, SORT_PLAYED, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_DURATION, SORT_RELEASED,
                        SORT_POPULAR, SORT_KEYS},
    [JOB_FAV_ALBUMS] = {SORT_ADDED, SORT_PLAYED, SORT_TITLE, SORT_ARTIST, SORT_RELEASED, SORT_POPULAR, SORT_KEYS},
    [JOB_PLAYLISTS] = {SORT_PLAYED, SORT_UPDATED, SORT_ADDED, SORT_TITLE, SORT_ARTIST, SORT_KEYS},
    [JOB_ALBUM] = {SORT_ORDER, SORT_TITLE, SORT_DURATION, SORT_POPULAR, SORT_KEYS},
    [JOB_PLAYLIST] = {SORT_ORDER, SORT_TITLE, SORT_ARTIST, SORT_ALBUM, SORT_DURATION, SORT_RELEASED, SORT_POPULAR, SORT_KEYS},
    [JOB_FAV_ARTISTS] = {SORT_ADDED, SORT_TITLE, SORT_POPULAR, SORT_KEYS},
    [JOB_MIXES] = {SORT_ORDER, SORT_PLAYED, SORT_TITLE, SORT_KEYS},
    // No sorting: an artist's page is grouped under row headers.
    [JOB_LOGIN_START] = {SORT_KEYS}, [JOB_LOGIN_POLL] = {SORT_KEYS}, [JOB_ARTIST] = {SORT_KEYS},
    [JOB_ARTIST_TOP] = {SORT_KEYS},
    [JOB_SEARCH] = {SORT_ORDER, SORT_TITLE, SORT_ARTIST, SORT_RELEASED, SORT_POPULAR, SORT_KEYS},
};
static int g_sort[JOB_KINDS];  // index into SORTS[kind]
static bool g_sort_rev[JOB_KINDS];
static int g_vis_style;  // 0 bars, 1 orbit, then the ambient scenes (2 + AMBIENT_*)
#define VIS_STYLES (2 + AMBIENT_COUNT)
// Visualiser names in g_vis_style order; styles added later without a name here get "Visualiser N".
static const char *const VIS_STYLE_NAMES[] = {"Bars", "Orbit", "Plasma", "Warp", "Wave", "Aurora", "Ripples", "Terrain", "Fireflies", "Jellies", "Comets", "Gommage"};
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
// Visualiser shuffle: on the Visualiser screen, a new style every g_vshuf_min minutes, each style
// once in a shuffled order before any repeats (then a new order). Picked as "Shuffle" in the
// visualiser picker or on the phone (VIS_SHUFFLE), or with its switch in Settings.
static const int VSHUF_MINUTES[] = {0, 1, 2, 3, 5, 10, 15, 30};  // 0: each new song
#define VSHUF_MIN_COUNT ((int)(sizeof VSHUF_MINUTES / sizeof VSHUF_MINUTES[0]))
#define VIS_SHUFFLE VIS_STYLES
static bool g_vshuf_on;
static int g_vshuf_min = 5;
static int g_vshuf_order[VIS_STYLES], g_vshuf_pos, g_vshuf_n = VIS_STYLES;
static u32 g_vshuf_skip;  // styles left out of the cycle (a bit each; Luke, 18 Dec)
static bool g_vpick;      // Settings: the cycle's styles are being ticked
static int g_vpick_sel;
static float g_vpick_a;
static bool g_qr_pop;     // Settings: the phone remote's QR code, big
static float g_qr_a;
static float g_vshuf_t;  // seconds the current style has been showing
static const char *g_vis_pick_names[VIS_STYLES + 1];  // the styles, then Shuffle (for the phone)
static float g_eq[EQ_BANDS];
static bool g_eq_on;
// One equaliser for handheld (0), one for docked (1) and one for headphones (2: the 3.5mm jack,
// USB or Bluetooth audio, in either mode); g_eq / g_eq_on are the one in use, for g_eqm_cur.
// All start off ("None").
#define EQ_SLOTS 3
typedef struct { bool on; float db[EQ_BANDS]; } EqSlot;
static EqSlot g_eqm[EQ_SLOTS];
static int g_eqm_cur;
static const char *const EQ_SLOT_LABEL[EQ_SLOTS] = {"Handheld", "Docked", "Headphones"};
static const char *const EQ_SLOT_KEY[EQ_SLOTS] = {"eq_hand", "eq_dock", "eq_phones"};
// Which output the console is sending sound to (audctl); headphones win over the mode.
static int eqModeNow(void)
{
    static bool tried, ok;
    static int last_t = -1;
    if (!tried) {
        tried = true;
        ok = R_SUCCEEDED(audctlInitialize());  // kept open for the app's life
        if (!ok) LOG("eq: audctl not available: no headphones equaliser");
    }
    AudioTarget t = AudioTarget_Invalid;
    if (ok && R_FAILED(audctlGetActiveOutputTarget(&t))) t = AudioTarget_Invalid;
    if ((int)t != last_t) {
        LOG("eq: audio output target %d", (int)t);
        last_t = (int)t;
    }
    if (t == AudioTarget_Headphone || t == AudioTarget_UsbOutputDevice || t == AudioTarget_Bluetooth) return 2;
    return appletGetOperationMode() == AppletOperationMode_Handheld ? 0 : 1;
}
static const char *eqSlotName(int m);
static void eqSlotStore(void)  // the one in use, into its slot
{
    g_eqm[g_eqm_cur].on = g_eq_on;
    memcpy(g_eqm[g_eqm_cur].db, g_eq, sizeof g_eq);
}
static int g_eq_sel = 7;
static int g_eq_row = 2;     // Equaliser screen: 0 on/off, 1 presets (+ Save/Delete), 2 bands
static int g_eq_col;         // on the presets row; eqPresetTotal() is Save/Delete
static bool g_eq_grab;       // a band is picked up: Up/Down change it
static bool g_focus_bar;  // the controller is on the now-playing controls
// The now-playing controls, left to right; BAR_VIS only on screens with the bottom bar.
// BAR_ART is the cover at the left of the bottom bar (left of the position bar), which opens the fullscreen player.
// Left to right as on screen (the fullscreen player puts Prev, Play and Next on a row of their own).
enum { BAR_SEEK, BAR_PREV, BAR_PLAY, BAR_NEXT, BAR_SHUFFLE, BAR_REPEAT, BAR_LIKE, BAR_QUEUE, BAR_LYRICS, BAR_VIS, BAR_ART };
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
static bool g_anim_page;  // ...or Settings > Load-in animation > Test
static int g_anim_sel;    // its row, a style
static u64 g_anim_t0;     // when its preview last started
static bool g_credits;    // ...or, with g_ctl_page, Settings > Credits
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
static bool g_set_tabs;    // Settings: the cursor is on the category tabs
static int g_set_tab_sel;
static int g_set_col;  // on the Equaliser row: 0 the on/off switch, 1 Edit
static int g_head_sel = -1;   // header: Play (0), Shuffle Play (1), sort (2); -1 in the list
static bool g_seek_grab;  // the position knob is picked up (A), moved with left/right
static int g_full_return = 1;  // SCREEN_BROWSE: where leaving the fullscreen player goes
static bool g_vis_via_player;  // the visualisers were opened from the fullscreen player: B goes back there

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
    case SORT_ORDER: return k == JOB_ALBUM ? "Track number" : k == JOB_SEARCH ? "Best match"
                          : k == JOB_MIXES ? "Recommended" : "Playlist order";
    case SORT_PLAYED: return "Last played";
    case SORT_ADDED: return "Date added";
    case SORT_UPDATED: return "Last updated";
    case SORT_TITLE: return k == JOB_FAV_ALBUMS ? "Album" : k == JOB_PLAYLISTS || k == JOB_FAV_ARTISTS || k == JOB_MIXES ? "Name" : "Title";
    case SORT_ARTIST: return k == JOB_PLAYLISTS ? "Creator" : "Artist";
    case SORT_ALBUM: return "Album";
    case SORT_DURATION: return "Length";
    case SORT_RELEASED: return "Release date";
    case SORT_POPULAR: return "Popularity";
    default: return "";
    }
}

static const char *sortDirName(SortKey key, bool rev)
{
    switch (key) {
    case SORT_ORDER: return rev ? "reversed" : "";
    case SORT_PLAYED: case SORT_ADDED: case SORT_UPDATED: case SORT_RELEASED: return rev ? "oldest" : "newest";
    case SORT_DURATION: return rev ? "longest" : "shortest";
    case SORT_POPULAR: return rev ? "least popular" : "most popular";
    default: return rev ? "Z-A" : "A-Z";
    }
}

static void saveSettings(void)
{
    if (!g_settings_user) return;
    json_t *sorts = json_array();
    for (int k = 0; k < JOB_KINDS; k++) {
        json_array_append_new(sorts, json_integer(sortCount((JobKind)k) ? SORTS[k][g_sort[k]] : 0));
        json_array_append_new(sorts, json_boolean(g_sort_rev[k]));
    }
    eqSlotStore();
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
    json_object_set_new(o, "autoqueue", json_boolean(g_autoqueue));
    json_object_set_new(o, "gapless", json_boolean(g_gapless));
    json_object_set_new(o, "vis_lyrics", json_boolean(g_vis_lyrics));
    json_object_set_new(o, "load_anim", json_string(ANIM_NAMES[g_anim]));
    json_object_set_new(o, "vis_shuffle", json_boolean(g_vshuf_on));
    json_object_set_new(o, "vis_shuffle_min", json_integer(g_vshuf_min));
    json_t *skip = json_array();
    for (int i = 0; i < VIS_STYLES; i++)
        if (g_vshuf_skip & (1u << i)) json_array_append_new(skip, json_string(visStyleName(i)));
    json_object_set_new(o, "vis_cycle_skip", skip);
    json_object_set_new(o, "remote", json_boolean(g_remote_on));
    json_object_set_new(o, "bg_play", json_boolean(g_bg_play));
    json_object_set_new(o, "xfade_on", json_boolean(g_xfade_on));
    json_object_set_new(o, "xfade_s", json_integer(g_xfade_s));
    for (int m = 0; m < EQ_SLOTS; m++) {
        json_t *db = json_array();
        for (int i = 0; i < EQ_BANDS; i++) json_array_append_new(db, json_real(g_eqm[m].db[i]));
        json_object_set_new(o, EQ_SLOT_KEY[m], json_pack("{s:b, s:o}", "on", g_eqm[m].on, "db", db));
    }
    if (json_dump_file(o, g_settings_file, JSON_COMPACT) != 0) LOG("settings: couldn't save");
    json_decref(o);
}

// Where the queue is kept between runs, one file per TIDAL user.
static void resumePath(char *out, int size, long long user) { snprintf(out, size, APP_DIR "/queue-%lld.bin", user); }

static void loadSettings(void)
{
    g_settings_user = tidalUserId();
    snprintf(g_settings_file, sizeof g_settings_file, APP_DIR "/settings-%lld.json", g_settings_user);
    json_t *o = g_settings_user ? json_load_file(g_settings_file, 0, NULL) : NULL;
    memset(g_sort, 0, sizeof g_sort);
    memcpy(g_bind, BIND_DEFAULTS, sizeof g_bind);
    g_ss_on = true;
    g_ss_min = 5;
    g_ss_style = 1;
    g_autoqueue = !json_is_false(json_object_get(o, "autoqueue"));
    g_gapless = !json_is_false(json_object_get(o, "gapless"));
    g_vis_lyrics = json_is_true(json_object_get(o, "vis_lyrics"));
    g_anim = ANIM_ZOOM;
    for (int i = 0; ANIM_OPTION && i < ANIM_COUNT; i++) {
        const char *an = json_string_value(json_object_get(o, "load_anim"));
        if (an && !strcmp(an, ANIM_NAMES[i])) g_anim = i;
    }
    g_vshuf_on = json_is_true(json_object_get(o, "vis_shuffle"));
    g_vshuf_min = 5;
    for (int i = 0, vm = (int)json_integer_value(json_object_get(o, "vis_shuffle_min")); i < VSHUF_MIN_COUNT; i++)
        if (VSHUF_MINUTES[i] == vm) g_vshuf_min = vm;
    g_vshuf_pos = VIS_STYLES;  // a fresh order next time
    g_vshuf_skip = 0;
    json_t *skip = json_object_get(o, "vis_cycle_skip");
    for (size_t k = 0; k < json_array_size(skip); k++) {
        const char *nm = json_string_value(json_array_get(skip, k));
        for (int i = 0; nm && i < VIS_STYLES; i++)
            if (strcmp(visStyleName(i), nm) == 0) g_vshuf_skip |= 1u << i;
    }
    if (g_vshuf_skip == (1u << VIS_STYLES) - 1) g_vshuf_skip = 0;  // none left: all of them
    g_remote_on = !json_is_false(json_object_get(o, "remote"));
    g_bg_play = !json_is_false(json_object_get(o, "bg_play"));
    remoteSetEnabled(g_remote_on);
    g_xfade_on = json_is_true(json_object_get(o, "xfade_on"));
    int xs = (int)json_integer_value(json_object_get(o, "xfade_s"));
    for (int i = 0; i < XFADE_COUNT; i++)
        if (XFADE_SECONDS[i] == xs) g_xfade_s = xs;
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
    // Handheld, docked and headphones: their own, or (settings from before) off, with the bands there were.
    for (int m = 0; m < EQ_SLOTS; m++) {
        json_t *e = json_object_get(o, EQ_SLOT_KEY[m]);
        json_t *db = json_object_get(e, "db");
        g_eqm[m].on = json_is_true(json_object_get(e, "on"));
        for (int i = 0; i < EQ_BANDS; i++)
            g_eqm[m].db[i] = db ? (float)json_number_value(json_array_get(db, (size_t)i)) : g_eq[i];
    }
    g_eqm_cur = eqModeNow();
    g_eq_on = g_eqm[g_eqm_cur].on;
    memcpy(g_eq, g_eqm[g_eqm_cur].db, sizeof g_eq);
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
    json_t *th = json_object_get(o, "theme");
    themeSet(th ? (int)json_integer_value(th) : -1);  // none saved: the default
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
    if (sst && strcmp(sst, "Mandala") == 0) sst = "Ripples";
    if (sst && strcmp(sst, "Mosaic") == 0) sst = "Comets";
    for (int i = 0; sst && i < SS_STYLES; i++)
        if (strcmp(ssStyleName(i), sst) == 0) g_ss_style = i;
    playerSetNormalise(g_norm);
    playerSetShuffle(g_shuffle);
    playerSetRepeat(g_repeat);
    playerSetGapless(g_gapless);
    playerSetAutoqueue(g_autoqueue);
    playerSetCrossfade(g_xfade_on ? g_xfade_s : 0);
    json_decref(o);
}

// Sorts the view by its page's setting, keeping the same item selected.
static void viewSort(View *v)
{
    if (!v->list.count || v->job >= JOB_KINDS) return;
    char sel_id[64] = "";
    if (v->sel >= 0 && v->sel < v->list.count) snprintf(sel_id, sizeof sel_id, "%s", v->list.items[v->sel].id);
    sortItems(v->list.items, albumTracks(v), sortKeyOf(v->job), g_sort_rev[v->job]);
    for (int i = 0; i < v->list.count; i++)
        if (strcmp(v->list.items[i].id, sel_id) == 0) {
            v->sel = i;
            break;
        }
}

#define MAX_VIEWS 8
static View g_views[MAX_VIEWS];
static int g_view_count;

static View *findSuspend(void);
static void findResume(View *v);

// Unliked: out of the My page it was listed on, in any view on the stack (going back shows it gone).
static void favDropFromViews(ItemKind kind, const char *id)
{
    View *fv = findSuspend();
    JobKind job = kind == ITEM_TRACK ? JOB_FAV_TRACKS : kind == ITEM_ALBUM ? JOB_FAV_ALBUMS
                  : kind == ITEM_PLAYLIST ? JOB_PLAYLISTS : kind == ITEM_ARTIST ? JOB_FAV_ARTISTS : JOB_NONE;
    if (job == JOB_NONE) return;
    for (int k = 0; k < g_view_count; k++) {
        View *v = &g_views[k];
        if (v->job != job) continue;
        for (int i = 0; i < v->list.count; i++)
            if (strcmp(v->list.items[i].id, id) == 0) {
                memmove(&v->list.items[i], &v->list.items[i + 1], sizeof(Item) * (size_t)(v->list.count - i - 1));
                v->list.count--;
                if (v->list.total > 0) v->list.total--;
                if (v->sel > i || v->sel >= v->list.count) v->sel = v->sel > 0 ? v->sel - 1 : 0;
                break;
            }
    }
    findResume(fv);
}


enum { SCREEN_LOGIN, SCREEN_BROWSE, SCREEN_PLAYER, SCREEN_VIS, SCREEN_EQ, SCREEN_QUEUE, SCREEN_LYRICS };
static int g_queue_back = SCREEN_BROWSE;  // where B goes from the Queue screen
// Where the controller was when the Queue opened, put back when it closes.
static struct { bool bar, list; int bar_sel, head_sel; } g_queue_focus;
static int g_eq_back = SCREEN_BROWSE;  // where B goes from the equaliser
static int g_screen = SCREEN_LOGIN;

// Switch User is on the Settings page now (SET_ACCOUNT), not in the sidebar.
enum { MENU_HOME, MENU_MIXES, MENU_PLAYLISTS, MENU_ARTISTS, MENU_ALBUMS, MENU_TRACKS, MENU_SEARCH, MENU_SETTINGS,
       MENU_EXIT, MENU_COUNT };
static bool g_quit;  // Exit chosen: leave the main loop
static const char *g_menu_names[MENU_COUNT] = {"Home",       "My Mixes & Radio", "My Playlists", "My Artists", "My Albums",
                                               "My Tracks",  "Search",           "Settings",     "Exit"};
static int g_menu = MENU_HOME;  // the start page
static bool g_home_tabs;    // Home: the controller is on the For you / Explore tabs
static int g_home_tab_sel;  // which tab it is on
static void homeReset(void);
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
static bool g_touch_last;  // the last input was a touch (hints say "tap" and "hold", not buttons)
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

// Undo: the toast after removing a track, clearing the queue or unliking says "ZR to undo" (or
// "Tap to undo") for 6 seconds.
static int g_undo;  // UNDO_ kind the toast can undo
static Item g_undo_item;
static char g_undo_pl[64];  // UNDO_PL: the playlist, and where the track was in its page
static int g_undo_vi, g_undo_ord;
static void undoOffer(int kind, const Item *it, const char *msg)
{
    char m[300];
    snprintf(m, sizeof m, "%s  \xc2\xb7  %s to undo", msg, g_touch_last ? "Tap" : "ZR");
    toast(m);
    g_toast_at = armGetSystemTick();
    g_toast_until = g_toast_at + armNsToTicks(6000000000ull);
    g_undo = kind;
    if (it) g_undo_item = *it;
}
static bool undoShowing(void) { return g_undo && armGetSystemTick() < g_toast_until; }

// Sleep timer: counts from the moment it is set (Luke, 18 Dec). The player fades the music out
// over its last minutes and pauses (player.c, so it also runs in the background plugin); when it
// says it has (sleep_fired goes up), the console is put to sleep here.
static u64 g_ss_last_input;  // (defined with the screensaver)
static void sleepGoHome(void);
static bool updNetUp(void);
static void sleepTimerTick(u64 now)
{
    static int seen = -1;
    (void)now;
    PlayerStatus ps;
    playerStatus(&ps);
    g_sleep_min = ps.sleep_min;
    // After the timer has put the console to sleep, the app is on its Home page when it is woken,
    // not in the visualiser or wherever it was left. Not as the timer ends: a bright page would
    // light up a dark room (Luke, 18 Dec). Waking shows as a jump in the clock between two frames.
    static int fired = -1;
    static time_t pending, last;
    time_t t = time(NULL);
    if (fired < 0 || ps.sleep_fired < fired) fired = ps.sleep_fired;
    if (ps.sleep_fired != fired) {
        fired = ps.sleep_fired;
        pending = t;
    }
    static time_t home_due;  // woken: Home opens once the network is back (it takes a few seconds)
    if (pending && last && t - last >= 3) {
        pending = 0;
        home_due = t;
        if (g_screen != SCREEN_LOGIN) g_screen = SCREEN_BROWSE;  // out of the visualiser at once
        LOG("ui: woken after the sleep timer");
    } else if (pending && t - pending > 120) pending = 0;  // it never slept
    last = t;
    static unsigned frames;
    if (home_due && ++frames % 20 == 0 && (updNetUp() || t - home_due > 40)) {
        home_due = 0;
        sleepGoHome();
    }
    // With the background player it is the plugin that puts the console to sleep (Luke, 18 Dec:
    // the timer works the same with the app closed); here only if it says it couldn't.
    static bool was_linked;
    bool linked = linkOn();
    int count = linked ? ps.sleep_failed : ps.sleep_fired;
    if (seen < 0 || count < seen || linked != was_linked) seen = count;  // the first look, or another player
    was_linked = linked;
    if (count == seen) return;
    seen = count;
    saveSettings();
    struct stat dev;  // development: with this file on the card the console stays awake (the fade can be tested)
    if (DEV_BUILD && stat(APP_DIR "/dev-nosleep", &dev) == 0) {
        LOG("ui: sleep timer: done (dev-nosleep: staying awake)");
        return;
    }
    Result rc = appletRequestToSleep();
    LOG("ui: sleep timer: RequestToSleep %08x", rc);
    if (R_FAILED(rc)) {
        rc = appletStartSleepSequence(true);
        LOG("ui: sleep timer: StartSleepSequence %08x", rc);
    }
}

// Holding A (or a finger) on a track, album or playlist: after HOLD_S a popup to queue it.
#define HOLD_S 0.5f
static u64 g_hold_at;  // when A went down on the item (0: not held)
static bool g_hold_fired;
static u64 g_frame, g_hold_frame;
// Up or Down held in a long list speeds up (Luke): after a moment at the usual 14 rows a second
// it climbs to FAST_MAX over FAST_RAMP seconds. g_rep_n: how many rows this step is.
#define FAST_MAX 90.f
#define FAST_WAIT 0.9f
#define FAST_RAMP 4.f
static u64 g_fast_frame;  // the last frame a list that can speed up had the buttons
static int g_rep_n = 1;
static float g_fast;      // 0 usual speed .. 1 full speed

// Popups: POP_ADD (Play next / Add to queue) and POP_QITEM (an entry on the Queue screen).
enum { POP_NONE, POP_ADD, POP_QITEM, POP_CONFIRM, POP_ACCOUNTS, POP_ARTISTS };  // POP_ACCOUNTS: Switch user  // POP_CONFIRM: delete g_pop_item (a playlist)? or log out
static bool g_confirm_logout;  // POP_CONFIRM is for logging out
static TidalAccount g_accts[6];   // POP_ACCOUNTS: accounts signed in before (Luke 18 Dec)
static int g_acct_n;
static volatile bool g_acct_switched;  // the main loop resets for the new account
static volatile long long g_rx_switch;  // the phone page asked for this account
static volatile int g_switch_result;   // tidalSwitchTo's answer, for the phone
static bool g_confirm_bg;      // POP_CONFIRM offers the background player (asked once, Luke 17 Dec)
#define BG_ASKED_FILE APP_DIR "/bg-asked"  // asked once: never again (Settings still has it)
static bool g_login_from_settings;  // Switch user was chosen in Settings
static int g_pop, g_pop_sel;
static Item g_pop_item;
static int g_pop_section, g_pop_index;
static char g_pop_pl[64];  // POP_ADD on a track of the user's own playlist: that playlist, else ""
static int g_pop_view, g_pop_vi;  // its view and the track's place in that view's list
enum { MOVE_NONE, MOVE_QUEUE, MOVE_PL };
static int g_move;                          // a track picked up with "Move" (see moveStart)
static int g_move_sec, g_move_i, g_move_from, g_move_view, g_move_ord;
static char g_move_pl[64], g_move_id[64];  // and the track's id: the queue shifts under it
static void moveStart(int kind);
// Move mode's animation, as in the web remote: rows ease to where they go, in slots (rows).
#define MOVE_MAX 8192
static float g_mv_off[MOVE_MAX];  // each row's offset from its own slot (the others make room)
static float g_mv_lift;            // where the picked-up row is drawn, as a fractional slot
static bool g_mv_touch;            // a finger is dragging it (nothing is moved until it lets go)
static int g_mv_to;                // the slot it would be dropped in
static float moveRowOff(int j)
{
    if (j < 0 || j >= MOVE_MAX) return 0;
    float t = 0;
    if (g_mv_touch) t = g_move_i < j && j <= g_mv_to ? -1.f : g_mv_to <= j && j < g_move_i ? 1.f : 0.f;
    g_mv_off[j] += (t - g_mv_off[j]) * 0.3f;
    if (fabsf(t - g_mv_off[j]) < 0.01f) g_mv_off[j] = t;
    return g_mv_off[j];
}
static float moveLiftPos(void)
{
    if (!g_mv_touch) {
        g_mv_lift += ((float)g_move_i - g_mv_lift) * 0.35f;
        if (fabsf((float)g_move_i - g_mv_lift) < 0.01f) g_mv_lift = (float)g_move_i;
    }
    return g_mv_lift;
}
static bool g_pop_movable;        // the list is in the playlist's own order
// An album or playlist being fetched to go into the queue.
static u32 g_qadd_seq;
static bool g_qadd_next;
static char g_qadd_name[192];

// Text pages: an artist's bio and an album's credits (fetched on the action thread).
static void textRequest(int kind, const char *id);
static void textOpen(int kind, const char *id, const char *title, const char *sub, const char *cover);
static void drawTextBody(View *v);
static bool shelfView(const View *v);
static void drawArtistHero(View *v, int y);
static void drawBioPopup(View *v);
static void drawHome(View *v);
static bool g_bio_sel, g_bio_in;  // artist page: on its bio panel; scrolling inside it
static bool g_art_like;  // artist page: on its heart (above the bio panel)
static bool g_art_radio;  // artist page: on its Artist radio button (left of the heart)
static void artistRadio(const char *artist_id, const char *name, const char *cover);
static float g_bio_scroll, g_bio_scroll_target;
static bool g_bio_pop;      // the whole bio in a popup over the browse panel
static float g_biop_scroll, g_biop_scroll_target;
static bool g_alb_credits;  // an album page showing its credits in place of its tracks
static float g_auto_hold;   // seconds before text starts (or restarts) scrolling by itself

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
    v->grid = job == JOB_FAV_ALBUMS || job == JOB_PLAYLISTS || job == JOB_FAV_ARTISTS || job == JOB_MIXES;
    if (job == JOB_HOME || job == JOB_ARTIST || job == JOB_PAGE) homeReset(), g_home_tabs = false;
    g_bio_sel = g_bio_in = g_bio_pop = g_alb_credits = g_art_like = g_art_radio = false;
    g_bio_scroll = g_bio_scroll_target = 0;
    if (job == JOB_ARTIST && arg && arg[0]) textRequest(TEXT_BIO, arg);  // its first lines go under the name
    if (job == JOB_TEXT) {  // its words come from the action thread (textRequest)
        v->loading = false;
        return;
    }
    submit(job, arg, g_view_count - 1);
    v->seq = g_seq;
}

static void kbdOpen(void);
static int g_kbd_mode;  // what the on-screen keyboard is for: 0 search, 1 a new playlist's name, 2 a new name for one,
                        // 3 the party admin password
static void partyPassword(const char *pw);
static void pickCreate(const char *name);
static void plRename(const char *name);

// The system keyboard. On kaiHEN it has failed with LibAppletBadExit. libnx gives
// that same code when the user cancels, so a quick return counts as "didn't open".
// When it doesn't open it is tried again telling it we're an older system (games
// built for older firmware still get a keyboard); after that our own is used.
static int g_swkbd_state;  // 0 untried, 1 works, -1 doesn't

static bool g_swkbd_pw;  // it hides what is typed
static const char *g_swkbd_ok = "Search";  // the keyboard's OK button
static const char *g_swkbd_init;           // text it starts with (NULL: empty)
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
            if (g_swkbd_pw) swkbdConfigMakePresetPassword(&kbd);
            else swkbdConfigMakePresetDefault(&kbd);
            swkbdConfigSetHeaderText(&kbd, title);
            swkbdConfigSetOkButtonText(&kbd, g_swkbd_ok);
            swkbdConfigSetStringLenMax(&kbd, 120);
            if (g_swkbd_init) swkbdConfigSetInitialText(&kbd, g_swkbd_init);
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
    if (sign_out) {  // (switching keeps the music until the new account is approved)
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

// The phone page's account controls (sign in, switch user, sign out) while the app is open,
// as the background plugin has them (/api/x/); the main loop does them (it owns the screens).
static volatile int g_rx_acct;  // 1 switch user / sign in, 2 cancel that, 3 sign out
static json_t *appAccountJson(void)
{
    json_t *o = json_object();
    json_object_set_new(o, "signed_in", json_boolean(tidalSignedIn()));
    json_object_set_new(o, "user", json_string(tidalUserName() ? tidalUserName() : ""));
    json_object_set_new(o, "lossless", json_boolean(tidalIsLossless()));
    mutexLock(&g_job_lock);
    TidalLogin l = g_login;
    int r = g_login_result;
    mutexUnlock(&g_job_lock);
    bool on = g_screen == SCREEN_LOGIN;
    const char *st = on && r < 0 ? "failed" : on && l.user_code[0] ? "waiting" : "";
    json_object_set_new(o, "login", json_string(st));
    if (!strcmp(st, "waiting")) {
        char url[160];
        snprintf(url, sizeof url, "%s%s", strncmp(l.url, "http", 4) ? "https://" : "", l.url);
        json_object_set_new(o, "url", json_string(url));
        json_object_set_new(o, "code", json_string(l.user_code));
    }
    if (!strcmp(st, "failed")) json_object_set_new(o, "error", json_string(l.error[0] ? l.error : "Sign-in failed"));
    return o;
}
static json_t *appRoute(const char *method, const char *path, const char *query)
{
    if (!strcmp(path, "/api/x/account")) return appAccountJson();
    if (!strcmp(path, "/api/x/accounts")) {
        TidalAccount a[8];
        int n = tidalAccounts(a, 8);
        json_t *arr = json_array();
        for (int i = 0; i < n; i++)
            json_array_append_new(arr, json_pack("{s:I, s:s, s:s}", "id", (json_int_t)a[i].id, "name", a[i].name, "pic", a[i].pic));
        return json_pack("{s:o}", "accounts", arr);
    }
    if (strcmp(method, "POST")) return NULL;
    if (!strcmp(path, "/api/x/switch")) {
        const char *q = query ? strstr(query, "id=") : NULL;
        long long want = q ? atoll(q + 3) : 0;
        if (want <= 0) return json_pack("{s:s}", "error", "No account");
        g_switch_result = 0;
        g_rx_switch = want;
        for (int i = 0; i < 200 && g_rx_switch; i++) svcSleepThread(50000000ULL);
        json_t *o = appAccountJson();
        if (g_switch_result < 0) json_object_set_new(o, "relogin", json_true());
        else if (tidalUserId() != want) json_object_set_new(o, "error", json_string("Couldn't switch: try again"));
        return o;
    }
    int ask = !strcmp(path, "/api/x/login") ? 1 : !strcmp(path, "/api/x/logincancel") ? 2 : !strcmp(path, "/api/x/signout") ? 3 : 0;
    if (!ask) return NULL;  // (not /api/x/pause or info: those are the plugin's)
    g_rx_acct = ask;
    for (int i = 0; i < 80; i++) {  // until the main loop has it going (a sign-in: its code is here)
        svcSleepThread(50000000ULL);
        if (g_rx_acct) continue;
        if (ask != 1) break;
        mutexLock(&g_job_lock);
        bool ready = g_login.user_code[0] || g_login_result < 0;
        mutexUnlock(&g_job_lock);
        if (ready) break;
    }
    return appAccountJson();
}

static void sleepGoHome(void)
{
    if (g_screen == SCREEN_LOGIN) return;
    LOG("ui: back to Home after the sleep timer");
    g_focus_bar = g_seek_grab = false;
    g_focus_list = false;
    g_screen = SCREEN_BROWSE;
    g_menu = MENU_HOME;
    if (g_settings_page || g_view_count != 1 || g_views[0].job != JOB_HOME) openView("Home", JOB_HOME, "0", true);
}

static void openMenu(int m)
{
    switch (m) {
    case MENU_TRACKS: openView("My Tracks", JOB_FAV_TRACKS, NULL, true); break;
    case MENU_ALBUMS: openView("My Albums", JOB_FAV_ALBUMS, NULL, true); break;
    case MENU_PLAYLISTS: {
        openView("My Playlists", JOB_PLAYLISTS, NULL, true);
        DoJob j = {.kind = DO_MY_PL};  // which are theirs, fresh (made or renamed on another device)
        doPost(&j);
        break;
    }
    case MENU_HOME: openView("Home", JOB_HOME, "0", true); break;
    case MENU_MIXES: openView("My Mixes & Radio", JOB_MIXES, NULL, true); break;
    case MENU_ARTISTS: openView("My Artists", JOB_FAV_ARTISTS, NULL, true); break;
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
        g_ctl_page = g_ctl_listen = g_credits = g_anim_page = false;
        g_set_sel = 0;
        g_set_col = 0;
        g_set_tabs = false;
        break;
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
        if (g_autoqueue && shelfView(v)) {
            // Only the tracks of its own row: Home also holds albums, mixes and row titles.
            int first = index, last = index;
            while (first > 0 && v->list.items[first - 1].kind == ITEM_TRACK) first--;
            while (last + 1 < v->list.count && v->list.items[last + 1].kind == ITEM_TRACK) last++;
            playerPlayList(v->list.items + first, last - first + 1, index - first);
        } else if (g_autoqueue) playerPlayList(v->list.items, v->list.count, index);
        else playerPlayList(it, 1, 0);
        playerSetContextName(v->title);
    } else if (it->kind == ITEM_ALBUM || it->kind == ITEM_PLAYLIST) {
        char cover[64], plsub[160] = "";
        snprintf(cover, sizeof cover, "%s", it->cover);
        if (it->kind == ITEM_PLAYLIST) {  // "1758 tracks  ·  by X  ·  4 hr 12 min" under the title (Luke)
            int m = (it->duration + 30) / 60;
            if (m >= 60) snprintf(plsub, sizeof plsub, "%.120s  ·  %d hr %d min", it->subtitle, m / 60, m % 60);
            else if (m) snprintf(plsub, sizeof plsub, "%.120s  ·  %d min", it->subtitle, m);
            else snprintf(plsub, sizeof plsub, "%.120s", it->subtitle);
        }
        openView(it->title, it->kind == ITEM_ALBUM ? JOB_ALBUM : JOB_PLAYLIST, it->id, false);
        View *nv = &g_views[g_view_count - 1];
        snprintf(nv->cover, sizeof nv->cover, "%s", cover);
        if (plsub[0]) snprintf(nv->sub, sizeof nv->sub, "%s", plsub);
        if (it->kind == ITEM_ALBUM) {
            Item *src = NULL;  // it may have moved if openView dropped a view; find it again
            View *pv = g_view_count > 1 ? &g_views[g_view_count - 2] : NULL;
            for (int i = 0; pv && i < pv->list.count; i++)
                if (strcmp(pv->list.items[i].id, nv->arg) == 0) src = &pv->list.items[i];
            if (src && src->released) snprintf(nv->sub, sizeof nv->sub, "%s  ·  %d", src->artist, src->released / 10000);
            else if (src) snprintf(nv->sub, sizeof nv->sub, "%s", src->artist);
        }
    } else if (it->kind == ITEM_MIX) {
        char cover[64];
        snprintf(cover, sizeof cover, "%s", it->cover);
        openView(it->title, JOB_MIX, it->id, false);
        snprintf(g_views[g_view_count - 1].cover, sizeof g_views[0].cover, "%s", cover);
    } else if (it->kind == ITEM_ARTIST) {
        char cover[64];
        snprintf(cover, sizeof cover, "%s", it->cover);
        openView(it->title, JOB_ARTIST, it->id, false);
        snprintf(g_views[g_view_count - 1].cover, sizeof g_views[0].cover, "%s", cover);
    } else if (it->kind == ITEM_MENU && strncmp(it->id, "links:", 6) == 0) {  // Explore: Genres, Moods
        openView(it->title, JOB_LINKS, it->id + 6, false);
    } else if (it->kind == ITEM_MENU && strncmp(it->id, "pages/", 6) == 0) {  // one genre or mood
        openView(it->title, JOB_PAGE, it->id, false);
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
       ACT_NORM, ACT_EQ_SAVE, ACT_THEME, ACT_CTL_OPEN, ACT_CTL_ROW, ACT_CTL_BACK, ACT_SS, ACT_AUTOQUEUE, ACT_QUEUE_OPEN,
       ACT_POP_PICK, ACT_POP_CLOSE, ACT_GAPLESS, ACT_XFADE, ACT_LYRICS, ACT_LYRIC_SEEK, ACT_VISLYR, ACT_VSHUF, ACT_ANIM, ACT_Q_ITEM, ACT_Q_CLEAR, ACT_Q_BACK, ACT_Q_AREA, ACT_LIKE, ACT_PICK_ROW,
       ACT_PICK_CLOSE, ACT_HOME_TAB, ACT_ACCOUNT, ACT_INFO, ACT_BIO, ACT_PAGE_LIKE, ACT_SLEEP, ACT_FILTER_MENU, ACT_FILTER_PICK, ACT_FILTER_CLOSE, ACT_HOME_LINK, ACT_EQ_MODE, ACT_UPDATE, ACT_UPD_PICK, ACT_UPD_CANCEL, ACT_ALB_ARTIST, ACT_ART_RADIO, ACT_UNDO, ACT_FULL_LINK, ACT_SET_TAB, ACT_REMOTE, ACT_BGPLUGIN, ACT_BGPLAY, ACT_PARTY, ACT_PARTYPW, ACT_PLIMIT, ACT_FIND, ACT_VPICK_OPEN, ACT_VPICK, ACT_VPICK_CLOSE, ACT_QR };
// Self-update (Settings > Updates); defined before main().
static void updAction(int act, int arg);
static const char *updRowLabel(void);
static bool g_upd_auto = true;  // check for updates at start and every 30 minutes
static bool g_upd_known;  // a check has answered (the row says whether there is an update)
static char g_upd_avail[32];  // a newer release found by any check ("" none): the row offers Update

static bool g_sort_menu;  // the sort list is open
static bool g_filter_menu;  // the search filter is open
static int g_filter_sel, g_filter_was;  // its row; the filter when it opened
static float g_filter_a;
static int g_sort_sel;    // highlighted row in it

// A touch target, and the shape its press lights up (the control as drawn; fr < 0: none given).
typedef struct { int x, y, w, h, act, arg; short fx, fy, fw, fh, fr; } Hit;
static Hit g_hits[256];
static int g_hit_count;
static bool g_hit_added;

static void hit(int x, int y, int w, int h, int act, int arg)
{
    g_hit_added = false;
    if (g_hit_off) return;
    if (g_hit_count < 256) g_hits[g_hit_count++] = (Hit){x, y, w, h, act, arg, 0, 0, 0, 0, -1}, g_hit_added = true;
}

// The shape of the control the last hit() belongs to: a rounded rectangle (r = h / 2 for a pill,
// a circle when w == h).
static void hitShape(int x, int y, int w, int h, int r)
{
    if (!g_hit_added) return;
    Hit *t = &g_hits[g_hit_count - 1];
    t->fx = (short)x, t->fy = (short)y, t->fw = (short)w, t->fh = (short)h, t->fr = (short)r;
}
static void hitCircle(int cx, int cy, int r) { hitShape(cx - r, cy - r, 2 * r, 2 * r, r); }

static const Hit *hitAt(int x, int y)
{
    for (int i = g_hit_count - 1; i >= 0; i--) {
        const Hit *h = &g_hits[i];
        if (x >= h->x && x < h->x + h->w && y >= h->y && y < h->y + h->h) return h;
    }
    return NULL;
}

// Match the action against this frame's layout so a press follows its control while scrolling.
static struct {
    int act, arg, screen;
    u32 view_seq;
    u64 at;
} g_press;

static void pressFeedback(int act, int arg)
{
    g_press.act = act;
    g_press.arg = arg;
    g_press.screen = g_screen;
    g_press.view_seq = g_view_count ? g_views[g_view_count - 1].seq : 0;
    g_press.at = armGetSystemTick();
}

static void drawPressFeedback(void)
{
    // The control may be on the next screen too (the bar's buttons): it carries on lighting there.
    if (!g_press.at) return;
    float t = armTicksToNs(armGetSystemTick() - g_press.at) / 360000000.f;
    if (t >= 1.f || (g_view_count && g_press.view_seq != g_views[g_view_count - 1].seq)) return;
    for (int i = g_hit_count - 1; i >= 0; i--) {
        const Hit *h = &g_hits[i];
        if (h->act != g_press.act || h->arg != g_press.arg) continue;
        if (h->act == ACT_NONE || h->act == ACT_LIST_AREA || h->act == ACT_Q_AREA ||
            (h->w >= SCREEN_W && h->h >= SCREEN_H)) return;
        int cx = h->x + h->w / 2, cy = h->y + h->h / 2;
        if (hitAt(cx, cy) != h) continue;  // another control or a modal covers this one
        // The control's own shape, lit and fading.
        int x, y, w, height, radius;
        if (h->fr >= 0) {
            x = h->fx, y = h->fy, w = h->fw, height = h->fh, radius = h->fr;
        } else {
            w = h->w - 8, height = h->h - 8;
            x = cx - w / 2, y = cy - height / 2;
            radius = height < 44 ? height / 2 : 18;
        }
        if (w < 8 || height < 8) return;
        gfxLayerBegin(x - 1, y - 1, w + 2, height + 2);
        if (w == height && radius * 2 >= w) gfxCircle(x + w / 2, y + height / 2, w / 2, C_ACCENT);
        else gfxRoundRect(x, y, w, height, radius, C_ACCENT);
        gfxLayerEnd((int)(120.f * (1.f - t)));
        return;
    }
}

// ---------------------------------------------------------------- drawing helpers

// The sidebar is as wide as its widest text (the logo, or the longest menu item in bold) plus the
// gap the logo icon has from the screen's left edge; sidebarMeasure() sets it at the first frame.
static int g_side_w = 270;
#define SIDEBAR_W g_side_w
#define SIDE_ICON_X 24  // the logo icon's gap from the left edge
#define LIST_X (g_side_w + 30)
#define LIST_TOP0 92                // the list's top, under the header
static int g_list_cols = 2;  // one column on an album of under 13 tracks, so they run down in order
static int g_list_top = LIST_TOP0;  // lower on an album page, under its artwork and title
#define LIST_TOP g_list_top
#define ALBUM_HERO 196     // an album page's artwork, title and buttons, above its tracks
#define ALBUM_ROW_H 56     // its tracks, packed tighter
#define ARTIST_HERO 262    // an artist page's picture, name and bio, above its rows (scrolls with them)
#define LIST_BOTTOM 606
#define LIST_W (1250 - LIST_X)  // the right edge stays where it was
#define ROW_H 76
#define LIST_COLS g_list_cols
#define COL_GAP 34
#define COL_W ((LIST_W - COL_GAP) / LIST_COLS)
#define THUMB_S 60
#define GRID_COLS 5
#define TILE 168
#define TILE_GAP ((LIST_W - GRID_COLS * TILE) / (GRID_COLS - 1))  // the grid fills the width
#define TILE_H 252

static void fmtTime(double s, char *out, size_t size)
{
    if (s < 0) s = 0;
    int t = (int)s;
    snprintf(out, size, "%d:%02d", t / 60, t % 60);
}

// ---------------------------------------------------------------- genre / mood collages
// A genre or mood tile shows the covers of the first four tracks on its page, 2x2, like a
// playlist mosaic. They are fetched one page at a time on their own thread, only for tiles that
// have been on screen, and kept on the SD card so the next launch shows them at once (and
// fetches each again once, in case the page changed).
#define COLLAGE_MAX 96
#define COLLAGE_FILE "sdmc:/switch/sw2tide/collages.txt"
typedef struct { char path[64]; char cover[4][40]; int n; int state; bool empty; } Collage;  // empty: the page has nothing to show  // state 0 old/none, 1 wanted, 2 fresh
static Collage g_col[COLLAGE_MAX];
static int g_col_count;
static Mutex g_col_lock;
static Thread g_col_thread;
static volatile bool g_col_run;
static volatile bool g_col_prime;  // signed in (launch or sign-in): fetch every genre and mood's collage now
static int collageGet(const char *path, char out[4][40]);

static void collageSave(void)
{
    FILE *f = fopen(COLLAGE_FILE, "w");
    if (!f) return;
    mutexLock(&g_col_lock);
    for (int i = 0; i < g_col_count; i++)
        if (g_col[i].n || g_col[i].empty) {
            fprintf(f, "%s %d", g_col[i].path, g_col[i].n);
            for (int k = 0; k < 4; k++) fprintf(f, " %s", g_col[i].cover[k][0] ? g_col[i].cover[k] : "-");
            fprintf(f, "\n");
        }
    mutexUnlock(&g_col_lock);
    fclose(f);
}

static void collageLoad(void)
{
    FILE *f = fopen(COLLAGE_FILE, "r");
    if (!f) return;
    Collage c;
    memset(&c, 0, sizeof c);
    while (g_col_count < COLLAGE_MAX && fscanf(f, "%63s %d %39s %39s %39s %39s", c.path, &c.n, c.cover[0], c.cover[1],
                                               c.cover[2], c.cover[3]) == 6) {
        for (int k = 0; k < 4; k++)
            if (strcmp(c.cover[k], "-") == 0) c.cover[k][0] = 0;
        c.state = 0;
        c.empty = c.n == 0;
        g_col[g_col_count++] = c;
        memset(&c, 0, sizeof c);
    }
    fclose(f);
}

static void collageMain(void *arg)
{
    (void)arg;
    tidalQuietThread();
    while (g_col_run) {
        if (g_col_prime && tidalSignedIn()) {  // queue them all, before anyone opens Explore
            g_col_prime = false;
            static const char *const which[2] = {"Genres", "Moods"};
            for (int w = 0; w < 2; w++) {
                ItemList l;
                tidalPageLinks(which[w], &l);
                for (int i = 0; i < l.count; i++) {
                    char cv[4][40];
                    int n = collageGet(l.items[i].id, cv);
                    for (int k = 0; k < n && k < 4; k++) artPrefetch(cv[k], 75);  // known ones: their pictures too
                }
                itemListFree(&l);
            }
            LOG("collage: %d genre and mood pages queued", g_col_count);
        }
        char path[64] = "";
        mutexLock(&g_col_lock);
        for (int i = 0; i < g_col_count && !path[0]; i++)
            if (g_col[i].state == 1) snprintf(path, sizeof path, "%s", g_col[i].path);
        mutexUnlock(&g_col_lock);
        if (!path[0]) {
            svcSleepThread(100000000ull);
            continue;
        }
        ItemList l;
        tidalPage(path, &l);
        char cv[4][40] = {{0}};
        int n = 0;
        // The first tracks' covers; when the page has too few tracks, any other covers on it.
        for (int pass = 0; pass < 2 && n < 4; pass++)
            for (int i = 0; i < l.count && n < 4; i++) {
                Item *it = &l.items[i];
                if (!it->cover[0] || strlen(it->cover) >= sizeof cv[0] || (pass == 0) != (it->kind == ITEM_TRACK)) continue;
                bool dup = false;
                for (int k = 0; k < n; k++) dup |= strcmp(cv[k], it->cover) == 0;
                if (!dup) snprintf(cv[n++], sizeof cv[0], "%s", it->cover);
            }
        bool failed = l.count == 0 && l.error[0];  // a network or server error, not an empty page
        itemListFree(&l);
        mutexLock(&g_col_lock);
        for (int i = 0; i < g_col_count; i++)
            if (strcmp(g_col[i].path, path) == 0) {
                g_col[i].state = 2;
                if (!failed) g_col[i].empty = n == 0;
                if (n || !failed) {
                    g_col[i].n = n;
                    for (int k = 0; k < 4; k++) snprintf(g_col[i].cover[k], sizeof cv[0], "%s", k < n ? cv[k] : "");
                }
            }
        mutexUnlock(&g_col_lock);
        if (!failed) collageSave();
        for (int k = 0; k < n; k++) artPrefetch(cv[k], 75);
    }
}

// Explore: drops genre and mood tiles whose pages were found empty (TIDAL Magazine and the like),
// then any row left with nothing in it. Pages not checked yet stay until they have been.
static void collageDropEmpty(ItemList *l)
{
    int w = 0;
    mutexLock(&g_col_lock);
    for (int r = 0; r < l->count; r++) {
        Item *it = &l->items[r];
        bool drop = false;
        if (it->kind == ITEM_MENU && strncmp(it->id, "pages/", 6) == 0)
            for (int i = 0; i < g_col_count; i++)
                if (strcmp(g_col[i].path, it->id) == 0) drop = g_col[i].empty;
        if (!drop) l->items[w++] = *it;
    }
    mutexUnlock(&g_col_lock);
    l->count = w;
    w = 0;
    for (int r = 0; r < l->count; r++) {
        bool bare = l->items[r].kind == ITEM_HEADER && (r + 1 == l->count || l->items[r + 1].kind == ITEM_HEADER);
        if (!bare) l->items[w] = l->items[r], l->items[w].order = w, w++;
    }
    l->count = l->total = w;
}

// The four covers for a page tile (0 until known); asks for them the first time it's drawn.
static int collageGet(const char *path, char out[4][40])
{
    int n = 0;
    mutexLock(&g_col_lock);
    Collage *c = NULL;
    for (int i = 0; i < g_col_count && !c; i++)
        if (strcmp(g_col[i].path, path) == 0) c = &g_col[i];
    if (!c && g_col_count < COLLAGE_MAX) {
        c = &g_col[g_col_count++];
        memset(c, 0, sizeof *c);
        snprintf(c->path, sizeof c->path, "%s", path);
    }
    if (c) {
        if (c->state == 0) c->state = 1;
        n = c->n;
        for (int k = 0; k < 4; k++) snprintf(out[k], 40, "%s", c->cover[k]);
    }
    mutexUnlock(&g_col_lock);
    return n;
}

// ---- load-in animations
// Items animate in one after another when a page's list arrives; artwork when it arrives after
// its tile was already on screen without it. Nothing animates again when scrolled back to.
#define ANIM_ART_MS 420
#define ANIM_ITEM_MS 420
#define ANIM_STEP_MS 35
static double msSince(u64 t) { return armTicksToNs(armGetSystemTick() - t) / 1e6; }

// How far item k (its place on screen, from 0) is in: below 0 not begun, 1 in place.
static float itemAnimT(View *v, int k)
{
    if (!v->shown) v->shown = armGetSystemTick(), v->shown_first = k;
    if (g_anim == ANIM_OFF || g_move) return 1;
    k -= v->shown_first;
    k = k < 0 ? 0 : k > 12 ? 12 : k;
    double ms = msSince(v->shown) - k * ANIM_STEP_MS;
    return ms >= ANIM_ITEM_MS ? 1 : (float)(ms / ANIM_ITEM_MS);
}

typedef struct { uint32_t key; u64 miss, start; } ArtSeen;
static ArtSeen g_art_seen[512];
static float artAnimT(const char *cover, int size, bool have)
{
    uint32_t h = 2166136261u ^ (uint32_t)size;
    for (const char *c = cover; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    ArtSeen *a = &g_art_seen[h % 512];
    if (!have) {
        if (a->key != h) *a = (ArtSeen){.key = h};
        a->miss = armGetSystemTick();
        a->start = 0;
        return 0;
    }
    if (a->key != h || !a->miss || g_anim == ANIM_OFF) return 1;
    if (!a->start) {  // it has just come, and its empty tile was on screen
        if (msSince(a->miss) > 300) {
            a->miss = 0;
            return 1;
        }
        a->start = armGetSystemTick();
    }
    double ms = msSince(a->start);
    if (ms < ANIM_ART_MS) return (float)(ms / ANIM_ART_MS);
    a->miss = 0;
    return 1;
}

static void drawArtEmpty(int x, int y, int size)
{
    gfxRect(x, y, size, size, C_SEL);
    // A note glyph so empty tiles don't look broken.
    gfxCircle(x + size / 2 - size / 10, y + size * 6 / 10, size / 9, RGB(70, 76, 92));
    gfxRect(x + size / 2 - size / 10 + size / 9 - 3, y + size / 4, 4, size * 35 / 100, RGB(70, 76, 92));
}

// A cover t of the way in (1: there).
static void drawArtIn(const Art *a, int x, int y, int size, int style, float t)
{
    if (t < 1) {
        drawArtEmpty(x, y, size);
        if (t <= 0) return;
        if (style == ANIM_ZOOM) {
            gfxImageZoom(x, y, size, size, a->rgba, a->w, a->h, t);
            return;
        }
        gfxAnimBegin(x, y, size, size);
    }
    gfxImage(x, y, size, size, a->rgba, a->w, a->h);
    if (t < 1) gfxAnimEnd(style, t);
}

static uint64_t itemAnimKey(const Item *it, int size, bool sel, bool playing, Art *art, float *art_t);
static float holdFrac(void);
static bool itemLiked(const Item *it);
static bool g_art_moving;  // a cover drawn since this was cleared is still coming in (so no snapshot yet)
static void drawArt(const char *cover, int x, int y, int size, bool large)
{
    Art a;
    bool have = cover && (large ? artLarge(cover, &a) : artThumbSized(cover, size, &a));
    float t = cover && cover[0] ? artAnimT(cover, size, have) : 1;
    if (t < 1) g_art_moving = true;
    if (have) drawArtIn(&a, x, y, size, g_anim, t);
    else drawArtEmpty(x, y, size);
}

// A number for all that a tile shows while it comes in, so its picture can be kept from frame to frame
// (gfxAnimBeginKeep); 0 when it may change every frame. Colours are left out: a theme that moves
// (Rainbow) holds still on a tile for the 0.4 s it takes to come in. A cover that is itself coming in
// (*art_t under 1) isn't part of the picture: the tile is kept with its empty cover, and the cover
// goes over it (itemAnimArt).
static uint64_t itemAnimKey(const Item *it, int size, bool sel, bool playing, Art *art, float *art_t)
{
    *art_t = 1;
    // (the tile under the cursor is in the accent colour, too big an area to hold still: never kept)
    if (g_anim != ANIM_ZOOM || (sel && g_focus_list)) return 0;
    bool have = it->cover[0] && artThumbSized(it->cover, size, art);
    if (it->cover[0]) *art_t = artAnimT(it->cover, size, have);  // (as drawArt)
    if (!have) *art_t = 1;
    uint64_t h = 1469598103934665603ull;
    const char *parts[] = {it->id, it->title, it->subtitle, it->cover};
    for (int p = 0; p < 4; p++)
        for (const char *c = parts[p]; *c; c++) h = (h ^ (uint8_t)*c) * 1099511628211ull;
    uint32_t bits[] = {(uint32_t)it->kind, (uint32_t)size, sel, playing, have && *art_t >= 1, itemLiked(it)};
    for (size_t i = 0; i < sizeof bits / sizeof bits[0]; i++) h = (h ^ bits[i]) * 1099511628211ull;
    return h ? h : 1;
}
static void itemAnimArt(const Art *art, float art_t, int x, int y, int size)
{
    if (art_t >= 1) return;
    gfxImageZoomOver(x, y, size, size, art->rgba, art->w, art->h, art_t);
    g_art_moving = true;
}

// Icons are drawn so their visual centre sits on (cx, cy).
static void drawPlayIcon(int cx, int cy, int s, uint32_t c)
{
    // A triangle looks centred when its box sits a little right of centre.
    float l = cx - s * 0.36f, r = cx + s * 0.5f;
    gfxAABegin(cx - s, cy - s, 2 * s, 2 * s);
    gfxTriF(l, cy - s / 2.f, l, cy + s / 2.f, r, (float)cy, c);
    gfxAAEnd(c);
}

// A small speaker with two sound waves, s across: marks the track that is playing in lists.
static void drawSpeakerIcon(int cx, int cy, int s, uint32_t c)
{
    float u = s / 16.f, x0 = cx - 8 * u;
    gfxAABegin(cx - s, cy - s, 2 * s, 2 * s);
    gfxRectF(x0, cy - 2.5f * u, 3 * u, 5 * u, c);
    gfxTriF(x0 + 2 * u, cy - 2.5f * u, x0 + 7 * u, cy - 6.5f * u, x0 + 2 * u, cy + 2.5f * u, c);
    gfxTriF(x0 + 7 * u, cy - 6.5f * u, x0 + 7 * u, cy + 6.5f * u, x0 + 2 * u, cy + 2.5f * u, c);
    for (int w = 0; w < 2; w++) {  // the waves: arcs of 70 degrees either side
        float r = (w ? 7.5f : 4.5f) * u, ox = x0 + 7.5f * u;
        for (int k = 0; k < 6; k++) {
            float a0 = -1.22f + k * 0.407f, a1 = a0 + 0.407f;
            gfxLine(ox + r * cosf(a0), cy + r * sinf(a0), ox + r * cosf(a1), cy + r * sinf(a1), 1.6f * u, c);
        }
    }
    gfxAAEnd(c);
}

static void drawPauseIcon(int cx, int cy, int s, uint32_t c)
{
    float bw = s * 0.3f, gap = s * 0.22f;
    gfxAABegin(cx - s, cy - s, 2 * s, 2 * s);
    gfxRectF(cx - gap / 2 - bw, cy - s / 2.f, bw, (float)s, c);
    gfxRectF(cx + gap / 2, cy - s / 2.f, bw, (float)s, c);
    gfxAAEnd(c);
}

static void drawSkipIcon(int cx, int cy, int s, bool next, uint32_t c)
{
    float d = next ? 1.f : -1.f, h = s / 2.f, bar = s * 0.16f;
    float back = cx - d * s * 0.42f, tip = cx + d * (s * 0.42f - bar);
    gfxAABegin(cx - s, cy - s, 2 * s, 2 * s);
    gfxTriF(back, cy - h, back, cy + h, tip, (float)cy, c);
    gfxRectF(next ? tip : tip - bar, cy - h, bar, (float)s, c);
    gfxAAEnd(c);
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
    gfxAABegin(cx - s, cy - s, 2 * s, 2 * s);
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
    gfxAAEnd(c);
}

// A loop with an arrow; mode REPEAT_ONE adds a 1 inside. bg is the colour behind it.
static void drawRepeatIcon(int cx, int cy, int s, int mode, uint32_t c, uint32_t bg)
{
    // As big as the shuffle icon; the 1 sits inside with room to spare.
    int w = (int)(s * 1.08f), h = (int)(s * 0.84f), t = s / 9 > 2 ? s / 9 : 2, r = h / 2;
    int x = cx - w / 2, y = cy - h / 2;
    (void)bg;
    gfxAABegin(cx - s, cy - s, 2 * s, 2 * s);
    gfxRoundRect(x, y, w, h, r, c);
    gfxAAErase(true);  // hollow, with a gap in the top edge
    gfxRoundRect(x + t, y + t, w - 2 * t, h - 2 * t, r - t, bg);
    gfxRect(cx - s / 6, y - 1, s / 3, t + 2, bg);
    gfxAAErase(false);  // and an arrow pointing right into the gap
    drawArrowHead(cx + s / 6.f + 1, y + t / 2.f, 1, 0, s * 0.24f, c);
    gfxAAEnd(c);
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

#define PILL_R 10  // pill buttons' corners: the same as the sidebar's highlight
static void drawButton(int x, int y, int w, int h, const char *label, bool primary, int act)
{
    gfxRoundRect(x, y, w, h, PILL_R, primary ? C_ACCENT : C_SEL);
    gfxTextC(x, y, w, h, 22, FONT_BOLD, primary ? C_ON_ACCENT : C_TEXT, label);
    hit(x, y, w, h, act, 0);
    hitShape(x, y, w, h, PILL_R);
}

// ---------------------------------------------------------------- login screen

static void drawLogin(bool waiting, const TidalLogin *l, int result)
{
    drawLogoWaves(80, 52, 54, C_ACCENT);
    gfxText(149, 49, 44, FONT_BOLD, RGB(0, 0, 0), "SW2TIDE");  // drop shadow
    gfxText(146, 46, 44, FONT_BOLD, C_ACCENT, "SW2TIDE");  // capitals' tops level with the icon's (52)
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

// An album's tracks come first, then TIDAL's rows (More albums by, Related...) after an ITEM_HEADER each.
static int albumTracks(const View *v)
{
    if (v->job != JOB_ALBUM) return v->list.count;
    for (int i = 0; i < v->list.count; i++)
        if (v->list.items[i].kind == ITEM_HEADER) return i;
    return v->list.count;
}
static int listColsOf(const View *v) { return v->job == JOB_ALBUM && albumTracks(v) < 13 ? 1 : 2; }
static int viewCols(const View *v) { return v->grid ? GRID_COLS : listColsOf(v); }
static int viewRowH(const View *v) { return v->grid ? TILE_H : v->job == JOB_ALBUM ? ALBUM_ROW_H : ROW_H; }
#define HOME_TILE 150
#define HOME_STRIDE 174
#define HOME_TITLE_H 42
#define HOME_SHELF_H 256
static int homeShelfCount(const View *v);
// Pages drawn as rows of tiles that slide sideways: Home, and an artist's page.
static bool shelfView(const View *v) { return v->job == JOB_HOME || v->job == JOB_ARTIST || v->job == JOB_PAGE; }
// Above a page's rows of tiles: an artist's header, or an album's tracks.
static int homeTop(const View *v)
{
    if (v->job == JOB_ARTIST) return ARTIST_HERO;
    if (v->job == JOB_ALBUM) return (albumTracks(v) + viewCols(v) - 1) / viewCols(v) * viewRowH(v) + 20;
    return 0;
}

static int contentHeight(const View *v)
{
    if (shelfView(v) || v->job == JOB_ALBUM) return homeShelfCount(v) * HOME_SHELF_H + homeTop(v);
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

// Liked (a favourite): tracks, albums, playlists, artists and saved mixes.
static void heartShape(float x, float cy, float w, float thick, bool fill, uint32_t c);
// The line under an item's name: for an album just its artist and year.
static const char *itemSub(const Item *it, char *buf, size_t n)
{
    if (it->kind != ITEM_ALBUM) return it->subtitle;
    if (it->released >= 10000000) snprintf(buf, n, "%s  \xc2\xb7  %d", it->artist, it->released / 10000);
    else snprintf(buf, n, "%s", it->artist);
    return buf;
}
static bool itemLiked(const Item *it)
{
    return (it->kind == ITEM_TRACK || it->kind == ITEM_ALBUM || it->kind == ITEM_PLAYLIST || it->kind == ITEM_ARTIST ||
            it->kind == ITEM_MIX) && tidalIsFav(it->kind, it->id);
}
// A small filled heart in a dark circle, on the bottom right corner of a liked item's cover.
static void likedBadge(const Item *it, int x, int y, int size);

// How far a hold has got, 0..1, for the fill under the item; nothing for a quick press.
static float holdFrac(void)
{
    if (!g_hold_at || g_hold_fired || g_hold_frame + 1 < g_frame) return 0;
    float s = armTicksToNs(armGetSystemTick() - g_hold_at) / 1e9f;
    float f = (s - 0.12f) / (HOLD_S - 0.12f);
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

// A picked-up row (move mode), as in the web remote: lifted, blue, with a grip at its right end.
static void moveLifted(int x, int y, int w, int h)
{
    gfxRectAlpha(x + 4, y + 8, w, h, RGB(0, 0, 0), 120);  // its shadow
    gfxRoundRect(x, y, w, h, 10, C_ACCENT_MID);
    for (int k = -1; k <= 1; k++) gfxRoundRect(x + w - 40, y + h / 2 + k * 7 - 1, 22, 3, 1, C_TEXT);
}

static View *moveView(void);
static void drawList(View *v, const PlayerStatus *ps)
{
    if (v->job == JOB_ALBUM && g_alb_credits) {  // the credits, where the tracks were
        drawTextBody(v);
        return;
    }
    int RH = viewRowH(v);
    int y0 = LIST_TOP - (int)v->scroll;
    int first = (int)v->scroll / RH * LIST_COLS, nt = albumTracks(v);
    if (first < 0) first = 0;
    if (nt < v->list.count) drawHome(v);  // an album's rows under its tracks
    bool listMixed = false;  // tracks among albums etc. (search): tracks get a label too
    for (int i = 1; i < nt && !listMixed; i++) listMixed = v->list.items[i].kind != v->list.items[0].kind;
    int lifted = g_move == MOVE_PL && v == moveView() ? g_move_i : -1;
    int start = lifted >= 0 && first > 0 ? first - LIST_COLS : first;  // rows sliding in from above
    if (start < 0) start = 0;
    for (int pass = 0; pass < 2; pass++)  // the picked-up row last, so it is on top
    for (int i = pass ? lifted : start; i < nt && i >= 0; i = pass ? -1 : i + 1) {
        if (!pass && i == lifted) continue;
        bool moving = i == lifted;
        float p = moving ? moveLiftPos() : lifted >= 0 ? (float)i + moveRowOff(i) : (float)i;
        int pa = (int)floorf(p), pb = pa + 1;
        float f = p - (float)pa;
        float xa = LIST_X + (pa % LIST_COLS) * (COL_W + COL_GAP), xb = LIST_X + (pb % LIST_COLS) * (COL_W + COL_GAP);
        float ya = y0 + (pa / LIST_COLS) * RH, yb = y0 + (pb / LIST_COLS) * RH;
        int x0 = (int)lroundf(xa + (xb - xa) * f), y = (int)lroundf(ya + (yb - ya) * f);
        if (y > LIST_BOTTOM + RH) {
            if (!pass) break;
            continue;
        }
        Item *it = &v->list.items[i];
        bool sel = i == v->sel && g_focus_list && g_head_sel < 0 && !g_focus_bar;  // (the cursor elsewhere: no row lit, Luke 19 Dec)
        float in = itemAnimT(v, i);
        if (in <= 0) {  // its turn hasn't come; its cover loads meanwhile
            artPrefetch(it->cover, THUMB_S);
            continue;
        }
        if (in < 1) gfxAnimBegin(x0 - 10, y, COL_W + 20, RH - 6);
        if (moving) moveLifted(x0 - 10, y, COL_W + 20, RH - 6);
        else if (sel) gfxRoundRect(x0 - 10, y, COL_W + 20, RH - 6, 10, g_focus_list ? C_ACCENT_DARK : C_SEL);
        float hf = sel ? holdFrac() : 0;
        if (hf > 0) gfxRoundRect(x0, y + RH - 13, (int)(COL_W * hf), 4, 2, C_ACCENT);
        bool playing = it->kind == ITEM_TRACK && ps->state != PLAYER_STOPPED && strcmp(ps->track.id, it->id) == 0;
        if (v->job == JOB_ALBUM && it->track_no) {
            // On an album every cover is the same: show the track number instead.
            char no[16];
            bool discs = false;  // a multi-disc album numbers every track disc-track
            for (int k = 0; k < v->list.count && !discs; k++) discs = v->list.items[k].disc > 1;
            if (discs) snprintf(no, sizeof no, "%d-%d", it->disc ? it->disc : 1, it->track_no);
            else snprintf(no, sizeof no, "%d", it->track_no);
            if (playing) drawSpeakerIcon(x0 + THUMB_S / 2, y + (RH - 6) / 2, 18, C_ACCENT);  // in its number's place
            else gfxTextC(x0, y, THUMB_S, RH - 6, 22, FONT_BOLD, C_DIM, no);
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
                           : it->kind == ITEM_ARTIST ? "ARTIST" : it->kind == ITEM_MIX ? "MIX"
                           : it->kind == ITEM_TRACK && listMixed ? "TRACK" : NULL;
        int tx = x0 + THUMB_S + 14;
        int dur_w = 0;
        char t[16] = "";
        if (it->duration && it->kind == ITEM_TRACK) {
            fmtTime(it->duration, t, sizeof t);
            dur_w = gfxTextWidth(16, FONT_REGULAR, t);
            gfxText(x0 + COL_W - dur_w, y + (v->job == JOB_ALBUM ? (RH - 6) / 2 - 10 : 12), 16, FONT_REGULAR, C_DIM, t);
        }
        if (itemLiked(it)) {  // a small heart, left of the duration
            int hy = y + (v->job == JOB_ALBUM ? (RH - 6) / 2 : 22);
            heartShape(x0 + COL_W - dur_w - (dur_w ? 15 : 8), hy - 2.f, 12, 2.f, true, C_ACCENT);
            dur_w += dur_w ? 24 : 20;
        }
        int x = tx;
        if (playing && !(v->job == JOB_ALBUM && it->track_no)) {  // a speaker before the name
            int sy = v->job == JOB_ALBUM ? y + (RH - 6) / 2 - 3 : y + 19;  // the middle of the name's capitals
            drawSpeakerIcon(x + 8, sy, 16, C_ACCENT);  // as tall as the small letters beside it (Luke, 19 Dec)
            x += 24;
        }
        if (kind) x += gfxText(x, y + 13, 13, FONT_BOLD, C_ACCENT, kind) + 8;
        if (v->job == JOB_ALBUM) {  // the header has artist and album: just the name
            gfxTextFit(x, y + (RH - 6) / 2 - 14, 22, playing ? FONT_BOLD : FONT_REGULAR, tc, it->title, x0 + COL_W - x - dur_w - 12);
        } else {
            int ty = it->kind == ITEM_MENU && !it->subtitle[0] ? y + (RH - 6) / 2 - 14 : y + 8;  // a bare link: centred
            gfxTextFit(x, ty, 22, playing ? FONT_BOLD : FONT_REGULAR, tc, it->title, x0 + COL_W - x - dur_w - 12);
            char sb[200];
            gfxTextFit(tx, y + 38, 17, FONT_REGULAR, C_DIM, itemSub(it, sb, sizeof sb), COL_W - THUMB_S - 14);
        }
        if (in < 1) gfxAnimEnd(g_anim, in);
        if (y + RH > LIST_TOP && y < LIST_BOTTOM) hit(x0 - 10, y, COL_W + 20, RH - 6, ACT_ITEM, i);
        if (y + RH > LIST_TOP && y < LIST_BOTTOM) hitShape(x0 - 10, y, COL_W + 20, RH - 6, 10);
        if (g_move == MOVE_PL && !moving) gfxRectAlpha(x0 - 10, y, COL_W + 20, RH - 6, C_BG, 130);  // the rest dimmed
    }
    // Covers a screenful below (and half one above) load behind the ones on screen.
    int per = ((LIST_BOTTOM - LIST_TOP) / RH + 1) * LIST_COLS;
    for (int i = first + per; i < first + 2 * per && i < nt; i++) artPrefetch(v->list.items[i].cover, THUMB_S);
    for (int i = first - per / 2; i < first && i < v->list.count; i++)
        if (i >= 0) artPrefetch(v->list.items[i].cover, THUMB_S);
}

// The track now playing, wherever it turns up (tiles too), is drawn in the accent colour (Luke)
static bool itemPlaying(const Item *it)
{
    if (it->kind != ITEM_TRACK) return false;
    PlayerStatus ps;
    playerStatus(&ps);
    return ps.state != PLAYER_STOPPED && ps.track.id[0] && strcmp(ps.track.id, it->id) == 0;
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
        bool sel = i == v->sel && g_focus_list && g_head_sel < 0 && !g_focus_bar;  // (the cursor elsewhere: no row lit, Luke 19 Dec)
        float in = itemAnimT(v, i);
        if (in <= 0) {
            artPrefetch(it->cover, TILE);
            continue;
        }
        // (while it comes in its picture is kept, and it is only drawn again when it changes)
        Art ka;
        float kt = 1;
        bool kept = in < 1 && gfxAnimBeginKeep(x - 8, y - 8, TILE + 16, TILE_H - 4, itemAnimKey(it, TILE, sel, itemPlaying(it), &ka, &kt));
        if (!kept) {
            if (sel) gfxRoundRect(x - 8, y - 8, TILE + 16, TILE_H - 4, 12, g_focus_list ? C_ACCENT_DARK : C_SEL);
            float hf = sel ? holdFrac() : 0;
            if (hf > 0) gfxRoundRect(x, y + TILE_H - 26, (int)(TILE * hf), 4, 2, C_ACCENT);
            drawArt(it->cover, x, y, TILE, false);
            likedBadge(it, x, y, TILE);
            gfxTextFit(x, y + TILE + 8, 20, FONT_BOLD, itemPlaying(it) ? C_ACCENT : C_TEXT, it->title, TILE);
            char sb[200];
            gfxTextFit(x, y + TILE + 36, 16, FONT_REGULAR, C_DIM, itemSub(it, sb, sizeof sb), TILE);
        }
        if (in < 1) gfxAnimEndKeep(g_anim, in, kt >= 1);
        if (kept) itemAnimArt(&ka, kt, x, y, TILE);
        if (y + TILE_H > LIST_TOP && y < LIST_BOTTOM) hit(x - 8, y - 8, TILE + 16, TILE_H - 4, ACT_ITEM, i);
        if (y + TILE_H > LIST_TOP && y < LIST_BOTTOM) hitShape(x - 8, y - 8, TILE + 16, TILE_H - 4, 12);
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

// ---------------------------------------------------------------- home
// Home is rows ("shelves") of tiles, one for each section of TIDAL's feed: the section's
// title, then its items in a row that slides sideways. Up and Down go between rows, Left
// and Right along one. The For you / Explore tabs sit in the header, above the first row.
#define HOME_ROWS_MAX 64
typedef struct { int first, count; } Shelf;  // its items, after the ITEM_HEADER
static float g_home_x[HOME_ROWS_MAX], g_home_x_target[HOME_ROWS_MAX];  // each row's sideways scroll

static int homeShelves(const View *v, Shelf *out, int max)
{
    int n = 0;
    for (int i = 0; i < v->list.count; i++) {
        if (v->list.items[i].kind == ITEM_HEADER) {
            if (n == max) break;
            out[n].first = i + 1;
            out[n].count = 0;
            n++;
        } else if (n) {
            out[n - 1].count++;
        }
    }
    return n;
}

static int homeShelfCount(const View *v)
{
    Shelf sh[HOME_ROWS_MAX];
    return homeShelves(v, sh, HOME_ROWS_MAX);
}

// Which row item index is in, and its place along the row (-1 if none).
static int homeShelfOf(const Shelf *sh, int n, int index, int *pos)
{
    for (int s = 0; s < n; s++)
        if (index >= sh[s].first && index < sh[s].first + sh[s].count) {
            *pos = index - sh[s].first;
            return s;
        }
    *pos = 0;
    return -1;
}

// Keeps the selection off the row titles.
static void homeFixSel(View *v)
{
    if (v->sel < 0) v->sel = 0;
    while (v->sel < v->list.count && v->list.items[v->sel].kind == ITEM_HEADER) v->sel++;
    if (v->sel >= v->list.count) v->sel = v->list.count ? v->list.count - 1 : 0;
}

static void homeReset(void)
{
    memset(g_home_x, 0, sizeof g_home_x);
    memset(g_home_x_target, 0, sizeof g_home_x_target);
}

// Brings the selected tile into view: sideways in its row, and its row up or down.
static void homeShow(View *v)
{
    Shelf sh[HOME_ROWS_MAX];
    int n = homeShelves(v, sh, HOME_ROWS_MAX), pos;
    int s = homeShelfOf(sh, n, v->sel, &pos);
    if (s < 0) return;
    float x = (float)(pos * HOME_STRIDE), *t = &g_home_x_target[s];
    if (x - HOME_STRIDE * 0.5f < *t) *t = x - HOME_STRIDE * 0.5f;
    if (x + HOME_TILE + HOME_STRIDE * 0.5f > *t + LIST_W) *t = x + HOME_TILE + HOME_STRIDE * 0.5f - LIST_W;
    float max = (float)(sh[s].count * HOME_STRIDE - (HOME_STRIDE - HOME_TILE) - LIST_W);
    if (*t > max) *t = max;
    if (*t < 0) *t = 0;
    int top = s * HOME_SHELF_H + homeTop(v), area = LIST_BOTTOM - LIST_TOP;
    if (top + HOME_SHELF_H > v->scroll_target + area) v->scroll_target = (float)(top + HOME_SHELF_H - area);
    if (s == 0 && v->job == JOB_ARTIST) top = 0;  // the first row brings the artist's header back too
    if (top < v->scroll_target) v->scroll_target = (float)top;
    clampScroll(v);
}

// Moves the selection to row s, onto the tile nearest the same place on screen.
static void homeToShelf(View *v, const Shelf *sh, int from, int pos, int s)
{
    float screen_x = pos * HOME_STRIDE - g_home_x[from];
    int p = (int)lroundf((screen_x + g_home_x[s]) / HOME_STRIDE);
    if (p < 0) p = 0;
    if (p >= sh[s].count) p = sh[s].count - 1;
    v->sel = sh[s].first + p;
    homeShow(v);
}

static float homeMaxX(View *v, int s);

static void drawHome(View *v)
{
    homeFixSel(v);
    Shelf sh[HOME_ROWS_MAX];
    int n = homeShelves(v, sh, HOME_ROWS_MAX);
    int y0 = LIST_TOP - (int)v->scroll;
    if (v->job == JOB_ARTIST) drawArtistHero(v, y0);
    y0 += homeTop(v);
    for (int s = 0; s < n; s++) {
        g_home_x[s] += (g_home_x_target[s] - g_home_x[s]) * 0.3f;
        if (fabsf(g_home_x_target[s] - g_home_x[s]) < 0.5f) g_home_x[s] = g_home_x_target[s];
        int y = y0 + s * HOME_SHELF_H;
        if (y + HOME_SHELF_H < LIST_TOP - 10) continue;
        if (y > LIST_BOTTOM) break;
        // Rows come in one after another, each from its left.
        float head = itemAnimT(v, s * 4);
        if (head > 0) {
            if (head < 1) gfxAnimBegin(LIST_X, y + 2, LIST_W, 36);
            gfxTextFit(LIST_X, y + 6, 22, FONT_BOLD, C_TEXT, v->list.items[sh[s].first - 1].title, LIST_W);
            if (head < 1) gfxAnimEnd(ANIM_FADE, head);
        }
        int lead = (int)(g_home_x[s] / HOME_STRIDE);  // the first tile in view
        int ty = y + HOME_TITLE_H;
        bool mixed = false;  // more than one kind of thing in the row: every tile says what it is
        for (int k = 1; k < sh[s].count && !mixed; k++) mixed = v->list.items[sh[s].first + k].kind != v->list.items[sh[s].first].kind;
        for (int k = 0; k < sh[s].count; k++) {
            int i = sh[s].first + k;
            int x = LIST_X + k * HOME_STRIDE - (int)g_home_x[s];
            if (x + HOME_TILE < SIDEBAR_W) continue;
            if (x > SCREEN_W) {
                artPrefetch(v->list.items[i].cover, HOME_TILE);  // the next one in
                break;
            }
            Item *it = &v->list.items[i];
            bool sel = i == v->sel && !g_home_tabs && g_focus_list && !g_focus_bar;
            float in = itemAnimT(v, s * 4 + (k > lead ? k - lead : 0));
            if (in <= 0) {
                artPrefetch(it->cover, HOME_TILE);
                continue;
            }
            // (while it comes in its picture is kept, and it is only drawn again when it changes)
            bool collage = it->kind == ITEM_MENU && strncmp(it->id, "pages/", 6) == 0;
            Art ka;
            float kt = 1;
            uint64_t key = collage || in >= 1 ? 0 : itemAnimKey(it, HOME_TILE, sel, itemPlaying(it), &ka, &kt);
            if (key) key ^= mixed + 2 * (v->job == JOB_ARTIST) + 4 * k;  // (what else its words depend on)
            bool kept = in < 1 && gfxAnimBeginKeep(x - 8, ty - 8, HOME_TILE + 16, HOME_SHELF_H - HOME_TITLE_H - 6, key);
            if (!kept) {
                if (sel) gfxRoundRect(x - 8, ty - 8, HOME_TILE + 16, HOME_SHELF_H - HOME_TITLE_H - 6, 12,
                                      g_focus_list ? C_ACCENT_DARK : C_SEL);
                float hf = sel ? holdFrac() : 0;
                if (hf > 0) gfxRoundRect(x, ty + HOME_TILE + 54, (int)(HOME_TILE * hf), 4, 2, C_ACCENT);
                if (it->kind == ITEM_MENU && strncmp(it->id, "pages/", 6) == 0) {  // a genre or mood: its tracks' covers, 2x2
                    char cv[4][40];
                    int n = collageGet(it->id, cv), hs = HOME_TILE / 2;
                    if (n >= 4) {
                        for (int q = 0; q < 4; q++) drawArt(cv[q], x + (q & 1) * hs, ty + (q >> 1) * hs, hs, false);
                    } else if (n > 0) {
                        drawArt(cv[0], x, ty, HOME_TILE, false);
                    } else gfxRoundRect(x, ty, HOME_TILE, HOME_TILE, 8, C_SEL);
                } else drawArt(it->cover, x, ty, HOME_TILE, false);
                likedBadge(it, x, ty, HOME_TILE);
                const char *kind = it->kind == ITEM_TRACK ? "TRACK" : it->kind == ITEM_ARTIST ? "ARTIST"
                                   : it->kind == ITEM_MIX ? "MIX" : !mixed ? NULL : it->kind == ITEM_ALBUM ? "ALBUM"
                                   : it->kind == ITEM_PLAYLIST ? "PLAYLIST" : NULL;
                if (v->job == JOB_ARTIST && it->kind == ITEM_TRACK) {  // top tracks are numbered
                    char num[220];
                    snprintf(num, sizeof num, "%d. %s", k + 1, it->title);
                    gfxTextFit(x, ty + HOME_TILE + 6, 18, FONT_BOLD, itemPlaying(it) ? C_ACCENT : C_TEXT, num, HOME_TILE);
                } else {
                    gfxTextFit(x, ty + HOME_TILE + 6, 18, FONT_BOLD, itemPlaying(it) ? C_ACCENT : C_TEXT, it->title, HOME_TILE);
                }
                char sb[200];
                const char *sub = it->kind == ITEM_ARTIST ? (mixed ? "" : "Artist") : it->kind == ITEM_TRACK ? it->artist : itemSub(it, sb, sizeof sb);
                if (v->job == JOB_ARTIST) kind = NULL, sub = it->kind == ITEM_TRACK ? it->album : it->subtitle;  // it's their page
                int kx = x;
                if (kind && (it->kind != ITEM_ARTIST || mixed)) kx += gfxText(x, ty + HOME_TILE + 32, 12, FONT_BOLD, C_ACCENT, kind) + 6;
                gfxTextFit(kx, ty + HOME_TILE + 30, 15, FONT_REGULAR, C_DIM, sub, HOME_TILE - (kx - x));
            }
            if (in < 1) gfxAnimEndKeep(g_anim, in, kt >= 1);
            if (kept) itemAnimArt(&ka, kt, x, ty, HOME_TILE);
            if (y + HOME_SHELF_H > LIST_TOP && y < LIST_BOTTOM && x + HOME_TILE > LIST_X - 20)
                hit(x - 8, ty - 8, HOME_TILE + 16, HOME_SHELF_H - HOME_TITLE_H - 6, ACT_ITEM, i);
            if (y + HOME_SHELF_H > LIST_TOP && y < LIST_BOTTOM && x + HOME_TILE > LIST_X - 20)
                hitShape(x - 8, ty - 8, HOME_TILE + 16, HOME_SHELF_H - HOME_TITLE_H - 6, 12);
        }
        // More along the row: its right end fades into the background instead of a hard cut.
        // It eases away over the last stretch of the row, and back as it slides back.
        float left = homeMaxX(v, s) - g_home_x[s], fade = left / 120.f;
        if (fade > 1) fade = 1;
        if (fade > 0.01f) {
            int fw = 96, ex = LIST_X + LIST_W + 12;
            gfxFadeRectX(ex - fw, ty - 8, fw, HOME_SHELF_H - HOME_TITLE_H - 2, C_BG, fade);
        }
        // And the left end, once the row has slid along (none at its start).
        float lfade = g_home_x[s] / 120.f;
        if (lfade > 1) lfade = 1;
        if (lfade > 0.01f) {
            int fw = 96, lx = SIDEBAR_W;  // the sidebar's edge
            for (int i = 0; i < fw; i++) {
                float f = (i + 1) / (float)fw;
                int a = (int)(255 * lfade * f * f * (3 - 2 * f) + 0.5f);
                if (a > 0) gfxRectAlpha(lx + fw - 1 - i, ty - 8, 1, HOME_SHELF_H - HOME_TITLE_H - 2, C_BG, a);
            }
        }
    }
    // The rows just below the screen load behind the ones on it.
    int below = ((int)v->scroll + (LIST_BOTTOM - LIST_TOP)) / HOME_SHELF_H + 1;
    for (int s = below; s < below + 1 && s < n; s++)
        for (int k = 0; k < sh[s].count && k < 6; k++) artPrefetch(v->list.items[sh[s].first + k].cover, HOME_TILE);
}

// The For you / Explore tabs, right of the title; returns their left edge.
static int drawHomeTabs(const View *v, int right)
{
    static const char *names[2] = {"For you", "Explore"};
    int cur = atoi(v->arg), h = 40, y = 30, x = right;
    for (int t = 1; t >= 0; t--) {
        int w = gfxTextWidth(18, FONT_BOLD, names[t]) + 44;
        x -= w;
        bool on = t == cur, focus = g_focus_list && g_home_tabs && g_home_tab_sel == t;
        bgOfRing = C_BG;
        if (focus) focusRing(x, y, w, h, PILL_R);
        gfxRoundRect(x, y, w, h, PILL_R, on ? C_TEXT : C_SEL);
        gfxTextC(x, y, w, h, 18, FONT_BOLD, on ? RGB(14, 15, 19) : C_TEXT, names[t]);
        hit(x, y - 8, w, h + 16, ACT_HOME_TAB, t);
        hitShape(x, y, w, h, PILL_R);
        x -= 12;
    }
    return x;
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
    gfxRoundRect(x, y, w, h, PILL_R, bg);
    gfxTri(x + 28, cy - 11, x + 28, cy + 11, x + 15, cy, C_TEXT);
    drawBadgeH(x + 40, cy - bh / 2, bh, "B", C_TEXT, RGB(14, 15, 19));
    return w;
}

// Find in this list (Luke, 18 Dec; a filter since 19 Dec): a word typed on the header's Find
// button leaves only the rows with it in their title, artist or album, until the filter is taken
// off (A on "Find: word", or B). The view's list IS the matches meanwhile, so playing, sorting and
// the counter work on what is shown; the whole list waits in g_find_full. Anything that adds to or
// removes from the real list goes between findSuspend() and findResume().
static char g_find[64];
static u32 g_find_seq;       // the view (its seq) the word is for
static ItemList g_find_full; // that view's whole list while it shows only the matches
static int g_find_sel;       // (findSuspend to findResume: where the cursor was)
static bool findFiltered(const View *v) { return v && g_find_full.items && g_find_seq == v->seq; }
static bool findable(const View *v)
{
    return v && !shelfView(v) && v->job != JOB_ALBUM && v->job != JOB_SEARCH && v->job != JOB_TEXT &&
           (v->list.count >= 12 || findFiltered(v));
}
static bool findActive(const View *v) { return findable(v) && g_find[0] && g_find_seq == v->seq; }
static bool findIn(const char *hay)
{
    size_t n = strlen(g_find);
    for (; *hay; hay++)
        if (strncasecmp(hay, g_find, n) == 0) return true;
    return false;
}
static bool findHit(const Item *it)
{
    return it->kind != ITEM_HEADER && (findIn(it->title) || findIn(it->artist) || findIn(it->album));
}
static View *findView(void)
{
    for (int i = 0; i < g_view_count; i++)
        if (g_views[i].seq == g_find_seq) return &g_views[i];
    return NULL;
}
// The whole list back in the view (which stays on the row it was on). False if it wasn't filtered.
static bool findRestore(View *v)
{
    if (!findFiltered(v)) return false;
    char id[64] = "";
    int ord = 0;
    if (v->sel >= 0 && v->sel < v->list.count) {
        snprintf(id, sizeof id, "%s", v->list.items[v->sel].id);
        ord = v->list.items[v->sel].order;
    }
    free(v->list.items);
    v->list.items = g_find_full.items;
    v->list.count = g_find_full.count;
    v->list.total = g_find_full.total;
    g_find_full = (ItemList){0};
    v->sel = -1;
    viewSort(v);  // (the sort may have changed meanwhile)
    v->sel = 0;
    for (int i = 0; id[0] && i < v->list.count; i++)
        if (strcmp(v->list.items[i].id, id) == 0 && v->list.items[i].order == ord) {
            v->sel = i;
            break;
        }
    return true;
}
// Only the matches in the view (its list must be the whole one). The number of them: 0 changes nothing.
static int findApply(View *v)
{
    int n = 0, k = 0;
    for (int i = 0; i < v->list.count; i++) n += findHit(&v->list.items[i]);
    if (!n) return 0;
    Item *m = malloc(sizeof(Item) * (size_t)n);
    if (!m) return 0;
    for (int i = 0; i < v->list.count; i++)
        if (findHit(&v->list.items[i])) m[k++] = v->list.items[i];
    g_find_full = v->list;
    v->list.items = m;
    v->list.count = v->list.total = n;
    v->sel = 0;
    v->scroll = v->scroll_target = 0;
    return n;
}
// The filter off: everything shown again.
static void findClear(void)
{
    View *v = findView();
    if (v && findRestore(v)) keepSelectionVisible(v);
    else if (g_find_full.items) itemListFree(&g_find_full);  // its page was closed
    g_find[0] = 0;
}
// Around a change to the real list of a view: the whole list back, and the matches again after.
static View *findSuspend(void)
{
    View *v = findView();
    if (!v || !findFiltered(v)) return NULL;
    g_find_sel = v->sel;
    findRestore(v);
    return v;
}
static void findResume(View *v)
{
    if (!v) return;
    if (!g_find[0] || !findApply(v)) {
        g_find[0] = 0;  // nothing matches any more
        return;
    }
    v->sel = g_find_sel < v->list.count ? g_find_sel : v->list.count - 1;
    if (v->sel < 0) v->sel = 0;
    keepSelectionVisible(v);
}
// The whole list of a page that was closed while filtered.
static void findGc(void)
{
    if (g_find_full.items && !findView()) {
        itemListFree(&g_find_full);
        g_find[0] = 0;
    }
}
static void findSet(const char *text)
{
    View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
    if (!findable(v) || !text || !text[0]) return;
    findClear();
    snprintf(g_find, sizeof g_find, "%s", text);
    g_find_seq = v->seq;
    int all = v->list.count, n = findApply(v);
    char msg[200];
    LOG("ui: find in list (%d rows, %d match)", all, n);
    if (!n) {
        snprintf(msg, sizeof msg, "Nothing here matches \"%s\"", g_find);
        g_find[0] = 0;
    } else {
        snprintf(msg, sizeof msg, "%d match%s for \"%s\"", n, n == 1 ? "" : "es", g_find);
        g_head_sel = -1;
        g_focus_list = true;
    }
    toast(msg);
}
static void findAsk(void)
{
    View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
    if (!findable(v)) return;
    char q[64] = "";
    if (!harnessTakeText(q, sizeof q)) {
        g_swkbd_ok = "Find";
        bool shown = systemKeyboard("Find in this list", q, sizeof q);
        g_swkbd_ok = "Search";
        if (!shown) {  // ours
            kbdOpen();
            g_kbd_mode = 4;
            return;
        }
    }
    findSet(q);
}
// The header's buttons sit after the page's title (Luke, 19 Dec), so their width is asked for
// first: with g_head_dry the header's draw functions only say where they would end.
static bool g_head_dry;
static int g_sort_pill_x = -1, g_filter_pill_x = -1;  // where the menus open under

static int drawFindPill(const View *v, int right, int y)
{
    if (!findable(v)) return right;
    char label[48];
    bool on = findActive(v);
    if (on) snprintf(label, sizeof label, "Find: %.24s", g_find);
    else snprintf(label, sizeof label, "Find");
    int xw = on ? 24 : 0;  // filtering: an X, as pressing it takes the filter off
    int w = gfxTextWidth(18, FONT_BOLD, label) + 40 + 26 + xw, x = right - w;  // (26: the magnifying glass, Luke 19 Dec)
    if (g_head_dry) return x - 16;
    if (g_focus_list && g_head_sel == 7) {
        bgOfRing = C_BG;
        focusRing(x, y, w, 40, PILL_R);
    }
    gfxRoundRect(x, y, w, 40, PILL_R, on ? C_ACCENT_MID : C_SEL);
    gfxCircle(x + 27, y + 18, 8, C_TEXT);  // a magnifying glass: a ring and its handle
    gfxCircle(x + 27, y + 18, 5, on ? C_ACCENT_MID : C_SEL);
    gfxLine(x + 32.5f, y + 23.5f, x + 38.f, y + 29.f, 3.f, C_TEXT);
    gfxTextC(x + 26, y, w - 26 - xw, 40, 18, FONT_BOLD, C_TEXT, label);
    if (on) {
        float cx = x + w - 28.f, cy = y + 20.f;
        gfxLine(cx - 6, cy - 6, cx + 6, cy + 6, 2.5f, C_TEXT);
        gfxLine(cx - 6, cy + 6, cx + 6, cy - 6, 2.5f, C_TEXT);
    }
    hit(x - 6, y - 10, w + 12, 60, ACT_FIND, 0);
    hitShape(x, y, w, 40, PILL_R);
    return x - 16;
}

// The sort button in the header; returns its left edge.
static int drawSortPill(const View *v, int right)
{
    int n = sortCount(v->job);
    if (n < 2) return right;
    SortKey key = sortKeyOf(v->job);
    bool rev = g_sort_rev[v->job];
    const char *name = sortName(v->job, key), *dir = sortDirName(key, rev);
    int w = gfxTextWidth(18, FONT_BOLD, name) + (*dir ? gfxTextWidth(16, FONT_REGULAR, dir) + 10 : 0) + 56;
    int x = right - w, y = 30;
    if (g_head_dry) return x;
    g_sort_pill_x = x;
    if (g_focus_list && g_head_sel == 2 && !g_sort_menu) {
        bgOfRing = C_BG;
        focusRing(x, y, w, 40, PILL_R);
    }
    gfxRoundRect(x, y, w, 40, PILL_R, g_sort_menu ? C_ACCENT_DARK : C_SEL);
    // Up/down arrows: which way the list runs.
    gfxTri(x + 14, y + 17, x + 26, y + 17, x + 20, y + 9, rev ? C_ACCENT : C_DIM);
    gfxTri(x + 14, y + 23, x + 26, y + 23, x + 20, y + 31, rev ? C_DIM : C_ACCENT);
    int tx = x + 38;
    tx += gfxTextV(tx, y, 40, 18, FONT_BOLD, C_TEXT, name) + 10;
    if (*dir) gfxTextV(tx, y, 40, 16, FONT_REGULAR, C_DIM, dir);
    hit(x - 6, y - 10, w + 12, 60, ACT_SORT_MENU, 0);
    hitShape(x, y, w, 40, PILL_R);
    return x;
}

static void drawSortMenu(const View *v, float a)
{
    int n = sortCount(v->job);
    int w = 380, rh = 52, x = LIST_X + LIST_W - w, y = 80, h = n * rh + 70;
    if (g_sort_pill_x >= 0 && g_sort_pill_x < x) x = g_sort_pill_x < LIST_X ? LIST_X : g_sort_pill_x;  // under its button
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_SORT_CLOSE, 0);  // tap outside closes
    // The rest of the screen dims behind it, as behind the Play next / Add to queue popup.
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(140 * a));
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
        hitShape(x + 8, ry, w - 16, rh - 6, 10);
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

static const char *const SEARCH_NAMES[] = {"Artists", "Albums", "Tracks", "Playlists"};

// Search: the Filter pill, left of the sort pill; returns its left edge.
static int drawFilterPill(int right)
{
    char label[32];
    int k = 0, only = 0;
    for (int i = 0; i < 4; i++)
        if (g_sfilter & (1 << i)) k++, only = i;
    if (k == 4) snprintf(label, sizeof label, "Filter: All");
    else if (k == 1) snprintf(label, sizeof label, "Filter: %s", SEARCH_NAMES[only]);
    else snprintf(label, sizeof label, "Filter: %d types", k);
    int w = gfxTextWidth(18, FONT_BOLD, label) + 40, x = right - w, y = 30;
    if (g_head_dry) return x;
    g_filter_pill_x = x;
    if (g_focus_list && g_head_sel == 5 && !g_filter_menu) {
        bgOfRing = C_BG;
        focusRing(x, y, w, 40, PILL_R);
    }
    gfxRoundRect(x, y, w, 40, PILL_R, g_filter_menu ? C_ACCENT_DARK : k < 4 ? C_ACCENT_MID : C_SEL);
    gfxTextC(x, y, w, 40, 18, FONT_BOLD, C_TEXT, label);
    hit(x - 6, y - 10, w + 12, 60, ACT_FILTER_MENU, 0);
    hitShape(x, y, w, 40, PILL_R);
    return x;
}

// The search filter: a tick per kind of result; A (or a tap) ticks and unticks, B closes.
static void drawFilterMenu(float a)
{
    int n = 4, w = 340, rh = 52, x = LIST_X + LIST_W - 380, y = 80, h = n * rh + 60;
    if (g_filter_pill_x >= 0 && g_filter_pill_x < x) x = g_filter_pill_x < LIST_X ? LIST_X : g_filter_pill_x;  // under its button
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_FILTER_CLOSE, 0);  // tap outside closes
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(140 * a));
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 16, C_SEL);
    gfxRoundRect(x, y, w, h, 14, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    gfxText(x + 20, y + 14, 16, FONT_BOLD, C_DIM, "SHOW");
    for (int i = 0; i < n; i++) {
        int ry = y + 46 + i * rh;
        bool on = g_sfilter & (1 << i), sel = i == g_filter_sel;
        if (sel) gfxRoundRect(x + 8, ry, w - 16, rh - 6, 10, C_ACCENT_DARK);
        // A tick box: filled with the accent when that kind is shown.
        int bx = x + 24, by = ry + (rh - 6 - 24) / 2;
        gfxRoundRect(bx, by, 24, 24, 6, on ? C_ACCENT : C_DIM);
        if (!on) gfxRoundRect(bx + 3, by + 3, 18, 18, 4, sel ? C_ACCENT_DARK : C_PANEL);
        else {
            gfxLine(bx + 6, by + 12, bx + 10, by + 17, 3.f, C_ON_ACCENT);
            gfxLine(bx + 10, by + 17, bx + 18, by + 7, 3.f, C_ON_ACCENT);
        }
        gfxTextV(x + 64, ry, rh - 6, 22, on ? FONT_BOLD : FONT_REGULAR, on ? C_TEXT : C_DIM, SEARCH_NAMES[i]);
        hit(x + 8, ry, w - 16, rh - 6, ACT_FILTER_PICK, i);
        hitShape(x + 8, ry, w - 16, rh - 6, 10);
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

// Settings > Visualiser cycle: a tick per style that takes part; A (or a tap) ticks, B closes.
#define VPICK_ROWS ((VIS_STYLES + 1) / 2)
static void drawVisPick(float a)
{
    int cw = 250, rh = 52, w = cw * 2 + 36, h = VPICK_ROWS * rh + 96, x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2 - 20;
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_VPICK_CLOSE, 0);  // tap outside closes
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(140 * a));
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    gfxText(x + 24, y + 18, 22, FONT_BOLD, C_TEXT, "Visualiser cycle");
    gfxText(x + 24, y + 50, 16, FONT_REGULAR, C_DIM, "Ticked visualisers take turns.");
    for (int i = 0; i < VIS_STYLES; i++) {
        int rx = x + 12 + (i / VPICK_ROWS) * (cw + 12), ry = y + 84 + (i % VPICK_ROWS) * rh;
        bool on = !(g_vshuf_skip & (1u << i)), sel = i == g_vpick_sel;
        if (sel) gfxRoundRect(rx, ry, cw, rh - 6, 10, C_ACCENT_DARK);
        int bx = rx + 14, by = ry + (rh - 6 - 24) / 2;
        gfxRoundRect(bx, by, 24, 24, 6, on ? C_ACCENT : C_DIM);
        if (!on) gfxRoundRect(bx + 3, by + 3, 18, 18, 4, sel ? C_ACCENT_DARK : C_PANEL);
        else {
            gfxLine(bx + 6, by + 12, bx + 10, by + 17, 3.f, C_ON_ACCENT);
            gfxLine(bx + 10, by + 17, bx + 18, by + 7, 3.f, C_ON_ACCENT);
        }
        gfxTextV(rx + 52, ry, rh - 6, 21, on ? FONT_BOLD : FONT_REGULAR, on ? C_TEXT : C_DIM, visStyleName(i));
        hit(rx, ry, cw, rh - 6, ACT_VPICK, i);
        hitShape(rx, ry, cw, rh - 6, 10);
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

// Settings > Phone remote > QR code: the web app's address to scan, for the user's phone or a
// party guest's (Luke, 18 Dec). Any button or a tap closes it.
static void drawQrPop(float a)
{
    const char *url = remoteUrl();
    int s = 360, w = 520, h = s + 190, x = (SCREEN_W - w) / 2, y = (SCREEN_H - h) / 2;
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_QR, 1);
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(170 * a));
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    gfxTextC(x, y + 18, w, 30, 24, FONT_BOLD, C_TEXT, remotePartyOn() ? "Scan to add songs" : "Scan to open the web app");
    if (url[0]) drawQr(url, x + (w - s) / 2, y + 64, s);
    gfxTextC(x, y + 64 + s + 14, w, 28, 22, FONT_BOLD, C_ACCENT, url);
    gfxTextC(x, y + 64 + s + 48, w, 24, 17, FONT_REGULAR, C_DIM,
             remotePartyOn() ? "Guests need to be on the same Wi-Fi as this console." : "Your phone needs to be on the same Wi-Fi as this console.");
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

// Closes the filter; none ticked means all again. A changed filter searches again.
static void filterClose(void)
{
    if (!g_filter_menu) return;
    g_filter_menu = false;
    if (!(g_sfilter & SEARCH_ALL)) g_sfilter = SEARCH_ALL;
    View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
    if (g_sfilter == g_filter_was || !v || v->job != JOB_SEARCH) return;
    char title[300], q[256];
    snprintf(title, sizeof title, "%s", v->title);
    snprintf(q, sizeof q, "%s", v->arg);
    LOG("ui: search filter %d", g_sfilter);
    openView(title, JOB_SEARCH, q, true);
    g_focus_list = true;
    g_head_sel = 5;
}

// A ring around something the controller is on.

static const char *settingValue(int row)
{
    static const char *norm[] = {"Off", "Track", "Album"};
    return row == 0 ? (g_eq_on ? "On" : "Off") : norm[g_norm];
}

// Shuffle and repeat live on the now-playing controls, not here.
#define SETTING_ROWS 22
#define SET_ROW_SS 4
#define SET_ROW_GAPLESS 5
#define SET_ROW_XFADE 6
#define SET_ROW_VISLYR 7
#define SET_ROW_VSHUF 8
#define SET_ROW_AUTOQUEUE 9
#define SET_ROW_SLEEP 10
#define SET_ROW_REMOTE 11
#define SET_ROW_BG 12  // Background player (the kaiHEN plugin, plugin/)
#define SET_ROW_BGPLAY 13  // Carry on playing when closed (needs the background player)
#define SET_ROW_UPDATE 14
#define SET_ROW_ACCOUNT 15
#define SET_ROW_CREDITS 16
#define SET_ROW_ANIM 17  // load-in animations
#define SET_ROW_PARTY 18    // Party mode: guests on the phone remote (remote.c)
#define SET_ROW_PARTYPW 19  // its admin password
#define SET_ROW_PLIM_ADD 20   // how many songs each guest may add to the queue, and how often
#define SET_ROW_PLIM_NEXT 21  // the same for Play next

// A row that can't be chosen right now.
static bool settingRowOff(int row)
{
    return (row == SET_ROW_BGPLAY && !g_bg_on) ||
           ((row == SET_ROW_PARTY || row == SET_ROW_PARTYPW || row == SET_ROW_PLIM_ADD || row == SET_ROW_PLIM_NEXT) && !g_remote_on);
}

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
    hitShape(x, y, w, h, h / 2);
}

// A pill button; lit when focused, accent when chosen, dim when disabled.
static void drawPillButton(int x, int y, int w, int h, const char *label, bool focus, bool chosen, bool dim, int act,
                           int arg)
{
    if (focus) focusRing(x, y, w, h, PILL_R);
    uint32_t bgc = chosen ? (dim ? g_theme.chosen_dim_bg : C_ACCENT) : C_SEL;
    uint32_t fg = chosen ? (dim ? g_theme.chosen_dim_fg : C_ON_ACCENT) : dim ? C_DIM : C_TEXT;
    gfxRoundRect(x, y, w, h, PILL_R, bgc);
    gfxTextC(x, y, w, h, 20, FONT_BOLD, fg, label);
    hit(x - 4, y - 10, w + 8, h + 20, act, arg);
    hitShape(x, y, w, h, PILL_R);
}

// Settings > Controls: one row per remappable action, then Reset.
static void drawControls(void)
{
    int bkw = drawBackPill(LIST_X - 4, 30, 40, C_SEL);
    hit(LIST_X - 10, 16, bkw + 12, 64, ACT_CTL_BACK, 0);
    hitShape(LIST_X - 4, 30, bkw, 40, PILL_R);
    gfxTextV(LIST_X - 4 + bkw + 16, 30, 40, 32, FONT_BOLD, C_TEXT, "Controls");
    const int rh = 56;
    for (int i = 0; i <= BIND_COUNT; i++) {
        int y = LIST_TOP + 4 + i * rh + (i == BIND_COUNT ? 10 : 0);
        bool sel = g_focus_list && i == g_ctl_sel;
        gfxRoundRect(LIST_X - 10, y, LIST_W + 20, rh - 8, 12, sel ? C_ACCENT_DARK : C_PANEL);
        hit(LIST_X - 10, y, LIST_W + 20, rh - 8, ACT_CTL_ROW, i);
        hitShape(LIST_X - 10, y, LIST_W + 20, rh - 8, 12);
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

// Settings > Credits: what SW2Tide is built from, with each part's licence (checked against the
// build, 13 Dec: FFmpeg is the devkitPro portlib, configured --enable-gpl). A or B goes back.
static void drawCredits(void)
{
    int bkw = drawBackPill(LIST_X - 4, 30, 40, C_SEL);
    hit(LIST_X - 10, 16, bkw + 12, 64, ACT_CTL_BACK, 0);
    hitShape(LIST_X - 4, 30, bkw, 40, PILL_R);
    gfxTextV(LIST_X - 4 + bkw + 16, 30, 40, 32, FONT_BOLD, C_TEXT, "Credits");
    static const char *intro[] = {
        "SW2Tide. Copyright (c) 2026 Rodpad.",
        "SW2Tide is an independent, unofficial application. It is not affiliated with, sponsored by or endorsed by TIDAL.",
        "TIDAL is a trademark of its respective owner. Music, artwork and lyrics are provided by the TIDAL service.",
        "Distributed under the GNU General Public License, version 2 or later. Source code: github.com/Rodpad/SW2Tide",
    };
    static const char *parts[][2] = {
        {"FFmpeg 7.1. Copyright (c) the FFmpeg developers", "GNU GPL v2 or later"},
        {"dav1d 1.5.0. Copyright (c) 2018-2021 VideoLAN and dav1d authors", "BSD 2-Clause"},
        {"libcurl 7.69.1. Copyright (c) 1998-2020 Daniel Stenberg, et al.", "curl licence"},
        {"Jansson 2.11. Copyright (c) 2009-2016 Petri Lehtinen", "MIT"},
        {"zlib 1.3.1. Copyright (c) 1995-2024 Jean-loup Gailly and Mark Adler", "zlib licence"},
        {"bzip2 1.0.8. Copyright (c) 1996-2019 Julian Seward", "bzip2 licence"},
        {"libnx. Copyright (c) 2017-2018 libnx Authors", "ISC"},
        {"libounce. Copyright (c) 2026 libounce contributors", "ISC"},
        {"mimalloc. Copyright (c) 2018-2025 Microsoft Corporation, Daan Leijen", "MIT"},
        {"stb_image, stb_truetype. Copyright (c) 2017 Sean Barrett", "MIT"},
        {"QR Code generator library. Copyright (c) Project Nayuki", "MIT"},
        {"Outfit. Copyright (c) 2021 The Outfit Project Authors", "SIL Open Font License 1.1"},
        {"Inter. Copyright (c) 2016 The Inter Project Authors", "SIL Open Font License 1.1"},
    };
    int y = LIST_TOP + 2;
    for (size_t i = 0; i < sizeof intro / sizeof intro[0]; i++, y += 27)
        gfxTextFit(LIST_X, y, 17, i == 0 ? FONT_BOLD : FONT_REGULAR, i == 0 ? C_TEXT : C_DIM, intro[i], LIST_W);
    y += 14;
    int n = (int)(sizeof parts / sizeof parts[0]);
    gfxRoundRect(LIST_X - 10, y - 8, LIST_W + 20, n * 27 + 16, 14, C_PANEL);
    for (int i = 0; i < n; i++, y += 27) {
        int lw = gfxTextWidth(16, FONT_BOLD, parts[i][1]);
        gfxTextFit(LIST_X + 4, y, 17, FONT_REGULAR, C_TEXT, parts[i][0], LIST_W - lw - 40);
        gfxText(LIST_X + LIST_W - 4 - lw, y + 1, 16, FONT_BOLD, C_ACCENT, parts[i][1]);
    }
    gfxTextFit(LIST_X, y + 16, 16, FONT_REGULAR, C_DIM, "The full licence texts are available from each project. Built with devkitPro.", LIST_W);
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
static int settingCols(int row)
{
    return row == SET_ROW_SLEEP ? SLEEP_COUNT : row == 0 ? EQ_SLOTS + 1 : row == SET_ROW_XFADE || row == SET_ROW_ACCOUNT || row == SET_ROW_ANIM ? 2
         : row == SET_ROW_VSHUF ? 3 : row == SET_ROW_REMOTE ? (g_remote_on && remoteUrl()[0] ? 2 : 1)
         : row == 2 ? THEME_COUNT
         : (row == 3 || row == SET_ROW_PARTY || row == SET_ROW_PARTYPW || row == SET_ROW_CREDITS || row == SET_ROW_UPDATE || row == SET_ROW_REMOTE || row == SET_ROW_BG || row == SET_ROW_BGPLAY || row == SET_ROW_AUTOQUEUE || row == SET_ROW_GAPLESS ||
            row == SET_ROW_VISLYR) ? 1 : 3;
}

// Settings rows: top (before scrolling) and height.
// The Equaliser and Theme rows are taller: their buttons get a line of their own.
// Settings are in tabs (buttons top right, like Home's For you / Explore): each lists its rows
// in order, -1 ending it. The tab shown is always the one holding g_set_sel; g_set_tabs: the
// cursor is on the tab buttons (g_set_tab_sel).
#define SET_TABS 5
static const char *const SET_TAB_NAMES[SET_TABS] = {"Sound", "Playback", "Appearance", "Controls", "About"};
static const int SET_TAB_ROWS[SET_TABS][8] = {
    {0, 1, SET_ROW_GAPLESS, SET_ROW_XFADE, -1},                       // Equaliser, normalisation
    {SET_ROW_AUTOQUEUE, SET_ROW_SLEEP, SET_ROW_BG, SET_ROW_BGPLAY, -1},
#if ANIM_OPTION
    {2, SET_ROW_ANIM, SET_ROW_SS, SET_ROW_VISLYR, SET_ROW_VSHUF, -1}, // Theme, animations, screensaver, visualisers
#else
    {2, SET_ROW_SS, SET_ROW_VISLYR, SET_ROW_VSHUF, -1},               // Theme, screensaver, visualisers
#endif
    {3, SET_ROW_REMOTE, SET_ROW_PARTY, SET_ROW_PARTYPW, SET_ROW_PLIM_ADD, SET_ROW_PLIM_NEXT, -1},          // Controls, phone remote and its party mode
    {SET_ROW_UPDATE, SET_ROW_ACCOUNT, SET_ROW_CREDITS, -1},
};
static int settingTab(int row)
{
    for (int t = 0; t < SET_TABS; t++)
        for (int k = 0; SET_TAB_ROWS[t][k] >= 0; k++)
            if (SET_TAB_ROWS[t][k] == row) return t;
    return 0;
}
static int settingRowH(int i) { return i == 2 || i == 0 ? 150 : 100; }
// A row's top (before scrolling) in its tab.
static int settingRowY(int i)
{
    int t = settingTab(i), y = LIST_TOP + 6;
    for (int k = 0; SET_TAB_ROWS[t][k] >= 0 && SET_TAB_ROWS[t][k] != i; k++) y += settingRowH(SET_TAB_ROWS[t][k]) + 16;
    return y;
}
static float settingScrollMax(void)
{
    const int *rows = SET_TAB_ROWS[settingTab(g_set_sel)];
    int last = rows[0];
    for (int k = 0; rows[k] >= 0; k++) last = rows[k];
    float m = (float)(settingRowY(last) + settingRowH(last) - (LIST_BOTTOM - 4));
    return m > 0 ? m : 0;
}
// The next row of the tab up (dir -1) or down (1) that can be used; -1 at the end.
static bool settingRowOff(int row);
static int settingStep(int row, int dir)
{
    const int *rows = SET_TAB_ROWS[settingTab(row)];
    int n = 0, at = 0;
    while (rows[n] >= 0) n++;
    for (int k = 0; k < n; k++)
        if (rows[k] == row) at = k;
    for (int k = at + dir; k >= 0 && k < n; k += dir)
        if (!settingRowOff(rows[k])) return rows[k];
    return -1;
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

// A scrolling list's top and bottom edges fade into the background while there is more that way,
// easing in and out over the last 120 px of scroll (none at either end).
// fht / fhb: how tall each fade is (at most 64; less where it would reach a whole row's text).
static void edgeFadesH(int x, int w, int top, int bottom, float scroll, float max, int fht, int fhb)
{
    if (max <= 1) return;
    float tf = scroll / 120.f, bf = (max - scroll) / 120.f;
    if (tf > 1) tf = 1;
    if (bf > 1) bf = 1;
    for (int i = 0; i < fht; i++) {
        float f = (i + 1) / (float)fht, e = f * f * (3 - 2 * f);
        int a = (int)(255 * tf * e + 0.5f);
        if (a > 0) gfxRectAlpha(x, top + fht - 1 - i, w, 1, C_BG, a);
    }
    // straight to the background at the bar, as the web remote; per pixel row and dithered, so no bands (Luke, 18 Dec)
    if (fhb > 0 && bf > 0) gfxFadeRect(x, bottom - fhb, w, fhb, C_BG, 0, 255 * bf);
}
static void edgeFades(int x, int w, int top, int bottom, float scroll, float max)
{
    edgeFadesH(x, w, top, bottom, scroll, max, 40, 40);
}

// Settings > Load-in animation > Test: the styles on the left, and on the right a little page
// that loads over and over in the one the cursor is on. A uses it.
#define ANIM_LOOP_MS 2600
static void previewArt(const Item *it, int x, int y, int size, int style, double ms)
{
    Art a;
    if (it && artThumbSized(it->cover, size, &a)) drawArtIn(&a, x, y, size, style, style == ANIM_OFF ? (ms > 0) : (float)(ms / ANIM_ART_MS));
    else drawArtEmpty(x, y, size);
}
static void drawAnimTest(void)
{
    int bkw = drawBackPill(LIST_X - 4, 30, 40, C_SEL);
    hit(LIST_X - 10, 16, bkw + 12, 64, ACT_CTL_BACK, 0);
    hitShape(LIST_X - 4, 30, bkw, 40, PILL_R);
    gfxTextV(LIST_X - 4 + bkw + 16, 30, 40, 32, FONT_BOLD, C_TEXT, "Load-in animation");
    const int rh = 46, lw = 250;
    for (int i = 0; i < ANIM_COUNT; i++) {
        int y = LIST_TOP + 2 + i * rh;
        bool sel = i == g_anim_sel;
        gfxRoundRect(LIST_X - 10, y, lw, rh - 6, 10, sel ? (g_focus_list ? C_ACCENT_DARK : C_SEL) : C_PANEL);
        gfxTextV(LIST_X + 8, y, rh - 6, 20, sel ? FONT_BOLD : FONT_REGULAR, C_TEXT, ANIM_NAMES[i]);
        if (i == g_anim) gfxTextV(LIST_X + lw - 24 - gfxTextWidth(16, FONT_BOLD, "In use"), y, rh - 6, 16, FONT_BOLD, sel ? C_TEXT : C_ACCENT, "In use");
        hit(LIST_X - 10, y, lw, rh - 6, ACT_ANIM, i);
        hitShape(LIST_X - 10, y, lw, rh - 6, 10);
    }
    // Things to show: what the open pages hold.
    const Item *it[10] = {0};
    int n = 0;
    for (int w = 0; w < g_view_count && n < 10; w++)
        for (int i = 0; i < g_views[w].list.count && n < 10; i++) {
            const Item *c = &g_views[w].list.items[i];
            if (c->kind == ITEM_HEADER || c->kind == ITEM_MENU || !c->cover[0]) continue;
            bool dup = false;
            for (int k = 0; k < n; k++) dup |= !strcmp(it[k]->cover, c->cover);
            if (!dup) it[n++] = c;
        }
    int px = LIST_X + lw + 10, pw = LIST_X + LIST_W + 10 - px, py = LIST_TOP + 2, ph = ANIM_COUNT * rh - 6;
    gfxRoundRect(px, py, pw, ph, 14, C_PANEL);
    double ms = msSince(g_anim_t0);
    if (ms > ANIM_LOOP_MS) g_anim_t0 = armGetSystemTick(), ms = 0;
    const int style = g_anim_sel, tiles = 4, gap = (pw - 40 - tiles * HOME_TILE) / (tiles - 1);
    const int cw = (pw - 40 - 24) / 2;
    for (int k = 0; k < 10; k++) {  // four tiles, then six rows in two columns
        bool tile = k < tiles;
        int r = k - tiles, x = px + 20 + (tile ? k * (HOME_TILE + gap) : (r % 2) * (cw + 24)), y = py + (tile ? 20 : 256 + (r / 2) * 76);
        double at = ms - k * ANIM_STEP_MS;  // items first, each cover a moment later, as on a page
        float in = style == ANIM_OFF ? 1 : (float)(at / ANIM_ITEM_MS);
        if (in <= 0) continue;
        int w = tile ? HOME_TILE : cw, h = tile ? HOME_TILE + 56 : 68;
        if (in < 1) gfxAnimBegin(x - 10, y - 10, w + 20, h + 14);  // room for Pop
        const char *title = it[k] ? it[k]->title : "Title", *sub = it[k] ? it[k]->artist[0] ? it[k]->artist : it[k]->subtitle : "Artist";
        double art = at - ANIM_ITEM_MS - 120 - (k * 7 % 5) * 70;
        if (tile) {
            previewArt(it[k], x, y, HOME_TILE, style, art);
            gfxTextFit(x, y + HOME_TILE + 6, 18, FONT_BOLD, C_TEXT, title, w);
            gfxTextFit(x, y + HOME_TILE + 30, 15, FONT_REGULAR, C_DIM, sub, w);
        } else {
            previewArt(it[k], x, y + 4, THUMB_S, style, art);
            gfxTextFit(x + THUMB_S + 14, y + 8, 20, FONT_REGULAR, C_TEXT, title, w - THUMB_S - 14);
            gfxTextFit(x + THUMB_S + 14, y + 36, 16, FONT_REGULAR, C_DIM, sub, w - THUMB_S - 14);
        }
        if (in < 1) gfxAnimEnd(style, in);
    }
}

static void drawSettings(void)
{
    static const char *names[] = {"Equaliser", "Volume normalisation", "Theme", "Controls", "Screensaver",
                                  "Gapless playback", "Crossfade", "Lyrics on visualisers", "Visualiser cycle", "Autoqueue related tracks",
                                  "Sleep timer", "Phone remote", "Background plugin", "Continue playing when closed", "Updates", "TIDAL account", "Credits",
                                  "Load-in animation", "Party mode", "Party admin password", "Guests: Add to queue", "Guests: Play next"};
    // (a note with \n takes two lines; Luke's wording, 13 Dec)
    static const char *notes[] = {"Boosts or cuts bass, mids and treble. Headphones covers the 3.5mm jack, USB and Bluetooth audio.",
                                  "Plays every track at a similar loudness.",
                                  "Colour of highlights, buttons and visualisers.",
                                  "Remaps shortcut buttons.",
                                  "Set a screensaver to appear after a period of inactivity.",
                                  "No silence or gaps between tracks.",
                                  "Fades tracks into each other, except gapless album tracks.",
                                  "Display synced lyrics over visualisers.",
                                  "Changes visualiser each song or every few minutes, playing each one before any repeats.",
                                  "Automatically adds related tracks for infinite play.",
                                  "Fades the music out, then puts your console to sleep.",  // (running: see below)
                                  "",  // Phone remote: its address, below
                                  "",  // Background player: below
                                  "",  // Carry on playing: below
                                  "",  // Updates: see updNote()
                                  "Log out or switch to another TIDAL user account.",
                                  "Third-party software notices and licences.",
                                  "How artwork and items appear as they load in.",
                                  "Guests using the Phone remote can only find songs and queue them.",
                                  "",
                                  "Limits how many songs each guest can add to the queue.",
                                  "Limits how many songs each guest can play next."};  // its password: below
    if (g_ctl_page && g_anim_page) {
        drawAnimTest();
        return;
    }
    if (g_ctl_page && g_credits) {
        drawCredits();
        return;
    }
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
    int cur_tab = settingTab(g_set_sel);
    for (int i = 0; i < SETTING_ROWS; i++) {
        if (settingTab(i) != cur_tab || (i == SET_ROW_ANIM && !ANIM_OPTION)) continue;
        // The Theme row is taller: its swatches get a line of their own.
        int y = settingRowY(i) - (int)g_set_scroll, h = settingRowH(i);
        if (y + h < LIST_TOP - 10 || y > LIST_BOTTOM) continue;
        bool sel = g_focus_list && !g_set_tabs && i == g_set_sel;
        gfxRoundRect(LIST_X - 10, y, LIST_W + 20, h, 14, sel ? C_ACCENT_DARK : C_PANEL);
        int tw = gfxTextV(LIST_X + 14, y + 10, 40, 24, FONT_BOLD, settingRowOff(i) ? C_DIM : C_TEXT, names[i]);
        if (i == 2)  // the theme the cursor is on (else the one chosen)
            gfxTextV(LIST_X + 14 + tw + 14, y + 10, 40, 20, FONT_REGULAR, C_DIM,
                     themeName(sel && g_set_col >= 0 && g_set_col < THEME_COUNT ? g_set_col : themeGet()));
        if (i == SET_ROW_SS) {
            char sum[64];
            if (g_ss_on) snprintf(sum, sizeof sum, "%s after %d min", ssStyleName(g_ss_style), g_ss_min);
            else snprintf(sum, sizeof sum, "Off");
            gfxTextV(LIST_X + 14 + tw + 14, y + 10, 40, 20, FONT_REGULAR, C_DIM, sum);
        }
        if (i == SET_ROW_UPDATE)  // the version (it was top right, where the tabs are now)
            gfxTextV(LIST_X + 14 + tw + 14, y + 10, 40, 20, FONT_REGULAR, C_DIM, "Version " APP_VERSION);
        if (i == SET_ROW_ACCOUNT) {  // who is signed in, with their picture
            char who[96];
            mutexLock(&g_job_lock);
            snprintf(who, sizeof who, "%s", g_profile_name[0] ? g_profile_name : tidalUserName()[0] ? tidalUserName() : "TIDAL");
            char *at = strchr(who, '@');
            if (at) *at = 0;
            int ax = LIST_X + 14 + tw + 14, ay = y + 15;
            if (g_avatar) gfxImage(ax, ay, 30, 30, g_avatar, AVATAR_PX, AVATAR_PX);
            mutexUnlock(&g_job_lock);
            if (!g_avatar) {  // no picture: the first letter in a circle
                char ini[2] = {who[0] >= 'a' && who[0] <= 'z' ? who[0] - 32 : who[0], 0};
                gfxCircle(ax + 15, ay + 15, 15, C_ACCENT_DARK);
                gfxTextC(ax, ay, 30, 30, 16, FONT_BOLD, C_TEXT, ini);
            }
            gfxTextV(ax + 40, y + 10, 40, 20, FONT_REGULAR, C_DIM, who);
        }
        char upd_note[160], line1[200];
        const char *note2 = NULL;
        if (i == SET_ROW_REMOTE) {
            if (!g_remote_on) snprintf(upd_note, sizeof upd_note, "Control SW2Tide from a phone or computer on the same Wi-Fi.");
            else if (remoteUrl()[0]) snprintf(upd_note, sizeof upd_note, "On a phone on the same Wi-Fi, open %s", remoteUrl());
            else snprintf(upd_note, sizeof upd_note, "Waiting for a network connection...");
        } else if (i == SET_ROW_PARTYPW) {
            snprintf(upd_note, sizeof upd_note, "%s", remotePartyHasPassword() ? "Set. Enter it in the web app to unlock full control."
                                                                                : "Not set. With one, you can unlock full control in the web app.");
        } else if (i == SET_ROW_SLEEP) {
            PlayerStatus sp;
            playerStatus(&sp);
            if (sp.sleep_left > 0)
                snprintf(upd_note, sizeof upd_note, "Fades out and sleeps in %d:%02d.", sp.sleep_left / 60, sp.sleep_left % 60);
            else snprintf(upd_note, sizeof upd_note, "%s", notes[i]);
        } else if (i == SET_ROW_BG) {
            snprintf(upd_note, sizeof upd_note, "Enables additional functionality when the SW2Tide Switch app is closed.");
        } else if (i == SET_ROW_BGPLAY) {
            snprintf(upd_note, sizeof upd_note, "Requires background plugin to function. If music is currently playing, the background plugin continues playback.");
        } else if (i == SET_ROW_UPDATE) {
            char lv[40];
            updFriendly(g_upd_avail, lv, sizeof lv);
            if (g_upd_avail[0]) snprintf(upd_note, sizeof upd_note, "There is an update available: SW2Tide v%s", lv);
            else if (g_upd_known) snprintf(upd_note, sizeof upd_note, "There are no updates available.");
            else snprintf(upd_note, sizeof upd_note, "%s", updStatus().phase == UPD_CHECKING ? "Checking for updates..."
                                                          : "Not checked yet (no internet connection).");
        } else {
            const char *nl = strchr(notes[i], '\n');
            if (nl) {
                snprintf(line1, sizeof line1, "%.*s", (int)(nl - notes[i]), notes[i]);
                note2 = nl + 1;
            }
        }
        if (note2 && !settingRowOff(i)) gfxTextFit(LIST_X + 14, y + 78, 17, FONT_REGULAR, C_DIM, note2, LIST_W - 140);
        gfxTextFit(LIST_X + 14, y + (note2 && !settingRowOff(i) ? 50 : 56), 17,
                   i == SET_ROW_UPDATE && g_upd_avail[0] ? FONT_BOLD : FONT_REGULAR,
                   i == SET_ROW_UPDATE && g_upd_avail[0] ? (sel ? C_TEXT : C_ACCENT) : C_DIM,
                   i == SET_ROW_UPDATE || i == SET_ROW_REMOTE || i == SET_ROW_PARTYPW || i == SET_ROW_BG || i == SET_ROW_BGPLAY || i == SET_ROW_SLEEP ? upd_note : note2 ? line1 : notes[i],
                   i == 2 || i == 0 ? LIST_W - 28 : i == SET_ROW_ACCOUNT ? LIST_W - 360
                   : i == SET_ROW_UPDATE ? LIST_W - 260 : i == SET_ROW_AUTOQUEUE || i == SET_ROW_PARTY || i == SET_ROW_PARTYPW || i == SET_ROW_REMOTE || i == SET_ROW_BG || i == SET_ROW_BGPLAY ? LIST_W - 140 : i == SET_ROW_SLEEP ? LIST_W - 480 : LIST_W - 420);
        if (!settingRowOff(i)) {
            hit(LIST_X - 10, y, LIST_W + 20, h, ACT_SETTING, i);
            hitShape(LIST_X - 10, y, LIST_W + 20, h, 14);
        }
        bgOfRing = sel ? C_ACCENT_DARK : C_PANEL;
        int bh = 48, by = y + (h - bh) / 2, right = LIST_X + LIST_W - 4;
        if (i == 0) {
            // A line of its own under the note: [Handheld: name] [Docked: name] [Headphones: name]  [Edit].
            // A (or a tap) steps that output's equaliser on; the one in use now is lit.
            int ew = 110, ex = right - ew, gap = 12, x0 = LIST_X + 14, py = y + 88;
            int pw = (ex - 24 - x0 - (EQ_SLOTS - 1) * gap) / EQ_SLOTS;
            for (int m = 0; m < EQ_SLOTS; m++) {
                char lab[64], nm[16];
                snprintf(nm, sizeof nm, "%s", eqSlotName(m));
                if (strlen(eqSlotName(m)) > 12) snprintf(nm + 10, sizeof nm - 10, "..");
                snprintf(lab, sizeof lab, "%s: %s", EQ_SLOT_LABEL[m], nm);
                for (int n = (int)strlen(nm) - 2; n > 2 && gfxTextWidth(20, FONT_BOLD, lab) > pw - 24; n--) {
                    snprintf(nm + n, sizeof nm - (size_t)n, "..");  // a long saved name: shorter
                    snprintf(lab, sizeof lab, "%s: %s", EQ_SLOT_LABEL[m], nm);
                }
                drawPillButton(x0 + m * (pw + gap), py, pw, bh, lab, sel && g_set_col == m, g_eqm_cur == m && g_eq_on,
                               false, ACT_EQ_MODE, m);
            }
            drawPillButton(ex, py, ew, bh, "Edit", sel && g_set_col == EQ_SLOTS, false, false, ACT_EQ_OPEN, 0);
        } else if (i == SET_ROW_CREDITS) {
            drawPillButton(right - 120, by, 120, bh, "View", sel && g_set_col == 0, false, false, ACT_CTL_OPEN, 1);
        } else if (i == 3) {
            drawPillButton(right - 120, by, 120, bh, "Edit", sel && g_set_col == 0, false, false, ACT_CTL_OPEN, 0);
        } else if (i == SET_ROW_AUTOQUEUE) {
            drawSwitch(right - 92, by, g_autoqueue, sel, ACT_AUTOQUEUE, 0);
        } else if (i == SET_ROW_VISLYR) {
            drawSwitch(right - 92, by, g_vis_lyrics, sel, ACT_VISLYR, 0);
        } else if (i == SET_ROW_ANIM) {
            // [Style]  [Test]: the style steps on, Test shows them all
            drawPillButton(right - 110, by, 110, bh, "Test", sel && g_set_col == 1, false, false, ACT_CTL_OPEN, 2);
            drawPillButton(right - 110 - 12 - 130, by, 130, bh, ANIM_NAMES[g_anim], sel && g_set_col == 0, false, false, ACT_ANIM, -1);
        } else if (i == SET_ROW_VSHUF) {
            // [Minutes]  [On/Off]
            int sx = right - 92, mw = 110, mx = sx - 24 - mw;
            char mins[16];
            if (g_vshuf_min) snprintf(mins, sizeof mins, "%d min", g_vshuf_min);
            else snprintf(mins, sizeof mins, "Per song");
            drawSwitch(sx, by, g_vshuf_on, sel && g_set_col == 2, ACT_VSHUF, 1);
            drawPillButton(mx, by, mw, bh, mins, sel && g_set_col == 1, false, false, ACT_VSHUF, 0);
            char pick[24];  // which styles take part
            int in = 0;
            for (int k = 0; k < VIS_STYLES; k++) in += !(g_vshuf_skip & (1u << k));
            if (in == VIS_STYLES) snprintf(pick, sizeof pick, "All styles");
            else snprintf(pick, sizeof pick, "%d of %d", in, VIS_STYLES);
            drawPillButton(mx - 12 - 130, by, 130, bh, pick, sel && g_set_col == 0, false, false, ACT_VPICK_OPEN, 0);
        } else if (i == SET_ROW_REMOTE) {
            bool qr = settingCols(i) == 2;
            drawSwitch(right - 92, by, g_remote_on, sel && g_set_col == (qr ? 1 : 0), ACT_REMOTE, 0);
            if (qr) drawPillButton(right - 92 - 24 - 120, by, 120, bh, "QR code", sel && g_set_col == 0, false, false, ACT_QR, 0);
        } else if (i == SET_ROW_PARTY) {
            bool off = settingRowOff(i);  // without the phone remote there is no party: faded, as Sleep timer is
            drawSwitch(right - 92, by, remotePartyOn(), sel && !off, off ? ACT_NONE : ACT_PARTY, 0);
            if (off) gfxRectAlpha(LIST_X - 10, y, LIST_W + 20, h, C_BG, 150);
        } else if (i == SET_ROW_PARTYPW) {
            drawPillButton(right - 120, by, 120, bh, remotePartyHasPassword() ? "Change" : "Set", sel && !settingRowOff(i) && g_set_col == 0, false,
                           settingRowOff(i), settingRowOff(i) ? ACT_NONE : ACT_PARTYPW, 0);
            if (settingRowOff(i)) gfxRectAlpha(LIST_X - 10, y, LIST_W + 20, h, C_BG, 150);
        } else if (i == SET_ROW_PLIM_ADD || i == SET_ROW_PLIM_NEXT) {
            // [Songs] [Minutes]  [On/Off]; A (or a tap) steps the songs and the time on.
            bool off = settingRowOff(i);
            int which = i == SET_ROW_PLIM_NEXT, sx = right - 92, mw = 150, mx = sx - 24 - mw, nw = 120, nx = mx - 10 - nw;
            PartyLimit l = remotePartyLimit(which);
            char songs[16], every[24];
            snprintf(songs, sizeof songs, "%d song%s", l.n, l.n == 1 ? "" : "s");
            if (l.mins % 60) snprintf(every, sizeof every, "per %d min", l.mins);
            else if (l.mins == 60) snprintf(every, sizeof every, "per hour");
            else snprintf(every, sizeof every, "per %d hours", l.mins / 60);
            drawSwitch(sx, by, l.on, sel && !off && g_set_col == 2, off ? ACT_NONE : ACT_PLIMIT, which * 3 + 2);
            drawPillButton(nx, by, nw, bh, songs, sel && !off && g_set_col == 0, false, off || !l.on, off ? ACT_NONE : ACT_PLIMIT, which * 3);
            drawPillButton(mx, by, mw, bh, every, sel && !off && g_set_col == 1, false, off || !l.on, off ? ACT_NONE : ACT_PLIMIT, which * 3 + 1);
            if (off) gfxRectAlpha(LIST_X - 10, y, LIST_W + 20, h, C_BG, 150);
        } else if (i == SET_ROW_BG) {
            drawSwitch(right - 92, by, g_bg_on, sel, ACT_BGPLUGIN, 0);
        } else if (i == SET_ROW_BGPLAY) {
            if (g_bg_on) drawSwitch(right - 92, by, g_bg_play, sel, ACT_BGPLAY, 0);
            else {  // greyed out until the background player is installed
                drawSwitch(right - 92, by, false, false, ACT_NONE, 0);
                gfxRectAlpha(right - 100, by - 4, 108, bh + 8, C_PANEL, 160);
            }
        } else if (i == SET_ROW_GAPLESS) {
            drawSwitch(right - 92, by, g_gapless, sel, ACT_GAPLESS, 0);
        } else if (i == SET_ROW_XFADE) {
            // [Seconds]  [On/Off]
            int sx = right - 92, mw = 110, mx = sx - 24 - mw;
            char secs[16];
            snprintf(secs, sizeof secs, "%d s", g_xfade_s);
            drawSwitch(sx, by, g_xfade_on, sel && g_set_col == 1, ACT_XFADE, 1);
            drawPillButton(mx, by, mw, bh, secs, sel && g_set_col == 0, false, !g_xfade_on, ACT_XFADE, 0);
        } else if (i == SET_ROW_SLEEP) {
            // [Off] [15 min] [30 min] [60 min]
            bool off = settingRowOff(i);
            int pw = 104, gap = 10, x0 = right - SLEEP_COUNT * pw - (SLEEP_COUNT - 1) * gap;
            for (int k = 0; k < SLEEP_COUNT; k++) {
                char lab[16];
                if (SLEEP_MINUTES[k]) snprintf(lab, sizeof lab, "%d min", SLEEP_MINUTES[k]);
                else snprintf(lab, sizeof lab, "Off");
                drawPillButton(x0 + k * (pw + gap), by, pw, bh, lab, sel && !off && g_set_col == k,
                               g_sleep_min == SLEEP_MINUTES[k], off, off ? ACT_NONE : ACT_SLEEP, k);
            }
            // Off while autoqueue is on: the whole row fades back into the page.
            if (off) gfxRectAlpha(LIST_X - 10, y, LIST_W + 20, h, C_BG, 150);
        } else if (i == SET_ROW_UPDATE) {
            // [Check now] or [Update] (checks are always on: start, after sleep, every 30 minutes)
            const char *label = updRowLabel();
            int cw = gfxTextWidth(18, FONT_BOLD, label) + 48;
            if (cw < 170) cw = 170;
            drawPillButton(right - cw, by, cw, bh, label, sel, false, false, ACT_UPDATE, 0);
        } else if (i == SET_ROW_ACCOUNT) {
            // [Switch user]  [Log out]
            const char *label = tidalIsLossless() ? "Switch user" : "Get lossless";
            int w = gfxTextWidth(18, FONT_BOLD, label) + 48, lw = gfxTextWidth(18, FONT_BOLD, "Log out") + 48;
            drawPillButton(right - lw - 12 - w, by, w, bh, label, sel && g_set_col == 0, false, false, ACT_ACCOUNT, 0);
            drawPillButton(right - lw, by, lw, bh, "Log out", sel && g_set_col == 1, false, false, ACT_ACCOUNT, 1);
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
                hitCircle(cx, cy, r + 4);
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
    // A scroll bar on the right while there is more above or below.
    float max = settingScrollMax();
    edgeFades(SIDEBAR_W, LIST_X + LIST_W + 12 - SIDEBAR_W, LIST_TOP - 6, 610, g_set_scroll, max);
    if (max > 1) {
        int top = LIST_TOP, h = LIST_BOTTOM - LIST_TOP - 8, x = LIST_X + LIST_W + 22;
        int th = (int)(h * (float)h / (h + max));
        if (th < 40) th = 40;
        int ty = top + (int)((h - th) * g_set_scroll / max);
        gfxRoundRect(x, top, 6, h, 3, C_SEL);
        gfxRoundRect(x, ty, 6, th, 3, g_focus_list ? C_ACCENT : C_DIM);
    }
    // The title over rows scrolled up under it.
    gfxRect(SIDEBAR_W, 0, SCREEN_W - SIDEBAR_W, LIST_TOP - 6, C_BG);
    hit(SIDEBAR_W, 0, SCREEN_W - SIDEBAR_W, LIST_TOP - 6, ACT_NONE, 0);
    gfxText(LIST_X, 28, 32, FONT_BOLD, C_TEXT, "Settings");
    {  // the category tabs, after the title (as Home's For you / Explore)
        int h = 40, y = 30, x = LIST_X + gfxTextWidth(32, FONT_BOLD, "Settings") + 28;  // after the title (Luke, 19 Dec)
        for (int t = 0; t < SET_TABS; t++) x += gfxTextWidth(18, FONT_BOLD, SET_TAB_NAMES[t]) + 44 + 12;
        x -= 12;
        for (int t = SET_TABS - 1; t >= 0; t--) {
            int w = gfxTextWidth(18, FONT_BOLD, SET_TAB_NAMES[t]) + 44;
            x -= w;
            bool on = t == cur_tab, focus = g_focus_list && g_set_tabs && g_set_tab_sel == t;
            bgOfRing = C_BG;
            if (focus) focusRing(x, y, w, h, PILL_R);
            gfxRoundRect(x, y, w, h, PILL_R, on ? C_TEXT : C_SEL);
            gfxTextC(x, y, w, h, 18, FONT_BOLD, on ? RGB(14, 15, 19) : C_TEXT, SET_TAB_NAMES[t]);
            hit(x, y - 8, w, h + 16, ACT_SET_TAB, t);
            hitShape(x, y, w, h, PILL_R);
            x -= 12;
        }
    }
}

static bool viewHasPlayButtons(const View *v);
// An album's or a playlist's own heart, by its Play buttons (the bar's heart is the playing track's).
// Not on the user's own playlists: those aren't liked, they're theirs.
static bool pageLikeable(const View *v)
{
    if (!v || !v->arg[0] || !viewHasPlayButtons(v) || (v->job != JOB_ALBUM && v->job != JOB_PLAYLIST)) return false;
    if (v->job != JOB_PLAYLIST) return true;
    bool own = false;
    mutexLock(&g_do_lock);
    for (int i = 0; g_mypl_state == 2 && i < g_mypl.count && !own; i++) own = strcmp(g_mypl.items[i].id, v->arg) == 0;
    mutexUnlock(&g_do_lock);
    return !own;
}

static Item pageItem(const View *v)
{
    Item it = {0};
    it.kind = v->job == JOB_ALBUM ? ITEM_ALBUM : ITEM_PLAYLIST;
    it.available = true;
    snprintf(it.id, sizeof it.id, "%s", v->arg);
    snprintf(it.title, sizeof it.title, "%s", v->title);
    snprintf(it.cover, sizeof it.cover, "%s", v->cover);
    return it;
}

#define PAGE_LIKE_W 52
static void drawPageLike(const View *v, int x, int y)
{
    int h = 40, w = PAGE_LIKE_W;
    bool liked = tidalIsFav(v->job == JOB_ALBUM ? ITEM_ALBUM : ITEM_PLAYLIST, v->arg);
    bgOfRing = C_BG;
    if (g_focus_list && !g_focus_bar && g_head_sel == 4) focusRing(x, y, w, h, PILL_R);
    gfxRoundRect(x, y, w, h, PILL_R, C_SEL);
    heartShape(x + w / 2.f, y + h / 2.f - 1.f, 22.f, 2.4f, liked, liked ? C_ACCENT : C_TEXT);
    hit(x, y - 8, w, h + 16, ACT_PAGE_LIKE, 0);
    hitShape(x, y, w, h, PILL_R);
}

static bool viewHasPlayButtons(const View *v)
{
    return v && (v->job == JOB_ALBUM || v->job == JOB_PLAYLIST || v->job == JOB_MIX || v->job == JOB_RADIO) &&
           v->list.count > 0;
}

// Credits (an album) or Artist bio (an artist) at the top of the page.
static bool viewHasInfo(const View *v) { return v && v->job == JOB_ALBUM && v->arg[0]; }

static const char *infoLabel(const View *v) { return v->job != JOB_ALBUM ? "Artist bio" : g_alb_credits ? "Tracks" : "Credits"; }
static int infoButtonW(const View *v) { return gfxTextWidth(18, FONT_BOLD, infoLabel(v)) + 48; }

// An album page's "Artist" button (Luke, 13 Dec): opens the album's main artist, taken from its tracks.
static const Item *albumArtistItem(const View *v)
{
    if (!v || v->job != JOB_ALBUM) return NULL;
    int nt = albumTracks(v);
    for (int i = 0; i < nt; i++)
        if (v->list.items[i].artist_id[0]) return &v->list.items[i];
    return NULL;
}
static int artistButtonW(void) { return gfxTextWidth(18, FONT_BOLD, "Artist") + 48; }
static void drawArtistButton(int x, int y)
{
    int h = 40, w = artistButtonW();
    bgOfRing = C_BG;
    if (g_focus_list && !g_focus_bar && g_head_sel == 6) focusRing(x, y, w, h, PILL_R);
    gfxRoundRect(x, y, w, h, PILL_R, C_SEL);
    gfxTextC(x, y, w, h, 18, FONT_BOLD, C_TEXT, "Artist");
    hit(x, y - 8, w, h + 16, ACT_ALB_ARTIST, 0);
    hitShape(x, y, w, h, PILL_R);
}

static int drawInfoButton(const View *v, int right, int y)
{
    const char *label = infoLabel(v);
    int h = 40, w = gfxTextWidth(18, FONT_BOLD, label) + 48, x = right - w;
    bgOfRing = C_BG;
    if (g_focus_list && !g_focus_bar && g_head_sel == 3) focusRing(x, y, w, h, PILL_R);
    gfxRoundRect(x, y, w, h, PILL_R, C_SEL);
    gfxTextC(x, y, w, h, 18, FONT_BOLD, C_TEXT, label);
    hit(x, y - 8, w, h + 16, ACT_INFO, 0);
    return x;
}

// Play and Shuffle Play at the top of an album or playlist; returns the left edge.
static int playButtonsW(void)
{
    return gfxTextWidth(18, FONT_BOLD, "Shuffle Play") + 62 + 10 + gfxTextWidth(18, FONT_BOLD, "Play") + 62;
}

static int drawPlayButtons(int right, int y)
{
    int h = 40;
    int sw = gfxTextWidth(18, FONT_BOLD, "Shuffle Play") + 62, pw = gfxTextWidth(18, FONT_BOLD, "Play") + 62;
    int sx = right - sw, px = sx - 10 - pw;
    if (g_head_dry) return px;
    bool focus = g_focus_list && g_head_sel >= 0 && g_head_sel < 2;
    bgOfRing = C_BG;
    if (focus) focusRing(g_head_sel == 0 ? px : sx, y, g_head_sel == 0 ? pw : sw, h, PILL_R);
    gfxRoundRect(px, y, pw, h, PILL_R, C_ACCENT);
    drawPlayIcon(px + 26, y + h / 2, 16, C_ON_ACCENT);
    gfxTextV(px + 44, y, h, 18, FONT_BOLD, C_ON_ACCENT, "Play");
    hit(px, y - 8, pw, h + 16, ACT_PLAY_ALL, 0);
    hitShape(px, y, pw, h, PILL_R);
    gfxRoundRect(sx, y, sw, h, PILL_R, C_SEL);
    drawShuffleIcon(sx + 26, y + h / 2, 20, C_TEXT);
    gfxTextV(sx + 46, y, h, 18, FONT_BOLD, C_TEXT, "Shuffle Play");
    hit(sx, y - 8, sw, h + 16, ACT_SHUFFLE_ALL, 0);
    hitShape(sx, y, sw, h, PILL_R);
    return px;
}

// Pages with the big top of an album page: artwork, title and buttons under the bar. Playlists,
// mixes and radios too (Luke, 19 Dec: a playlist page should look like an album page).
static bool heroView(const View *v)
{
    return v && (v->job == JOB_ALBUM || v->job == JOB_PLAYLIST || v->job == JOB_MIX || v->job == JOB_RADIO);
}

// An album page's header: big artwork, then the title, what it is, and Play / Shuffle Play / Credits.
static void drawAlbumHero(View *v)
{
    int s = 180, x = LIST_X, y = LIST_TOP0 + 2;
    // (a playlist without its own artwork: its first track's)
    drawArt(v->cover[0] ? v->cover : v->job == JOB_PLAYLIST && v->list.count ? v->list.items[0].cover : "", x, y, s, true);
    int tx = x + s + 28, w = LIST_X + LIST_W - tx;
    gfxTextFit(tx, y + 14, 36, FONT_BOLD, C_TEXT, v->title, w);
    char info[400];
    int secs = 0;
    int nt = albumTracks(v);
    for (int i = 0; i < nt; i++) secs += v->list.items[i].duration;
    if (nt && v->job == JOB_ALBUM)
        snprintf(info, sizeof info, "%s%s%d tracks  ·  %d min", v->sub, v->sub[0] ? "  ·  " : "", nt,
                 (secs + 30) / 60);
    else snprintf(info, sizeof info, "%s", v->sub);  // (a playlist's says how many and how long already)
    gfxTextFit(tx, y + 66, 20, FONT_REGULAR, C_DIM, info, w);
    if (viewHasPlayButtons(v)) {
        int by = y + s - 44, pr = tx + playButtonsW();
        drawPlayButtons(pr, by);
        if (v->job != JOB_ALBUM) {  // then the heart and Find
            if (pageLikeable(v)) drawPageLike(v, pr + 12, by), pr += 12 + PAGE_LIKE_W;
            g_head_dry = true;
            int fw = 4000 - 16 - drawFindPill(v, 4000, by);
            g_head_dry = false;
            if (fw > 0) drawFindPill(v, pr + 12 + fw, by);
            return;
        }
        if (albumArtistItem(v)) {
            drawArtistButton(pr + 12, by);
            pr += 12 + artistButtonW();
        }
        drawInfoButton(v, pr + 12 + infoButtonW(v), by);
        if (pageLikeable(v)) drawPageLike(v, pr + 12 + infoButtonW(v) + 12, by);
    }
}

static void drawBrowse(void)
{
    View *v = g_view_count && !g_settings_page ? &g_views[g_view_count - 1] : NULL;
    PlayerStatus ps;
    playerStatus(&ps);
    findGc();
    g_list_top = heroView(v) ? LIST_TOP0 + ALBUM_HERO : LIST_TOP0;
    g_list_cols = v ? listColsOf(v) : 2;

    // Content first; the header, sidebar and bottom bar are drawn over its edges.
    if (v && v->job == JOB_TEXT) drawTextBody(v);
    if (v && v->list.count) {
        hit(LIST_X - 12, LIST_TOP, LIST_W + 40, LIST_BOTTOM - LIST_TOP, ACT_LIST_AREA, 0);
        v->scroll += (v->scroll_target - v->scroll) * (0.35f + 0.45f * g_fast);  // (keeps up with a fast hold)
        if (fabsf(v->scroll_target - v->scroll) < 0.5f) v->scroll = v->scroll_target;
        if (shelfView(v)) drawHome(v);
        else if (v->grid) drawGrid(v);
        else drawList(v, &ps);
        // A clear strip down the right for the scroll bar: Home's rows slide in under it.
        gfxRect(LIST_X + LIST_W + 12, LIST_TOP - 6, SCREEN_W - (LIST_X + LIST_W + 12), LIST_BOTTOM - LIST_TOP + 6, C_BG);
        // More above or below: the list fades into the background at that edge, easing in and out
        // with the scroll (as the rows do sideways). Only lists taller than the screen scroll.
        if (!(v->job == JOB_ALBUM && g_alb_credits)) {
            // The fades stop short of any row that is wholly on screen, its text included: they only
            // cover rows already cut by the edge.
            int ft = 40, fb = 40, oy = LIST_TOP - (int)v->scroll;
            int boxes[64][2], nb = 0;
            if (shelfView(v) || v->job == JOB_ALBUM) {
                int nt = v->job == JOB_ALBUM ? albumTracks(v) : 0, rh = viewRowH(v), cols = viewCols(v);
                for (int r = 0; r < (nt + cols - 1) / cols && nb < 64; r++) boxes[nb][0] = oy + r * rh, boxes[nb][1] = oy + r * rh + rh - 6, nb++;
                int top = oy + homeTop(v);
                for (int sI = 0; sI < homeShelfCount(v) && nb < 64; sI++)
                    boxes[nb][0] = top + sI * HOME_SHELF_H + 6, boxes[nb][1] = top + sI * HOME_SHELF_H + HOME_TITLE_H + HOME_TILE + 52, nb++;
            } else {
                int rh = viewRowH(v), rows = (v->list.count + viewCols(v) - 1) / viewCols(v);
                int first = (int)v->scroll / rh;
                for (int r = first; r < rows && nb < 64; r++) boxes[nb][0] = oy + r * rh, boxes[nb][1] = oy + r * rh + rh - 8, nb++;
            }
            for (int b = 0; b < nb; b++) {
                if (boxes[b][0] < LIST_TOP - 6 || boxes[b][1] > LIST_BOTTOM) continue;  // cut by an edge
                if (boxes[b][1] + 2 > 610 - fb) fb = 610 - boxes[b][1] - 2;
                if (boxes[b][0] - 2 < LIST_TOP - 6 + ft) ft = boxes[b][0] - 2 - (LIST_TOP - 6);
            }
            if (fb < 0) fb = 0;
            if (ft < 0) ft = 0;
            edgeFadesH(SIDEBAR_W, LIST_X + LIST_W + 12 - SIDEBAR_W, LIST_TOP - 6, 610, v->scroll,
                       (float)(contentHeight(v) - (LIST_BOTTOM - LIST_TOP)), ft, fb);
        }
    }
    gfxRect(SIDEBAR_W, 0, SCREEN_W - SIDEBAR_W, LIST_TOP - 6, C_BG);

    // Sidebar
    {  // once: the furthest-right element (the logo's title, its tagline or a menu item in bold),
       // then as much space after it as the logo icon has before it
        static bool measured;
        if (!measured) {
            measured = true;
            int r = 78 + gfxTextWidth(34, FONT_BOLD, "SW2TIDE") + 2;  // (its shadow sits 2 to the right)
            int t = 80 + gfxTextWidth(13, FONT_REGULAR, "An unofficial Tidal client");
            if (t > r) r = t;
            for (int i = 0; i < MENU_COUNT; i++) {
                int m = 32 + gfxTextWidth(22, FONT_BOLD, g_menu_names[i]);
                if (m > r) r = m;
            }
            g_side_w = r + SIDE_ICON_X;
            LOG("ui: sidebar %d wide", g_side_w);
        }
    }
    gfxRect(0, 0, SIDEBAR_W, 610, C_PANEL);
    drawLogoWaves(SIDE_ICON_X, 29, 42, C_ACCENT);  // centred on the page header's buttons (y 30-70)
    gfxText(80, 27, 34, FONT_BOLD, RGB(0, 0, 0), "SW2TIDE");  // drop shadow
    gfxText(78, 25, 34, FONT_BOLD, C_ACCENT, "SW2TIDE");  // capitals' tops level with the icon's top
    gfxTextFitF(80, 56.67f, 13, FONT_REGULAR, C_DIM, "An unofficial Tidal client", 190);  // bottom on the icon's  // bottom level with the icon's
    for (int i = 0; i < MENU_COUNT; i++) {
        int y = 97 + i * 52;  // (the profile is on Settings, by the version)
        bool sel = i == g_menu;
        if (sel) gfxRoundRect(14, y, SIDEBAR_W - 28, 46, 10, g_focus_list ? C_SEL : C_ACCENT_MID);
        gfxTextV(32, y, 46, 22, sel ? FONT_BOLD : FONT_REGULAR, C_TEXT, g_menu_names[i]);
        hit(14, y, SIDEBAR_W - 28, 46, ACT_MENU, i);
        hitShape(14, y, SIDEBAR_W - 28, 46, 10);
    }

    // Header
    if (g_settings_page) {
        drawSettings();
        return;
    }
    int tx = LIST_X;
    if (g_view_count > 1) {
        int bw = drawBackPill(LIST_X - 4, 30, 40, C_SEL);
        hit(LIST_X - 10, 16, bw + 12, 64, ACT_BACK, 0);
        hitShape(LIST_X - 4, 30, bw, 40, PILL_R);
        tx = LIST_X - 4 + bw + 16;
    }
    if (!v) {
        gfxText(LIST_X, 30, 32, FONT_BOLD, C_TEXT, "Welcome");
        return;
    }
    int right = LIST_X + LIST_W - 10;  // as far from the scroll bar as the title is from the sidebar
    if (v->job == JOB_HOME) {
        // For you / Explore follow the title, as the buttons of every page do (Luke, 19 Dec).
        int tabs = gfxTextWidth(18, FONT_BOLD, "For you") + 44 + 12 + gfxTextWidth(18, FONT_BOLD, "Explore") + 44;
        int at = tx + gfxTextWidth(32, FONT_BOLD, v->title) + 28 + tabs;
        drawHomeTabs(v, at < right ? at : right);
    } else if (v->list.count) {
        char count[48];
        if (v->more) snprintf(count, sizeof count, "%d of %d...", v->list.count, v->list.total);
        else if (v->job == JOB_ALBUM && v->sel >= albumTracks(v)) count[0] = 0;
        else snprintf(count, sizeof count, "%d / %d", v->sel + 1, albumTracks(v));
        int cw = gfxTextWidth(18, FONT_REGULAR, count);
        // Room for the widest it gets ("1760 / 1760"), so the buttons beside it stay where they
        // are as the first number grows (Luke, 19 Dec).
        int room = cw;
        if (!v->more) {
            char wide[48];
            snprintf(wide, sizeof wide, "%d / %d", albumTracks(v), albumTracks(v));
            for (char *p = wide; *p; p++)
                if (*p >= '0' && *p <= '9') *p = '0';
            int ww = gfxTextWidth(18, FONT_REGULAR, wide);
            if (ww > room) room = ww;
        }
        gfxText(right - cw, 40, 18, FONT_REGULAR, v->more ? C_ACCENT : C_DIM, count);
        right -= room + 20;
    }
    bool album = heroView(v), artist = v->job == JOB_ARTIST;  // (album: any page with the big top)
    const char *kind = v->job == JOB_ALBUM ? "Album" : v->job == JOB_PLAYLIST ? "Playlist" : v->job == JOB_MIX ? "Mix" : "Radio";
    // The sort button keeps the right corner, by the counter (Luke, 19 Dec).
    if (v->job != JOB_HOME && v->list.count) right = drawSortPill(v, right) - 16;
    // Artwork by the title, where the page has no big top.
    const char *hc = v->cover;
    if ((v->job == JOB_ARTIST_TOP || v->job == JOB_TEXT) && hc[0]) {
        drawArt(hc, tx, 22, 52, false);
        tx += 52 + 14;
    }
    // The buttons follow the title, the counter keeps the right edge: nothing moves as the counter
    // changes (Luke, 19 Dec). A long title is cut short to leave them room. Asked for twice: first
    // how wide they are, then drawn where they go.
    if (v->job != JOB_HOME) {
        int tw;
        if (album || (artist && v->scroll < ARTIST_HERO - 70)) tw = gfxTextWidth(22, FONT_BOLD, album ? kind : "Artist");
        else if (!artist && v->sub[0]) {
            int a = gfxTextWidth(28, FONT_BOLD, v->title), b = gfxTextWidth(17, FONT_REGULAR, v->sub);
            tw = a > b ? a : b;
        } else tw = gfxTextWidth(32, FONT_BOLD, v->title);
        int edge = right;
        for (int pass = 0; pass < 2; pass++) {
            g_head_dry = pass == 0;
            int r = edge;
            if (v->list.count) {
                if (!album) r = drawFindPill(v, r, 30);  // (a page with the big top: by its Play buttons)
                if (v->job == JOB_SEARCH) r = drawFilterPill(r) - 16;
            } else if (v->job == JOB_SEARCH && !v->loading) {
                r = drawFilterPill(r) - 16;  // nothing found: the filter may be why
            }
            if (!album && viewHasPlayButtons(v)) {
                r = drawPlayButtons(r, 30) - 12;
                if (pageLikeable(v)) {
                    if (!g_head_dry) drawPageLike(v, r - PAGE_LIKE_W, 30);
                    r -= PAGE_LIKE_W + 16;
                } else r -= 4;
            }
            if (pass == 0) {
                int used = edge - r, room = edge - used - tx - 14;  // what the buttons take, what is left for the title
                if (tw > room) tw = room > 0 ? room : 0;
                if (!used) break;  // no buttons
                int at = tx + tw + 28 + used;  // their right edge, after the title
                if (at < edge) edge = at;
            } else right = tx + tw + 12;  // the title ends before them
        }
        g_head_dry = false;
    }
    if (album) drawAlbumHero(v);  // its title and buttons are big, under the header
    if (album || (artist && v->scroll < ARTIST_HERO - 70)) {
        // The page's own header says what it is; the bar just names the kind of page.
        gfxTextV(tx, 30, 40, 22, FONT_BOLD, C_DIM, album ? kind : "Artist");
    } else if (artist) {  // scrolled down: the name stays in view
        gfxTextFitV(tx, 30, 40, 32, FONT_BOLD, C_TEXT, v->title, right - tx);
    } else if (v->sub[0]) {
        gfxTextFit(tx, 18, 28, FONT_BOLD, C_TEXT, v->title, right - tx);
        gfxTextFit(tx, 54, 17, FONT_REGULAR, C_DIM, v->sub, right - tx);
    } else {
        gfxTextFitV(tx, 30, 40, 32, FONT_BOLD, C_TEXT, v->title, right - tx);
    }
    if (v->job == JOB_TEXT) {
        // drawTextBody did it all
    } else if (v->loading && !v->list.count) {
        // blank while it loads: no "Loading..." anywhere (Luke 18 Dec)
    } else if (v->list.count == 0) {
        gfxTextFit(LIST_X, LIST_TOP + 10, 22, FONT_REGULAR, v->list.error[0] ? C_ERR : C_DIM,
                   v->list.error[0] ? v->list.error : "Nothing here.", LIST_W);
    } else if (!(v->job == JOB_ALBUM && g_alb_credits)) {
        int area = LIST_BOTTOM - LIST_TOP, total = contentHeight(v);
        if (total > area) {
            int bar = area * area / total;
            if (bar < 30) bar = 30;
            int y = LIST_TOP + (int)((area - bar) * v->scroll / (total - area));
            gfxRect(LIST_X + LIST_W + 20, y, 4, bar, C_SEL);
        }
    }
    if (v && v->job == JOB_ARTIST && g_bio_pop) drawBioPopup(v);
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
    if (knob && ps->duration > 0) gfxCircle(x + fw, y + h / 2, h + 2, C_TEXT);
    hit(x - 10, y - 22, w + 20, h + 44, ACT_SEEK, 0);
    hitShape(x - 6, y - 6, w + 12, h + 12, (h + 12) / 2);
}

// Shuffle, previous, play/pause, next and repeat centred on (cx, cy); gap between centres,
// play's radius pr, icon size is. sel: which BAR_ item has the controller ring (-1 none).
// Draws the controls from first to last-1 (BAR_PREV..BAR_REPEAT), item i centred at xs[i - BAR_PREV].
static void drawTransport(const int *xs, int first, int last, int cy, int pr, int is, const PlayerStatus *ps, int sel,
                          uint32_t bg, bool hints)
{
    for (int item = first; item < last; item++) {
        int x = xs[item - BAR_PREV];
        int r = item == BAR_PLAY ? pr : is * 9 / 10;
        if (item == sel) {  // white ring, a gap, then a lit disc behind the small icons
            gfxAABegin(x - r - 8, cy - r - 8, 2 * r + 16, 2 * r + 16);
            gfxCircle(x, cy, r + 7, C_TEXT);
            gfxAAErase(true);
            gfxCircle(x, cy, r + 4, bg);
            gfxAAEnd(C_TEXT);
            if (item != BAR_PLAY) gfxCircle(x, cy, r, C_SEL);
        }
        int hr = item == BAR_PLAY ? pr + 4 : is;
        switch (item) {
        case BAR_SHUFFLE:
            drawShuffleIcon(x, cy, is * 9 / 10, ps->shuffle ? C_ACCENT : C_DIM);
            if (ps->shuffle) gfxCircle(x, cy + is * 7 / 10, 2, C_ACCENT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_SHUFFLE, 0);
            hitCircle(x, cy, r + 4);
            break;
        case BAR_PREV:
            drawSkipIcon(x, cy, is, false, C_TEXT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_PREV, 0);
            hitCircle(x, cy, r + 4);
            break;
        case BAR_PLAY:
            gfxCircle(x, cy, pr, C_ACCENT);
            if (ps->state == PLAYER_PLAYING || ps->state == PLAYER_LOADING) drawPauseIcon(x, cy, pr * 4 / 5, C_ON_ACCENT);
            else drawPlayIcon(x, cy, pr * 4 / 5, C_ON_ACCENT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_PLAYPAUSE, 0);
            hitCircle(x, cy, r + 4);
            break;
        case BAR_NEXT:
            drawSkipIcon(x, cy, is, true, C_TEXT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_NEXT, 0);
            hitCircle(x, cy, r + 4);
            break;
        case BAR_REPEAT:
            drawRepeatIcon(x, cy, is, ps->repeat, ps->repeat ? C_ACCENT : C_DIM, item == sel ? C_SEL : bg);
            if (ps->repeat) gfxCircle(x, cy + is * 7 / 10, 2, C_ACCENT);
            hit(x - hr, cy - hr, 2 * hr, 2 * hr, ACT_REPEAT, 0);
            hitCircle(x, cy, r + 4);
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
    // The mask of each heart drawn is kept (they cost about 1 ms each to work out at 4K, and a list
    // of liked tracks has one a row); it holds for the same size at the same place within a pixel.
    static struct { float w, thick, fx, fy, s; bool fill; GfxMask m; } keep[12];
    static int keep_next;
    float sc = gfxScale(), rx = x * sc, ry = cy * sc;
    int ax = (int)floorf(rx), ay = (int)floorf(ry);
    for (int i = 0; i < 12; i++)
        if (keep[i].m.cov && keep[i].w == w && keep[i].thick == thick && keep[i].fill == fill && keep[i].s == sc &&
            keep[i].fx == rx - ax && keep[i].fy == ry - ay) {
            gfxMaskDraw(&keep[i].m, ax, ay, c);
            return;
        }
    gfxAABegin((int)(x - w), (int)(cy - w), (int)(2 * w) + 2, (int)(2 * w) + 2);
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
    int k = keep_next;
    if (gfxAAEndKeep(c, &keep[k].m, ax, ay)) {
        keep[k].w = w, keep[k].thick = thick, keep[k].fx = rx - ax, keep[k].fy = ry - ay, keep[k].s = sc, keep[k].fill = fill;
        keep_next = (k + 1) % 12;
    }
}

// On a liked item's cover: a small white heart, bottom right, with a soft shadow round it
// (drawn once into a sprite, like the visualiser lyrics).
static void likedBadge(const Item *it, int x, int y, int size)
{
    (void)size;
    if (!itemLiked(it)) return;
    static GfxTextSprite sp;
    const float w = 15.f, bh = 13.f;
    if (!sp.a || sp.s != gfxScale()) {
        float px[HEART_PTS], py[HEART_PTS];
        heartPath(w / 2, bh / 2, w / 458.f, px, py);
        gfxPolySpriteMake(&sp, px, py, HEART_PTS, w, bh);
    }
    gfxTextSpriteDraw(&sp, x + size - (int)w - 9, y + size - (int)bh - 9, RGB(255, 255, 255), 255, 255);
}

// The like button: an outline heart, or a filled one in the accent colour when the track is liked.
static void drawLikeButton(int x, int cy, int is, bool liked, bool sel, uint32_t bg)
{
    int r = is * 9 / 10;
    if (sel) {  // the same ring as the transport buttons
        gfxAABegin(x - r - 8, cy - r - 8, 2 * r + 16, 2 * r + 16);
        gfxCircle(x, cy, r + 7, C_TEXT);
        gfxAAErase(true);
        gfxCircle(x, cy, r + 4, bg);
        gfxAAEnd(C_TEXT);
        gfxCircle(x, cy, r, C_SEL);
    }
    // The size of the shuffle and repeat icons; nudged up a little, as the point makes it look low.
    float s = is * 1.08f, t = s * 0.1f < 2.4f ? 2.4f : s * 0.1f;
    heartShape(x, cy - s * 0.05f, s, t, liked, liked ? C_ACCENT : C_DIM);
    hit(x - is, cy - is, 2 * is, 2 * is, ACT_LIKE, 0);
    hitCircle(x, cy, r + 4);
}

// The Queue button: a list with a play mark, and how many are queued.
static void drawQueueButton(int x, int y, int w, int h, const PlayerStatus *ps, bool focus)
{
    if (focus) focusRing(x, y, w, h, 10);
    gfxRoundRect(x, y, w, h, 10, C_SEL);
    int lx = x + w / 2 - 15, ly = y + h / 2 - 11;
    gfxAABegin(lx - 2, ly - 2, 34, 28);
    gfxRect(lx, ly, 20, 4, C_TEXT);
    gfxRect(lx, ly + 9, 20, 4, C_TEXT);
    gfxRect(lx, ly + 18, 12, 4, C_TEXT);
    gfxAAEnd(C_TEXT);
    gfxAABegin(lx - 2, ly - 2, 34, 28);
    gfxTri(lx + 18, ly + 12, lx + 18, ly + 24, lx + 28, ly + 18, C_ACCENT);
    gfxAAEnd(C_ACCENT);
    if (ps->queue_count > 0) {
        char n[8];
        snprintf(n, sizeof n, "%d", ps->queue_count > 99 ? 99 : ps->queue_count);
        int bw = gfxTextWidth(13, FONT_BOLD, n) + 10;
        if (bw < 20) bw = 20;
        gfxRoundRect(x + w - bw + 6, y - 6, bw, 20, 10, C_ACCENT);
        gfxTextC(x + w - bw + 6, y - 6, bw, 20, 13, FONT_BOLD, C_ON_ACCENT, n);
    }
    hit(x - 4, y - 10, w + 8, h + 20, ACT_QUEUE_OPEN, 0);
    hitShape(x, y, w, h, 10);
}

// The visualiser button: a little screen (white) showing a wave (theme colour), like the queue button.
static void drawVisButton(int x, int y, int w, int h, int r, bool focus, int act)
{
    if (focus) focusRing(x, y, w, h, r);
    gfxRoundRect(x, y, w, h, r, C_SEL);
    float k = h / 44.f;
    int sw = (int)(34 * k), sh = (int)(24 * k), sx = x + (w - sw) / 2, sy = y + (h - sh) / 2 - (int)(2 * k);
    int t = (int)(3 * k) < 2 ? 2 : (int)(3 * k);
    gfxAABegin(x, y, w, h);
    gfxRoundRect(sx, sy, sw, sh, (int)(5 * k), C_TEXT);
    gfxAAErase(true);
    gfxRoundRect(sx + t, sy + t, sw - 2 * t, sh - 2 * t, (int)(3 * k), C_SEL);
    gfxAAErase(false);
    gfxRect(x + w / 2 - (int)(6 * k), sy + sh + (int)(2 * k), (int)(12 * k), t, C_TEXT);  // its stand
    gfxAAEnd(C_TEXT);
    gfxAABegin(x, y, w, h);
    float px = 0, py = 0, cy = sy + sh / 2.f, amp = sh * 0.24f;
    for (int i = 0; i <= 16; i++) {
        float u = i / 16.f, nx = sx + t + 2 * k + u * (sw - 2 * t - 4 * k);
        float ny = cy + amp * sinf(u * 6.2832f * 1.5f) * sinf(u * 3.1416f);
        if (i) gfxLine(px, py, nx, ny, 2.6f * k, C_ACCENT);
        px = nx, py = ny;
    }
    gfxAAEnd(C_ACCENT);
    hit(x - 4, y - 10, w + 8, h + 20, act, 0);
    hitShape(x, y, w, h, r);
}

static void drawLyricsButton(int x, int y, int w, int h, int r, bool focus);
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
    // Progress bar: its focus ring stays clear of the cover (ending at 106) and of the time after it.
    const int px = 136, pw = 380, cy = 665;  // progress bar; the controls' centre line, the bar's middle
    if (ps.state == PLAYER_STOPPED && !ps.track.id[0]) {
        gfxTextV(30, 610, 110, 20, FONT_REGULAR, C_DIM, "Nothing playing");
    } else {
        hit(0, 612, 600, 60, ACT_OPEN_PLAYER, 0);
        hitShape(20, 624, 86, 86, 0);  // lights the cover
        // The ring hugs the cover, clear of the bar's top line (610-613) and the screen's edge.
        if (bar && g_bar_sel == BAR_ART) focusRing(20, 624, 86, 86, 6);
        drawArt(ps.track.cover, 20, 624, 86, false);
        gfxTextFit(px, 628, 22, FONT_BOLD, C_TEXT, ps.track.title, 500);
        if (g_seek_grab && bar)
            gfxText(px, 655, 17, FONT_BOLD, C_ACCENT, "Left/Right move    A drop    B cancel");
        else if (ps.state == PLAYER_ERROR)
            gfxTextFit(px, 655, 17, FONT_REGULAR, C_ERR, ps.error, 500);
        else
            { char sy[300]; gfxTextFit(px, 655, 17, FONT_REGULAR, C_DIM, trackSubYear(&ps.track, sy, sizeof sy), 500); }
        // Title and artist together, as far below the cover's top as the timeline is above its bottom.
        if (bar && g_bar_sel == BAR_SEEK) focusRing(px - 8, 688, pw + 16, 18, 9);
        drawProgress(px, 694, pw, 6, &ps, bar && g_bar_sel == BAR_SEEK);
        char a[16], b[16], t[40];
        fmtTime(g_drag_seek >= 0 ? g_drag_seek : ps.position, a, sizeof a);
        fmtTime(ps.duration, b, sizeof b);
        snprintf(t, sizeof t, "%s / %s", a, b);
        gfxTextV(px + pw + 28, 687, 20, 16, FONT_REGULAR, g_seek_grab ? C_ACCENT : C_DIM,
                 t);  // (no "Loading..." while a track starts: redundant, Luke 18 Dec)
    }
    static const int xs[] = {676, 746, 816, 878, 936};  // Prev, Play, Next, Shuffle, Repeat
    drawTransport(xs, BAR_PREV, BAR_LIKE, cy, 28, 24, &ps, bar ? g_bar_sel : -1, bg, false);
    drawLikeButton(992, cy, 24, ps.track.id[0] && tidalIsFav(ITEM_TRACK, ps.track.id), bar && g_bar_sel == BAR_LIKE, bg);
    drawQueueButton(1032, cy - 22, 64, 44, &ps, bar && g_bar_sel == BAR_QUEUE);
    drawLyricsButton(1106, cy - 22, 64, 44, 10, bar && g_bar_sel == BAR_LYRICS);
    // Opens the visualisers.
    const int vx = 1180, vy = cy - 22, vw = 64, vh = 44;
    drawVisButton(vx, vy, vw, vh, 10, bar && g_bar_sel == BAR_VIS, ACT_VIS);
}

// ---------------------------------------------------------------- fullscreen player

static float g_levels[VIS_BANDS_MAX], g_peaks[VIS_BANDS_MAX];

static uint32_t mix(uint32_t a, uint32_t b, int t)
{
    int ar = a & 255, ag = (a >> 8) & 255, ab = (a >> 16) & 255;
    int br = b & 255, bg = (b >> 8) & 255, bb = (b >> 16) & 255;
    return RGB(ar + (br - ar) * t / 255, ag + (bg - ag) * t / 255, ab + (bb - ab) * t / 255);
}

// The playing track's subtitle with its album's release year ("Artist  ·  Album  ·  2001") for the mini
// player and the full-screen player (Luke, 13 Dec). Tracks carry TIDAL's upload date, not the release, so
// the year comes from the album, asked for once per album on a small thread.
static Thread g_year_thread;
static bool g_year_thread_on;
static volatile bool g_year_busy;
static char g_year_album[24], g_year_want[24];
static volatile int g_year;
static void yearMain(void *arg)
{
    (void)arg;
    int y = tidalAlbumYear(g_year_want);
    g_year = y;
    memcpy(g_year_album, g_year_want, sizeof g_year_album);
    g_year_busy = false;
}
static const char *trackSubYear(const Item *t, char *buf, int n)
{
    if (t->album_id[0] && strcmp(t->album_id, g_year_album) && !g_year_busy) {
        if (g_year_thread_on) threadWaitForExit(&g_year_thread), threadClose(&g_year_thread);
        g_year_thread_on = false;
        snprintf(g_year_want, sizeof g_year_want, "%s", t->album_id);
        g_year_busy = true;
        if (R_SUCCEEDED(threadCreate(&g_year_thread, yearMain, NULL, NULL, 0x10000, 0x2D, -2)) &&
            R_SUCCEEDED(threadStart(&g_year_thread)))
            g_year_thread_on = true;
        else {
            g_year_busy = false;
            snprintf(g_year_album, sizeof g_year_album, "%s", t->album_id);  // no retry every frame
            g_year = 0;
        }
    }
    if (t->album_id[0] && !strcmp(t->album_id, g_year_album) && g_year)
        snprintf(buf, n, "%s  \xc2\xb7  %d", t->subtitle, g_year);
    else snprintf(buf, n, "%s", t->subtitle);
    return buf;
}

// Full-screen player and lyric player: the track's title, then "artist · album · year", each a
// link (the title opens its album with the track picked out). The cursor reaches them with Up
// from the timeline; g_full_link is the one it is on (0 title, 1 artist, 2 album), -1 none.
static int g_full_link = -1;
typedef struct { int x, y, w, h; } LinkBox;
static int fullYear(const Item *t)
{
    char buf[300];
    trackSubYear(t, buf, sizeof buf);  // (asks for the year if it isn't known yet)
    return t->album_id[0] && !strcmp(t->album_id, g_year_album) ? g_year : 0;
}
// Lays the lines out in box[] (w 0: not a link); draws them too if draw.
static void fullLinks(const Item *t, int x, int ty, int tpx, int sy, int spx, int maxw, bool draw, LinkBox box[3])
{
    const char *title = t->id[0] ? t->title : "Nothing playing";
    int tw = gfxTextWidth(tpx, FONT_BOLD, title);
    box[0] = (LinkBox){x, ty, t->album_id[0] ? (tw < maxw ? tw : maxw) : 0, tpx * 5 / 4};
    if (draw) gfxTextFit(x, ty, tpx, FONT_BOLD, C_TEXT, title, maxw);
    box[1] = box[2] = (LinkBox){x, sy, 0, spx * 5 / 4};
    if (!t->id[0]) return;
    const char *sep = "  \xc2\xb7  ";
    int sepw = gfxTextWidth(spx, FONT_REGULAR, sep), aw = gfxTextWidth(spx, FONT_REGULAR, t->artist);
    if (aw > maxw / 2 && t->album[0]) aw = maxw / 2;
    if (aw > maxw) aw = maxw;
    if (draw) gfxTextFit(x, sy, spx, FONT_REGULAR, C_DIM, t->artist, aw);
    box[1].w = t->artist_id[0] ? aw : 0;
    if (!t->album[0]) return;
    int ax = x + aw + sepw, year = fullYear(t);
    char ys[24] = "";
    if (year) snprintf(ys, sizeof ys, "%s%d", sep, year);
    int yw = year ? gfxTextWidth(spx, FONT_REGULAR, ys) : 0;
    int bw = gfxTextWidth(spx, FONT_REGULAR, t->album), room = maxw - (ax - x) - yw;
    if (bw > room) bw = room;
    if (bw < 20) return;
    if (draw) {
        gfxText(x + aw, sy, spx, FONT_REGULAR, C_DIM, sep);
        gfxTextFit(ax, sy, spx, FONT_REGULAR, C_DIM, t->album, bw);
        if (year) gfxText(ax + bw, sy, spx, FONT_REGULAR, C_DIM, ys);
    }
    box[2] = (LinkBox){ax, sy, t->album_id[0] ? bw : 0, spx * 5 / 4};
}
// Each frame, over the still part: the cursor's ring (the words drawn again on top) and the taps.
static void fullLinksLive(const Item *t, const LinkBox box[3], int tpx, int spx, uint32_t bg)
{
    for (int i = 0; i < 3; i++) {
        const LinkBox *b = &box[i];
        if (b->w <= 0) continue;
        if (g_full_link == i && g_focus_bar) {
            bgOfRing = bg;
            focusRing(b->x - 10, b->y - 4, b->w + 20, b->h + 8, PILL_R);
            gfxTextFit(b->x, b->y, i ? spx : tpx, i ? FONT_REGULAR : FONT_BOLD, C_TEXT,
                       i == 0 ? t->title : i == 1 ? t->artist : t->album, b->w);
        }
        hit(b->x - 10, b->y - 8, b->w + 20, b->h + 16, ACT_FULL_LINK, i);
    }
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
        key = (key ^ (uint64_t)fullYear(&ps.track)) * 1099511628211ull;
    }
    LinkBox links[3];
    bool linked = ps.state != PLAYER_ERROR && ps.track.id[0];
    if (!have || !gfxSnapshotRestore(key)) {
        g_art_moving = false;
        gfxGradient(0, 0, SCREEN_W, SCREEN_H, mix(tint, C_BG, 150), C_BG);
        if (have) gfxImage(cx0, cy0, cs, cs, big.rgba, big.w, big.h);
        else drawArt(ps.track.cover, cx0, cy0, cs, false);
        if (linked) {
            fullLinks(&ps.track, x, 130, 42, 192, 24, w, true, links);
        } else {
            gfxTextFit(x, 130, 42, FONT_BOLD, C_TEXT, ps.track.id[0] ? ps.track.title : "Nothing playing", w);
            if (ps.state == PLAYER_ERROR) gfxTextFit(x, 192, 22, FONT_REGULAR, C_ERR, ps.error, w);
        }
        if (ps.from_queue) {
            gfxText(x, 236, 18, FONT_REGULAR, C_DIM, "Playing from your queue");
        } else if (ps.count > 1) {
            char q[200];
            if (ps.context[0]) snprintf(q, sizeof q, "Track %d of %d  ·  %s", ps.index + 1, ps.count, ps.context);
            else snprintf(q, sizeof q, "Track %d of %d", ps.index + 1, ps.count);
            gfxTextFit(x, 236, 18, FONT_REGULAR, C_DIM, q, w);
        }
        if (have && !g_art_moving) gfxSnapshotSave(key);  // without the cover it may still change (thumbnail arriving)
    }
    int bkw = drawBackPill(30, 30, 40, RGB(40, 44, 56));
    hit(20, 14, bkw + 20, 70, ACT_CLOSE, 0);
    hitShape(30, 30, bkw, 40, PILL_R);
    hit(cx0, cy0, cs, cs, ACT_VIS, 0);
    hitShape(cx0, cy0, cs, cs, 0);
    if (linked) {
        fullLinks(&ps.track, x, 130, 42, 192, 24, w, false, links);
        fullLinksLive(&ps.track, links, 42, 24, bg);
    }
    bool bar = g_focus_bar && g_screen == SCREEN_PLAYER && g_full_link < 0;
    bgOfRing = bg;
    // The timeline, then Prev / Play / Next on a row of their own, then the other controls.
    const int seek_y = 310, row1 = 410, row2 = 512;
    if (bar && g_bar_sel == BAR_SEEK) focusRing(x - 14, seek_y - 6, w + 28, 20, 10);
    drawProgress(x, seek_y, w, 8, &ps, true);
    char a[16], b[16];
    fmtTime(g_drag_seek >= 0 ? g_drag_seek : ps.position, a, sizeof a);
    fmtTime(ps.duration, b, sizeof b);
    gfxText(x, seek_y + 20, 20, FONT_REGULAR, C_DIM, a);
    gfxText(x + w - gfxTextWidth(20, FONT_REGULAR, b), seek_y + 20, 20, FONT_REGULAR, C_DIM, b);
    if (g_seek_grab && bar) gfxText(x, seek_y - 40, 18, FONT_BOLD, C_ACCENT, "Left/Right move    A drop    B cancel");

    const int c = x + w / 2;
    const int xs[] = {c - 120, c, c + 120, x + 50, x + 150};  // Prev, Play, Next, Shuffle, Repeat
    drawTransport(xs, BAR_PREV, BAR_SHUFFLE, row1, 44, 34, &ps, bar ? g_bar_sel : -1, bg, false);
    drawTransport(xs, BAR_SHUFFLE, BAR_LIKE, row2, 44, 30, &ps, bar ? g_bar_sel : -1, bg, false);
    drawLikeButton(x + 250, row2, 28, ps.track.id[0] && tidalIsFav(ITEM_TRACK, ps.track.id), bar && g_bar_sel == BAR_LIKE,
                   bg);
    drawQueueButton(x + 350 - 32, row2 - 26, 64, 52, &ps, bar && g_bar_sel == BAR_QUEUE);
    drawLyricsButton(x + 450 - 32, row2 - 26, 64, 52, 12, bar && g_bar_sel == BAR_LYRICS);
    drawVisButton(x + 550 - 32, row2 - 26, 64, 52, 12, bar && g_bar_sel == BAR_VIS, ACT_VIS);

    drawBars(90, 590, 1130, 100, 64, false, tint);
    hit(90, 580, 1130, 120, ACT_VIS, 0);
}

// ---------------------------------------------------------------- lyrics

// The lyrics button: a note (accent while the lyrics are open).
static void drawLyricsButton(int x, int y, int w, int h, int r, bool focus)
{
    if (focus) focusRing(x, y, w, h, r);
    gfxRoundRect(x, y, w, h, r, C_SEL);
    float k = h / 44.f;
    uint32_t c = g_screen == SCREEN_LYRICS ? C_ACCENT : C_TEXT;
    int hx = x + w / 2 - (int)(4 * k), hy = y + h / 2 + (int)(7 * k), hr = (int)(6 * k);
    gfxAABegin(x, y, w, h);
    gfxCircle(hx, hy, hr, c);
    int sx = hx + hr - (int)(3 * k), st = (int)(3 * k) < 2 ? 2 : (int)(3 * k);
    gfxRect(sx, hy - (int)(20 * k), st, (int)(20 * k), c);
    gfxLine(sx + st / 2.f, hy - 19 * k, sx + 9 * k, hy - 13 * k, 3.f * k, c);  // the flag
    gfxLine(sx + 9 * k, hy - 13 * k, sx + 9 * k, hy - 8 * k, 3.f * k, c);
    gfxAAEnd(c);
    hit(x - 4, y - 10, w + 8, h + 20, ACT_LYRICS, 0);
    hitShape(x, y, w, h, r);
}

#define LYR_X 620
#define LYR_W 600
#define LYR_TOP 204
#define LYR_BOTTOM 566
#define LYR_SIZE 28
#define LYR_ROW 36
#define LYR_GAP 18
#define LYR_ANCHOR 84  // the current line's top, below the area's top
#define LYR_MAX 600
#define LYR_ROWS 6

// Each line wrapped to the width once per set of lyrics: where its rows start and its top.
static struct {
    const void *key;
    int count, total;
    int y[LYR_MAX + 1], rows[LYR_MAX + 1];
    short start[LYR_MAX + 1][LYR_ROWS + 1];
} g_lyr;
static float g_lyr_scroll;
static bool g_lyr_via_player;

static const char *lyricText(const LyricLine *l) { return l->text[0] ? l->text : "\xe2\x80\xa2  \xe2\x80\xa2  \xe2\x80\xa2"; }

// Breaks s into rows no wider than LYR_W; start[i] is where row i begins.
static int lyricWrapAt(const char *s, short *start, int size, int width)
{
    int n = 0, len = (int)strlen(s), from = 0;
    char buf[512];
    while (from < len && n < LYR_ROWS) {
        start[n++] = (short)from;
        int best = len;  // the whole rest fits?
        snprintf(buf, sizeof buf, "%s", s + from);
        if (gfxTextWidth(size, FONT_BOLD, buf) > width) {
            best = -1;
            for (int i = from + 1; i <= len; i++) {
                if (s[i] != ' ' && s[i] != 0) continue;
                int m = i - from < (int)sizeof buf - 1 ? i - from : (int)sizeof buf - 1;
                memcpy(buf, s + from, (size_t)m);
                buf[m] = 0;
                if (gfxTextWidth(size, FONT_BOLD, buf) > width) break;
                best = i;
            }
            if (best < 0) {  // one long word: cut it
                best = from + 1;
                while (best < len) {
                    int m = best - from + 1 < (int)sizeof buf - 1 ? best - from + 1 : (int)sizeof buf - 1;
                    memcpy(buf, s + from, (size_t)m);
                    buf[m] = 0;
                    if (gfxTextWidth(size, FONT_BOLD, buf) > width) break;
                    best++;
                }
            }
        }
        from = best;
        while (from < len && s[from] == ' ') from++;
    }
    start[n] = (short)len;
    return n ? n : 1;
}
static int lyricWrap(const char *s, short *start) { return lyricWrapAt(s, start, LYR_SIZE, LYR_W); }

// Over the visualisers: the lyrics as the lyrics screen shows them (the line being sung lit,
// the rest dim, scrolling with the song), larger, across the screen above the track card.
// Each row is drawn once into a sprite with a soft shadow, so it reads over any picture.
#define VL_X 110
#define VL_W 1060
#define VL_SIZE 40
#define VL_ROW 52
#define VL_GAP 20
#define VL_TOP 116
#define VL_BOTTOM 560
#define VL_ANCHOR 120  // the line being sung, below the area's top
#define VL_CACHE 24
static struct {
    const void *key;
    int count, total;
    int y[LYR_MAX + 1], rows[LYR_MAX + 1];
    short start[LYR_MAX + 1][LYR_ROWS + 1];
} g_vl;
static struct {
    const void *key;
    int line, row;
    unsigned used;
    GfxTextSprite sp;
} g_vls[VL_CACHE];
static float g_vl_scroll;

static const GfxTextSprite *vlSprite(const LyricLine *lines, int i, int r)
{
    static unsigned tick;
    float sc = gfxScale();
    int lru = 0;
    tick++;
    for (int k = 0; k < VL_CACHE; k++) {
        if (g_vls[k].key == lines && g_vls[k].line == i && g_vls[k].row == r && g_vls[k].sp.a && g_vls[k].sp.s == sc) {
            g_vls[k].used = tick;
            return &g_vls[k].sp;
        }
        if (g_vls[k].used < g_vls[lru].used) lru = k;
    }
    const char *t = lyricText(&lines[i]);
    char row[512];
    int a = g_vl.start[i][r], b = g_vl.start[i][r + 1], m = b - a < 511 ? b - a : 511;
    memcpy(row, t + a, (size_t)m);
    row[m] = 0;
    g_vls[lru].key = lines, g_vls[lru].line = i, g_vls[lru].row = r, g_vls[lru].used = tick;
    gfxTextSpriteMake(&g_vls[lru].sp, VL_SIZE, FONT_BOLD, row);
    return &g_vls[lru].sp;
}

static float lyricOutro(const LyricLine *lines, int count, double pos, double dur);
static void drawVisLyrics(const PlayerStatus *ps)
{
    if (!g_vis_lyrics || !ps->track.id[0]) return;
    lyricsWant(ps->track.id);
    const LyricLine *lines;
    int count;
    bool synced;
    static int last = -2, prev = -2;
    static u64 changed_at;
    if (lyricsLock(ps->track.id, &lines, &count, &synced) == LYR_READY && synced && count) {
        if (g_vl.key != lines || g_vl.count != (count > LYR_MAX ? LYR_MAX : count)) {
            g_vl.key = lines;
            g_vl.count = count > LYR_MAX ? LYR_MAX : count;
            int y = 0;
            for (int i = 0; i < g_vl.count; i++) {
                const char *t = lyricText(&lines[i]);
                g_vl.y[i] = y;
                g_vl.rows[i] = lyricWrapAt(t, g_vl.start[i], VL_SIZE, VL_W);
                if (!lines[i].text[0]) g_vl.start[i][1] = (short)strlen(t);
                y += g_vl.rows[i] * VL_ROW + VL_GAP;
            }
            g_vl.y[g_vl.count] = g_vl.total = y;
        }
        count = g_vl.count;
        double pos = ps->position + 0.2;
        int cur = -1;
        for (int i = 0; i < count && lines[i].t <= pos; i++) cur = i;
        u64 now = armGetSystemTick();
        if (cur != last) prev = last, last = cur, changed_at = now;
        float k = fminf(1.f, armTicksToNs(now - changed_at) / 1e9f / 0.35f);  // lit line eases in, old one out
        float target = (float)(cur < 0 ? 0 : g_vl.y[cur]) - VL_ANCHOR;
        if (target < -VL_ANCHOR) target = -VL_ANCHOR;
        float out = lyricOutro(lines, count, pos, ps->duration);  // the end: everything scrolls up and away
        if (out > 0) target += ((float)g_vl.total + VL_ROW - target) * out;
        if (fabsf(target - g_vl_scroll) > 1500) g_vl_scroll = target;
        g_vl_scroll += (target - g_vl_scroll) * fminf(1.f, g_dt * 7.f);
        int y0 = VL_TOP - (int)g_vl_scroll;
        const int dim = 105;
        for (int i = 0; i < count; i++) {
            int y = y0 + g_vl.y[i];
            if (y + g_vl.rows[i] * VL_ROW < VL_TOP - VL_ROW) continue;
            if (y > VL_BOTTOM) break;
            int al = i == cur ? dim + (int)((255 - dim) * k) : i == prev ? 255 - (int)((255 - dim) * k) : dim;
            for (int r = 0; r < g_vl.rows[i]; r++) {
                int ry = y + r * VL_ROW;
                int edge = ry - VL_TOP < VL_BOTTOM - VL_ROW - ry ? ry - VL_TOP : VL_BOTTOM - VL_ROW - ry;
                int a = edge >= 70 ? al : edge <= -VL_ROW / 2 ? 0 : al * (edge + VL_ROW / 2) / (70 + VL_ROW / 2);
                if (a <= 0) continue;
                gfxTextSpriteDraw(vlSprite(lines, i, r), VL_X, ry, C_TEXT, a, 230);
            }
        }
    }
    lyricsRelease();
}

static void lyricLayout(const LyricLine *lines, int count)
{
    if (g_lyr.key == lines && g_lyr.count == count) return;
    g_lyr.key = lines;
    g_lyr.count = count > LYR_MAX ? LYR_MAX : count;
    int y = 0;
    for (int i = 0; i < g_lyr.count; i++) {
        g_lyr.y[i] = y;
        g_lyr.rows[i] = lyricWrap(lyricText(&lines[i]), g_lyr.start[i]);
        if (!lines[i].text[0]) g_lyr.start[i][1] = (short)strlen(lyricText(&lines[i]));
        y += g_lyr.rows[i] * LYR_ROW + LYR_GAP;
    }
    g_lyr.y[g_lyr.count] = y;
    g_lyr.total = y;
}

// After the last line has been sung for a while, how far (0..1) the lyrics should have
// scrolled away: all gone by the end of the track.
static float lyricOutro(const LyricLine *lines, int count, double pos, double dur)
{
    if (count <= 0 || dur <= 0) return 0;
    double last = lines[count - 1].t, hold = fmin(4.0, (dur - last) / 2), from = last + hold, len = dur - 0.5 - from;
    if (len <= 0.5 || pos <= from) return 0;
    float k = (float)fmin(1.0, (pos - from) / len);
    return k * k * (3 - 2 * k);  // eased in and out
}

// The background colour at height y (the page's gradient), for fading text into it.
static uint32_t lyricBg(uint32_t top, int y) { return mix(top, C_BG, y * 255 / SCREEN_H); }

// Lyrics: the cover on the left with the title beside its top, the lyrics under the title
// (the line being sung lit, the rest dim, scrolling as the song goes), and the timeline and
// controls along the bottom.
static void drawLyrics(void)
{
    PlayerStatus ps;
    playerStatus(&ps);
    Art big;
    bool have = artLarge(ps.track.cover, &big);
    uint32_t tint = have ? big.average : RGB(30, 40, 50);
    uint32_t top = mix(tint, C_BG, 150);
    const int cs = 460, cx0 = 90, cy0 = 100;
    uint64_t key = 0x6c797269637321ull;
    for (const char *c = ps.track.id; *c; c++) key = (key ^ (unsigned char)*c) * 1099511628211ull;
    for (const char *c = ps.track.title; *c; c++) key = (key ^ (unsigned char)*c) * 1099511628211ull;
    key = (key ^ tint ^ (uint64_t)(uintptr_t)big.rgba) * 1099511628211ull;
    key = (key ^ (uint64_t)fullYear(&ps.track)) * 1099511628211ull;
    LinkBox links[3];
    if (!have || !gfxSnapshotRestore(key)) {
        g_art_moving = false;
        gfxGradient(0, 0, SCREEN_W, SCREEN_H, top, C_BG);
        if (have) gfxImage(cx0, cy0, cs, cs, big.rgba, big.w, big.h);
        else drawArt(ps.track.cover, cx0, cy0, cs, false);
        // Title and artist on two lines, level with the top of the cover.
        fullLinks(&ps.track, LYR_X, cy0 - 6, 36, cy0 + 44, 22, LYR_W, true, links);
        if (have && !g_art_moving) gfxSnapshotSave(key);
    }
    int bkw = drawBackPill(30, 30, 40, RGB(40, 44, 56));
    hit(20, 14, bkw + 20, 70, ACT_CLOSE, 0);
    hitShape(30, 30, bkw, 40, PILL_R);

    // The lyrics.
    lyricsWant(ps.track.id);
    const LyricLine *lines;
    int count;
    bool synced;
    LyricsState st = lyricsLock(ps.track.id, &lines, &count, &synced);
    if (st == LYR_READY && count) {
        lyricLayout(lines, count);
        count = g_lyr.count;
        double pos = (g_drag_seek >= 0 ? g_drag_seek : ps.position) + 0.2;  // lit a moment early, as it's read
        int cur = -1;  // -1: before the first line
        if (synced)
            for (int i = 0; i < count && lines[i].t <= pos; i++) cur = i;
        // Before the first words: three dots in the first line's place.
        int lead = synced ? LYR_ROW + LYR_GAP : 0;
        float target = synced ? (float)(cur < 0 ? 0 : g_lyr.y[cur] + lead) - LYR_ANCHOR
                              : (float)((g_lyr.total - (LYR_BOTTOM - LYR_TOP) / 2) *
                                        (ps.duration > 0 ? fmin(1.0, ps.position / ps.duration) : 0));
        if (target < 0) target = 0;
        if (synced) {  // the end: everything scrolls up and away
            float k = lyricOutro(lines, count, pos, ps.duration);
            if (k > 0) target += ((float)(g_lyr.total + lead) - target) * k;
        }
        if (fabsf(target - g_lyr_scroll) > 1500) g_lyr_scroll = target;  // a new track or a seek far away
        g_lyr_scroll += (target - g_lyr_scroll) * fminf(1.f, g_dt * 7.f);
        int y0 = LYR_TOP - (int)g_lyr_scroll;
        if (synced) {
            int y = y0;
            uint32_t col = cur < 0 ? C_TEXT : mix(C_TEXT, lyricBg(top, y), 150);
            if (y >= LYR_TOP - 4 && y < LYR_BOTTOM)
                gfxText(LYR_X, y, LYR_SIZE, FONT_BOLD, col, "\xe2\x80\xa2  \xe2\x80\xa2  \xe2\x80\xa2");
        }
        for (int i = 0; i < count; i++) {
            int y = y0 + lead + g_lyr.y[i], h = g_lyr.rows[i] * LYR_ROW;
            if (y + h < LYR_TOP) continue;
            if (y > LYR_BOTTOM) break;
            const char *s = lyricText(&lines[i]);
            for (int r = 0; r < g_lyr.rows[i]; r++) {
                int ry = y + r * LYR_ROW;
                if (ry < LYR_TOP - 4 || ry > LYR_BOTTOM - LYR_ROW / 2) continue;
                // Lit for the line being sung, dim for the rest; all fade out at the edges.
                uint32_t bgc = lyricBg(top, ry + LYR_ROW / 2);
                uint32_t col = !synced ? mix(C_TEXT, bgc, 60) : i == cur ? C_TEXT : mix(C_TEXT, bgc, 150);
                int edge = ry - LYR_TOP < LYR_BOTTOM - LYR_ROW - ry ? ry - LYR_TOP : LYR_BOTTOM - LYR_ROW - ry;
                if (edge < 60) col = mix(bgc, col, edge <= 0 ? 0 : edge * 255 / 60);
                char row[512];
                int a = g_lyr.start[i][r], b = g_lyr.start[i][r + 1], m = b - a < 511 ? b - a : 511;
                memcpy(row, s + a, (size_t)m);
                row[m] = 0;
                gfxText(LYR_X, ry, LYR_SIZE, FONT_BOLD, col, row);
            }
            if (synced && y >= LYR_TOP - LYR_ROW && y + h <= LYR_BOTTOM + LYR_ROW) {
                hit(LYR_X - 12, y - LYR_GAP / 2, LYR_W + 24, h + LYR_GAP, ACT_LYRIC_SEEK, i);
                hitShape(LYR_X - 12, y - LYR_GAP / 2, LYR_W + 24, h + LYR_GAP, 12);
            }
        }
    } else {
        const char *msg = st == LYR_LOADING || st == LYR_NONE ? ""
                        : st == LYR_MISSING || st == LYR_READY ? "No lyrics for this track"
                                                               : "Couldn't get the lyrics";
        if (ps.track.id[0]) gfxText(LYR_X, LYR_TOP + 40, 26, FONT_BOLD, C_DIM, msg);
    }
    lyricsRelease();

    // The timeline, then the controls in the bar's order.
    fullLinks(&ps.track, LYR_X, cy0 - 6, 36, cy0 + 44, 22, LYR_W, false, links);
    fullLinksLive(&ps.track, links, 36, 22, lyricBg(top, cy0 + 30));
    bool bar = g_focus_bar && g_screen == SCREEN_LYRICS && g_full_link < 0;
    uint32_t bg = lyricBg(top, 664);
    bgOfRing = bg;
    const int tx = 90, tw = 1100, ty = 590;
    if (bar && g_bar_sel == BAR_SEEK) focusRing(tx - 14, ty - 6, tw + 28, 20, 10);
    drawProgress(tx, ty, tw, 8, &ps, true);
    char a[16], b[16];
    fmtTime(g_drag_seek >= 0 ? g_drag_seek : ps.position, a, sizeof a);
    fmtTime(ps.duration, b, sizeof b);
    gfxText(tx, ty + 14, 17, FONT_REGULAR, C_DIM, a);
    gfxText(tx + tw - gfxTextWidth(17, FONT_REGULAR, b), ty + 14, 17, FONT_REGULAR, C_DIM, b);
    if (g_seek_grab && bar) gfxText(tx, ty - 34, 18, FONT_BOLD, C_ACCENT, "Left/Right move    A drop    B cancel");
    const int cy = 666;
    const int xs[] = {290, 370, 450, 550, 630};  // Prev, Play, Next, Shuffle, Repeat
    drawTransport(xs, BAR_PREV, BAR_LIKE, cy, 32, 26, &ps, bar ? g_bar_sel : -1, bg, false);
    drawLikeButton(710, cy, 26, ps.track.id[0] && tidalIsFav(ITEM_TRACK, ps.track.id), bar && g_bar_sel == BAR_LIKE, bg);
    drawQueueButton(768, cy - 24, 64, 48, &ps, bar && g_bar_sel == BAR_QUEUE);
    drawLyricsButton(858, cy - 24, 64, 48, 12, bar && g_bar_sel == BAR_LYRICS);
    drawVisButton(948, cy - 24, 64, 48, 12, bar && g_bar_sel == BAR_VIS, ACT_VIS);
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

// Bars: a mirrored spectrum on black, bass in the middle and treble at the edges. Its
// baseline sways in a slow wave across the screen, the colours drift round the wheel,
// peaks hang as dots of light and old frames fade into short trails. No track details:
// the now playing card shows those when the track changes.
static void drawBarsVis(const PlayerStatus *ps, bool fresh)
{
    enum { BANDS = 64, COLS = BANDS * 2 };
    static float t, hue, bass_s, energy_s;
    if (fresh) gfxClear(RGB(0, 0, 0));
    visUpdate(g_levels, g_peaks, BANDS, ps->state == PLAYER_PLAYING);
    float bass = 0, energy = 0;
    for (int b = 0; b < 6; b++) bass += g_levels[b];
    for (int b = 0; b < BANDS; b++) energy += g_levels[b];
    bass /= 6;
    energy /= BANDS;
    bass_s += (bass - bass_s) * (bass > bass_s ? 0.4f : 0.08f);
    energy_s += (energy - energy_s) * 0.05f;
    t += g_dt * (0.5f + energy_s * 1.2f);
    hue += g_dt * (5.f + energy_s * 24.f);
    gfxFade(140);
    const float left = 40, width = SCREEN_W - 80, col_w = width / COLS;
    const float up = 250, down = 90;
    float mid_y = SCREEN_H / 2 + 30 * sinf(t * 0.21f);
    // A soft pool of light under the middle that widens with the bass (size, not brightness).
    gfxGlow(SCREEN_W / 2, mid_y, 260 + 260 * bass_s, 70 + 60 * bass_s, hsv(hue + 20, 0.7f, 0.16f));
    for (int i = 0; i < COLS; i++) {
        int b = i < BANDS ? BANDS - 1 - i : i - BANDS;  // bass in the middle
        float x = left + i * col_w;
        float u = (x - left) / width;
        float base = mid_y + (55 + 40 * bass_s) * sinf(u * 6.283f * 0.9f + t * 0.9f) * sinf(t * 0.37f + 1.1f);
        float lv = g_levels[b];
        uint32_t col = hsv(hue + b * 2.6f + 40 * u, 0.78f - lv * 0.2f, 0.5f + 0.45f * lv);
        int bw = (int)col_w - 3;
        if (bw < 2) bw = 2;
        int bx = (int)x, h = (int)(lv * up);
        if (h > 1) gfxRoundRect(bx, (int)base - h, bw, h, bw / 2, col);
        int r = (int)(lv * down);
        if (r > 1) gfxRectAlpha(bx, (int)base + 4, bw, r, col, 70);
        float pk = g_peaks[b] * up;
        if (pk > 2) gfxDotLight(x + bw * 0.5f, base - pk - 7, 2.5f, hsv(hue + b * 2.6f + 60, 0.35f, 0.95f));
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
    t += g_dt;
    float rot_was = rot;
    rot += g_dt * (0.096f + energy_s * 1.08f);
    hue += g_dt * (7.2f + energy_s * 30.f);
    // When the ring turns quickly, the spokes are also drawn at in-between angles, so the
    // trails they leave are a smooth sweep instead of a fan of separate copies.
    int steps = (int)ceilf(fabsf(rot - rot_was) * 200.f);
    if (fresh || steps < 1) steps = 1;
    if (steps > 3) steps = 3;
    static GfxLightLine spokes[BANDS * 2 * 3];
    int count = 0;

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
        for (int k = 0; k < steps; k++) {
            float ak = a - (rot - rot_was) * k / steps, ck = cosf(ak), sk = sinf(ak);
            spokes[count++] = (GfxLightLine){cx + ck * r0, cy + sk * r0, cx + ck * r1, cy + sk * r1, 3, col};
        }
        float rp = r0 + 14 + g_peaks[b] * span;
        gfxDotLight(cx + ca * rp, cy + sa * rp, 2, hsv(hue + b * 2.0f + 40, 0.5f, 0.85f));
        // A thin inner ring that breathes with the bass.
        float ri = r0 - 10 - bass_s * 18;
        gfxDotLight(cx + ca * ri, cy + sa * ri, 1, hsv(hue + 180, 0.6f, 0.25f + bass_s * 0.5f));
    }
    gfxLightLines(spokes, count);

}

// The ambient scenes.
static void drawAmbientVis(const PlayerStatus *ps, bool fresh)
{
    Art big;
    bool have = artLarge(ps->track.cover, &big);
    ambientDraw(g_vis_style - 2, ps->state == PLAYER_PLAYING, have ? big.average : RGB(60, 90, 160), fresh, g_dt);
}

static bool g_vis_fresh;  // defined below: true on a visualiser's first frame
static u64 g_vis_name_at;  // when the style's name label was last brought up
static bool g_vis_quiet;  // the visualiser was opened from the phone: no name label on the TV (Luke)

// Visualiser shuffle: a new random order of every style, never starting with the one showing
// (so no style plays twice in a row across rounds).
static void vshufDeal(void)
{
    int cnt = 0;
    for (int i = 0; i < VIS_STYLES; i++)
        if (!(g_vshuf_skip & (1u << i))) g_vshuf_order[cnt++] = i;
    if (!cnt)
        for (int i = 0; i < VIS_STYLES; i++) g_vshuf_order[cnt++] = i;
    g_vshuf_n = cnt;
    for (int i = cnt - 1; i > 0; i--) {
        int j = (int)(randomGet64() % (u64)(i + 1)), t = g_vshuf_order[i];
        g_vshuf_order[i] = g_vshuf_order[j];
        g_vshuf_order[j] = t;
    }
    if (cnt > 1 && g_vshuf_order[0] == g_vis_style) {
        int j = 1 + (int)(randomGet64() % (u64)(cnt - 1)), t = g_vshuf_order[0];
        g_vshuf_order[0] = g_vshuf_order[j];
        g_vshuf_order[j] = t;
    }
    g_vshuf_pos = 0;
}

// Turns shuffle on: the style showing counts as the first of this round.
static void vshufStart(void)
{
    g_vshuf_on = true;
    vshufDeal();
    g_vshuf_pos = 0;  // (the style showing isn't in the cycle: the first change goes to one that is)
    for (int i = 0; i < g_vshuf_n; i++)
        if (g_vshuf_order[i] == g_vis_style) {
            g_vshuf_order[i] = g_vshuf_order[0];
            g_vshuf_order[0] = g_vis_style;
            g_vshuf_pos = 1;
        }
    g_vshuf_t = 0;
    LOG("ui: visualiser shuffle on, every %d min", g_vshuf_min);
}

// The next style in this round (a new round when it's used up), named briefly at the top.
static void vshufNext(void)
{
    if (g_vshuf_pos >= g_vshuf_n) vshufDeal();
    g_vis_style = g_vshuf_order[g_vshuf_pos++];
    g_vshuf_t = 0;
    g_vis_fresh = true;
    g_vis_name_at = armGetSystemTick();
    LOG("ui: visualiser shuffle -> %s", visStyleName(g_vis_style));
}

// Left/Right (and Up/Down) on a visualiser: the next or previous style, named briefly at the top.
// While shuffling, Right/Down skip to the next one in the shuffle (and Left/Up step as usual).
static void visStep(int step)
{
    if (g_vshuf_on && step > 0) {
        vshufNext();
        g_vis_ui_until = 0;
        return;
    }
    g_vshuf_t = 0;
    g_vis_style = (g_vis_style + step + VIS_STYLES) % VIS_STYLES;
    g_vis_fresh = true;
    g_vis_ui_until = 0;
    g_vis_name_at = armGetSystemTick();
    saveSettings();
}

// The style's name between arrows, with a dot for each style, fading out after a moment.
static void drawVisName(void)
{
    if (!g_vis_name_at) return;
    float age = armTicksToNs(armGetSystemTick() - g_vis_name_at) / 1e9f;
    const float show = 6.f, fade = 0.5f;
    if (age >= show) return;
    float opacity = fminf(1.f, (show - age) / fade);
    int w = 276, h = 72, x = (SCREEN_W - w) / 2, y = 24;
    gfxLayerBegin(x, y, w, h);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    if (g_vshuf_on) {
        gfxTextC(x, y + 1, w, 36, 24, FONT_BOLD, C_TEXT, visStyleName(g_vis_style));
        gfxTextC(x, y + 31, w, 18, 13, FONT_BOLD, C_ACCENT, "CYCLE");
    } else gfxTextC(x, y + 3, w, 44, 24, FONT_BOLD, C_TEXT, visStyleName(g_vis_style));
    gfxTriF(x + 24, y + 31, x + 34, y + 23, x + 34, y + 39, C_DIM);
    gfxTriF(x + w - 24, y + 31, x + w - 34, y + 23, x + w - 34, y + 39, C_DIM);
    for (int i = 0; i < VIS_STYLES; i++) {
        int dx = SCREEN_W / 2 + (2 * i - VIS_STYLES + 1) * 10;
        if (i == g_vis_style) gfxRoundRect(dx - 7, y + 51, 14, 6, 3, C_ACCENT);
        else gfxCircle(dx, y + 54, 3, C_DIM);
    }
    gfxLayerEnd((int)(238.f * opacity));
}

// A now playing card for 6 s when a new track starts: cover, title, artist. Only then: not when
// the style changes or the visualiser opens on the same track (Luke). It fades in and out like the
// other notifications.
static void drawVisCard(const PlayerStatus *ps, bool fresh)
{
    (void)fresh;
    u64 now = armGetSystemTick();
    if (strcmp(g_vis_track, ps->track.id) != 0) {
        // timed from the track's start, so a track already playing when the visualiser opens
        // (or the style changes) doesn't bring the card up
        snprintf(g_vis_track, sizeof g_vis_track, "%s", ps->track.id);
        double in = ps->position > 0 ? ps->position : 0;
        g_vis_title_at = in < 6 ? now - armNsToTicks((u64)(in * 1e9)) : 0;
    }
    float age = armTicksToNs(now - g_vis_title_at) / 1e9f;
    const float SHOW = 6.f, OUT = 0.25f;
    if (age >= SHOW || !ps->track.id[0]) return;
    float a = fminf(1.f, fminf(age / FADE_IN_S, (SHOW - age) / OUT));
    const int art = 64, pad = 10, gap = 12;
    const int title_px = 20, artist_px = 16;
    int tw = gfxTextWidth(title_px, FONT_BOLD, ps->track.title);
    int sw = gfxTextWidth(artist_px, FONT_REGULAR, ps->track.subtitle);
    int text = tw > sw ? tw : sw;
    char who[100], by[130] = "";  // a party guest's song (Luke, 19 Dec)
    if (remoteQueuedBy(&ps->track, who, sizeof who)) snprintf(by, sizeof by, "Queued by %s", who);
    int bw = by[0] ? gfxTextWidth(artist_px, FONT_BOLD, by) : 0;
    if (bw > text) text = bw;
    if (text < 140) text = 140;
    if (text > 420) text = 420;
    int w = 2 * pad + art + gap + text, h = art + 2 * pad + (by[0] ? 24 : 0);
    int x = (SCREEN_W - w) / 2, y = SCREEN_H - 24 - h;
    if (a < 1.f) gfxLayerBegin(x, y, w, h);
    gfxPatchSave(x, y, w, h);
    gfxRoundRect(x, y, w, h, 12, RGB(28, 31, 40));
    drawArt(ps->track.cover, x + pad, y + (h - art) / 2, art, false);
    int tx = x + pad + art + gap;
    gfxText(tx, y + pad, 12, FONT_BOLD, C_ACCENT, "NOW PLAYING");
    gfxTextFit(tx, y + pad + 16, title_px, FONT_BOLD, C_TEXT, ps->track.title, text);
    gfxTextFit(tx, y + pad + 43, artist_px, FONT_REGULAR, C_DIM, ps->track.subtitle, text);
    if (by[0]) gfxTextFit(tx, y + pad + 66, artist_px, FONT_BOLD, C_ACCENT, by, text);
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

static bool visNative(void)  // drawn at the full canvas size, not 1080p
{
    int scene = g_vis_style - 2;
    // (Orbit with lyrics over it ran at about 40 fps at 4K, so then it draws at 1080p)
    return (g_vis_style == 1 && !g_vis_lyrics) || scene == AMBIENT_WAVE || scene == AMBIENT_TERRAIN || scene == AMBIENT_JELLIES ||
           scene == AMBIENT_COMETS || scene == AMBIENT_GOMMAGE;
}

static void drawVis(bool fresh)
{
    PlayerStatus ps;
    playerStatus(&ps);
    // Shuffle: the next style after g_vshuf_min minutes here, or ("Per song") when the track changes.
    // It starts this frame as a fresh style.
    static char vshuf_track[64];
    bool new_track = strcmp(vshuf_track, ps.track.id) != 0;
    if (g_screen == SCREEN_VIS) snprintf(vshuf_track, sizeof vshuf_track, "%s", ps.track.id);
    if (g_vshuf_on && g_screen == SCREEN_VIS && !fresh) {
        g_vshuf_t += g_dt;
        if (g_vshuf_min ? g_vshuf_t >= g_vshuf_min * 60.f : new_track && ps.track.id[0]) {
            vshufNext();
            fresh = true;
        }
    }
    static int was_native = -1;  // Orbit changes resolution when lyrics go on or off: start it afresh
    if (was_native != (int)visNative()) fresh = true;
    was_native = visNative();
    gfxSetLowRes(!visNative());
    if (fresh) LOG("visualiser: %s at %dx%d", visStyleName(g_vis_style), gfxCanvasW(), gfxCanvasH());
    // Styles that fade the last frame into trails get back what the lyrics, cards and labels
    // covered first, so those don't smear (the rest redraw everything).
    int scene = g_vis_style - 2;
    bool trails = g_vis_style <= 1 || scene == AMBIENT_WARP || scene == AMBIENT_WAVE || scene == AMBIENT_FIREFLIES;
    if (trails && !fresh) gfxPatchRestore();
    else gfxPatchDrop();
    if (g_vis_style == 1) drawOrbitVis(&ps, fresh);
    else if (g_vis_style >= 2) drawAmbientVis(&ps, fresh);
    else drawBarsVis(&ps, fresh);
    if (trails) gfxPatchBegin();  // until the frame ends (toasts too)
    drawVisLyrics(&ps);
    if (ps.state != PLAYER_STOPPED) drawVisCard(&ps, fresh);
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_VIS_UI, 0);
    if (armGetSystemTick() >= g_vis_ui_until) drawVisName();
    if (armGetSystemTick() < g_vis_ui_until) {
        const int gap = 8, slots = VIS_STYLES + 2;
        int stride = (SCREEN_W - 32) / slots;
        int w = stride - gap, left = (SCREEN_W - slots * stride + gap) / 2;
        gfxPatchSave(0, 14, SCREEN_W, 62);
        for (int i = 0; i < slots; i++) {
            // The styles, then Shuffle (lit while on, with the style showing), then Close.
            bool close = i == VIS_STYLES + 1, shuf = i == VIS_SHUFFLE;
            bool cur = shuf ? g_vshuf_on : !close && i == g_vis_style;
            int x = left + i * stride;
            gfxRoundRect(x, 20, w, 50, PILL_R, cur ? C_ACCENT : C_SEL);
            if (g_vshuf_on && !shuf && !close && i == g_vis_style) gfxRoundRect(x + 2, 22, w - 4, 46, PILL_R - 2, C_ACCENT_DARK);
            gfxTextC(x, 20, w, 50, w < 84 ? 16 : w < 100 ? 18 : 20, FONT_BOLD, cur ? C_ON_ACCENT : C_TEXT,
                     close ? "Close" : shuf ? "Cycle" : visStyleName(i));
            hit(x, 14, w, 62, close ? ACT_CLOSE : ACT_VIS_STYLE, close ? 0 : i);
            hitShape(x, 20, w, 50, PILL_R);
        }
    }
}

// ---------------------------------------------------------------- equaliser

// (the built-in presets are in eq.c: the background plugin offers them to the phone too)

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

// The preset a slot's bands are (-1: none of them).
static int eqSlotPreset(int m)
{
    for (int p = 0; p < eqPresetTotal(); p++) {
        bool same = true;
        for (int i = 0; i < EQ_BANDS; i++)
            if (fabsf(eqPresetDb(p)[i] - g_eqm[m].db[i]) > 0.01f) same = false;
        if (same) return p;
    }
    return -1;
}

// A slot's name for the Settings row: None (off), a preset's name, or Custom.
static const char *eqSlotName(int m)
{
    if (m == g_eqm_cur) eqSlotStore();
    if (!g_eqm[m].on) return "None";
    int p = eqSlotPreset(m);
    return p >= 0 ? eqPresetName(p) : "Custom";
}

// Settings: the next choice for handheld (0) or docked (1): None, then each preset in turn
// (from Custom: None).
static void eqSlotStep(int m)
{
    if (m == g_eqm_cur) eqSlotStore();
    int cur = g_eqm[m].on ? eqSlotPreset(m) : -1;
    int next = g_eqm[m].on && cur < 0 ? -1 : cur + 1;
    if (next == 0) next = 1;  // Flat is the same as None
    if (next >= eqPresetTotal()) next = -1;
    g_eqm[m].on = next >= 0;
    if (next >= 0) memcpy(g_eqm[m].db, eqPresetDb(next), sizeof g_eqm[m].db);
    if (m == g_eqm_cur) {
        g_eq_on = g_eqm[m].on;
        memcpy(g_eq, g_eqm[m].db, sizeof g_eq);
        eqApply();
    }
    saveSettings();
    LOG("ui: %s eq %s", EQ_SLOT_LABEL[m], eqSlotName(m));
}

// Docked, undocked or headphones: the equaliser for that. Called every frame; looks twice a second.
static void eqModeCheck(void)
{
    static u64 last;
    u64 now = armGetSystemTick();
    if (now - last < armNsToTicks(500000000ull)) return;
    last = now;
    int m = eqModeNow();
    if (m == g_eqm_cur) return;
    eqSlotStore();
    g_eqm_cur = m;
    g_eq_on = g_eqm[m].on;
    memcpy(g_eq, g_eqm[m].db, sizeof g_eq);
    eqApply();
    LOG("ui: %s: equaliser %s", EQ_SLOT_LABEL[m], eqSlotName(m));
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
    int bkw = drawBackPill(26, 30, 40, C_SEL);
    hit(16, 16, bkw + 20, 64, ACT_EQ_BACK, 0);
    hitShape(26, 30, bkw, 40, PILL_R);
    gfxTextV(26 + bkw + 16, 30, 40, 34, FONT_BOLD, C_TEXT, "Equaliser");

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
    if (row_on && g_eq_row == 1 && g_eq_col == eqPresetTotal()) focusRing(sx, 98, sw, 40, PILL_R);
    gfxRoundRect(sx, 98, sw, 40, PILL_R, mine ? RGB(90, 40, 44) : cur < 0 ? C_ACCENT_DARK : C_SEL);
    gfxTextC(sx, 98, sw, 40, 18, FONT_BOLD, cur >= 0 && !mine ? C_DIM : C_TEXT, sv);
    hit(sx, 92, sw, 52, ACT_EQ_SAVE, 0);
    hitShape(sx, 98, sw, 40, PILL_R);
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
            if (row_on && g_eq_row == 1 && g_eq_col == p) focusRing(x, 98, pw, 40, PILL_R);
            gfxRoundRect(x, 98, pw, 40, PILL_R, on ? C_ACCENT_DARK : C_SEL);
            int tw = gfxTextWidth(18, FONT_BOLD, eqPresetName(p));
            if (tw <= 160) gfxTextC(x, 98, pw, 40, 18, FONT_BOLD, on ? C_ACCENT : C_TEXT, eqPresetName(p));
            else gfxTextFit(x + 16, 106, 18, FONT_BOLD, on ? C_ACCENT : C_TEXT, eqPresetName(p), pw - 24);
            hit(x, 92, pw, 52, ACT_EQ_PRESET, p);
            hitShape(x, 98, pw, 40, PILL_R);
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
    if (g_kbd_mode == 3) {
        partyPassword(g_kbd_text);
        memset(g_kbd_text, 0, sizeof g_kbd_text);
        return;
    }
    if (g_kbd_mode == 2) {
        plRename(g_kbd_text);
        return;
    }
    if (g_kbd_mode == 4) {
        findSet(g_kbd_text);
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
    gfxText(95, 256, 20, FONT_BOLD, C_DIM, g_kbd_mode == 1 ? "Name the new playlist" : g_kbd_mode == 2 ? "Rename the playlist" : g_kbd_mode == 3 ? "Party admin password" : g_kbd_mode == 4 ? "Find in this list" : "Search TIDAL");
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
        hitShape(x, y, w, KB_H, 10);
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
    int axis;         // once it moves: 1 up/down (the page), 2 sideways (one row of tiles)
    int hshelf, last_x;
    float hstart, hvel;
} Touch;

static Touch g_touch;

// The row of tiles at screen y on a page of rows (Home, Explore, artist, album, genre), or -1.
static int homeShelfAtY(View *v, int y)
{
    if (!v || !(shelfView(v) || v->job == JOB_ALBUM)) return -1;
    int rel = y - LIST_TOP + (int)v->scroll - homeTop(v);
    if (rel < 0 || y < LIST_TOP || y > LIST_BOTTOM) return -1;
    int s = rel / HOME_SHELF_H;
    return s < homeShelfCount(v) && s < HOME_ROWS_MAX ? s : -1;
}

// How far row s can slide.
static float homeMaxX(View *v, int s)
{
    Shelf sh[HOME_ROWS_MAX];
    int n = homeShelves(v, sh, HOME_ROWS_MAX);
    if (s < 0 || s >= n) return 0;
    float max = (float)(sh[s].count * HOME_STRIDE - (HOME_STRIDE - HOME_TILE) - LIST_W);
    return max < 0 ? 0 : max;
}

static void homeSetX(View *v, int s, float x)
{
    float max = homeMaxX(v, s);
    if (x > max) x = max;
    if (x < 0) x = 0;
    g_home_x[s] = g_home_x_target[s] = x;
}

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
    g_confirm_bg = g_confirm_logout = false;  // (the caller sets the one it is)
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
    if (it->kind != ITEM_TRACK && it->kind != ITEM_ALBUM && it->kind != ITEM_PLAYLIST && it->kind != ITEM_ARTIST && it->kind != ITEM_MIX) return;
    v->sel = index;
    // A track on one of the user's own playlists: it can be moved and removed (moved only in
    // the playlist's own order).
    g_pop_pl[0] = 0;
    if (it->kind == ITEM_TRACK && v->job == JOB_PLAYLIST && ownPlaylist(v->arg)) {
        snprintf(g_pop_pl, sizeof g_pop_pl, "%s", v->arg);
        g_pop_view = (int)(v - g_views);
        g_pop_vi = index;
        g_pop_movable = g_sort[JOB_PLAYLIST] == 0;
    }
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

// Opens the artist's radio as a page and plays it from the top when it loads.
static void artistRadio(const char *artist_id, const char *name, const char *cover)
{
    char title[200], arg[80];
    snprintf(title, sizeof title, "%s radio", name);
    snprintf(arg, sizeof arg, "a:%s", artist_id);
    openView(title, JOB_RADIO, arg, false);
    View *nv = &g_views[g_view_count - 1];
    snprintf(nv->cover, sizeof nv->cover, "%s", cover);
    snprintf(nv->sub, sizeof nv->sub, "Music like %s", name);
    nv->autoplay = true;
    g_focus_list = true;
    LOG("ui: artist radio %s", artist_id);
}

// ---- going to an artist, asking which when the track or album has more than one
static Item g_ar_item;     // what it was asked on
static bool g_ar_bio;      // their bio, not their page
static bool g_pick;        // (Add to playlist, below)
static int g_ar_screen, g_ar_views;  // where; moving on meanwhile drops it

static void artistOpen(const char *id, const char *name, const char *cover)
{
    if (g_ar_bio) {
        textOpen(TEXT_BIO, id, name, "Artist bio", cover);
        return;
    }
    if (g_screen == SCREEN_PLAYER || g_screen == SCREEN_LYRICS) {  // from a full-screen player's link
        g_full_link = -1;
        g_focus_bar = g_seek_grab = false;
        g_drag_seek = -1;
        g_screen = SCREEN_BROWSE;
    }
    g_head_sel = -1;
    g_alb_credits = false;
    openView(name, JOB_ARTIST, id, false);
    View *nv = &g_views[g_view_count - 1];
    snprintf(nv->cover, sizeof nv->cover, "%s", cover);  // some artist pages come without their picture
    g_focus_list = true;
    LOG("ui: artist %s", name);
}

static void artistFirst(void)
{
    char name[96], id[24];
    snprintf(name, sizeof name, "%s", g_ar_item.artist);
    char *comma = strstr(name, ", ");  // the main artist of "A, B"
    if (comma) *comma = 0;
    snprintf(id, sizeof id, "%s", g_ar_item.artist_id);
    artistOpen(id, name, "");
}

// Only names with a comma can be several artists, and not all are ("Tyler, The Creator"), so
// those are looked up first (artistPoll).
static void artistGo(const Item *it, bool bio)
{
    Item t = *it;
    g_ar_item = t;
    g_ar_bio = bio;
    if (!strstr(t.artist, ", ")) {
        artistFirst();
        return;
    }
    g_ar_screen = g_screen;
    g_ar_views = g_view_count;
    DoJob j = {.kind = DO_ARTISTS};
    j.item = t;
    mutexLock(&g_do_lock);
    j.pos = ++g_ar_seq;
    g_ar_ready = false;
    mutexUnlock(&g_do_lock);
    doPost(&j);
}

static void artistPoll(void)
{
    mutexLock(&g_do_lock);
    bool ready = g_ar_ready;
    g_ar_ready = false;
    mutexUnlock(&g_do_lock);
    if (!ready || g_pop || g_pick || g_kbd || g_screen != g_ar_screen || g_view_count != g_ar_views) return;
    if (g_ar_n > 1) popOpen(POP_ARTISTS, &g_ar_item);
    else if (g_ar_n == 1) artistOpen(g_ar[0].id, g_ar[0].name, g_ar[0].cover);
    else artistFirst();
}

// POP_ADD's rows for g_pop_item: their PR_ ids and words; returns how many.
enum { PR_NEXT, PR_QUEUE, PR_RADIO, PR_ARTIST, PR_ALBUM, PR_LIKE, PR_PLAYLIST, PR_BIO, PR_MOVE, PR_REMOVE,
       PR_RENAME, PR_DELETE, PR_CANCEL, PR_ARADIO, PR_MAX };
static int popAddRows(int *ids, const char **rows)
{
    const Item *it = &g_pop_item;
    int n = 0;
    if (it->kind == ITEM_ARTIST) {  // an artist: like it, or its bio
        ids[n] = PR_ARADIO, rows[n++] = "Artist radio";
        ids[n] = PR_LIKE, rows[n++] = tidalIsFav(ITEM_ARTIST, it->id) ? "Unlike artist" : "Like artist";
        ids[n] = PR_BIO, rows[n++] = "Artist bio";
        ids[n] = PR_CANCEL, rows[n++] = "Cancel";
        return n;
    }
    ids[n] = PR_NEXT, rows[n++] = "Play next";
    ids[n] = PR_QUEUE, rows[n++] = "Add to queue";
    if (it->kind == ITEM_MIX) {  // a mix: its tracks into the queue or a playlist, nothing else
        ids[n] = PR_PLAYLIST, rows[n++] = "Add to playlist";
        ids[n] = PR_CANCEL, rows[n++] = "Cancel";
        return n;
    }
    if (it->kind == ITEM_TRACK) ids[n] = PR_RADIO, rows[n++] = "Track radio";
    if (it->artist_id[0]) ids[n] = PR_ARTIST, rows[n++] = "Go to artist";
    if (it->kind == ITEM_ALBUM && it->artist_id[0]) ids[n] = PR_BIO, rows[n++] = "Artist bio";
    if (it->kind == ITEM_TRACK && it->album_id[0]) ids[n] = PR_ALBUM, rows[n++] = "Go to album";
    bool own = it->kind == ITEM_PLAYLIST && ownPlaylist(it->id);
    ids[n] = PR_LIKE, rows[n++] = tidalIsFav(it->kind, it->id) ? "Unlike" : "Like";
    if (it->kind == ITEM_MIX || own) n--;  // mixes can't be liked from here; own playlists are theirs
    if (it->kind != ITEM_PLAYLIST) ids[n] = PR_PLAYLIST, rows[n++] = "Add to playlist";
    if (it->kind == ITEM_TRACK && g_pop_pl[0]) {
        const View *v = g_pop_view < g_view_count ? &g_views[g_pop_view] : NULL;
        int cnt = v ? v->list.count : 0;
        if (g_pop_movable && cnt > 1) ids[n] = PR_MOVE, rows[n++] = "Move";
        ids[n] = PR_REMOVE, rows[n++] = "Remove from playlist";
    }
    if (own) {
        ids[n] = PR_RENAME, rows[n++] = "Rename";
        ids[n] = PR_DELETE, rows[n++] = "Delete playlist";
    }
    ids[n] = PR_CANCEL, rows[n++] = "Cancel";
    return n;
}
// POP_QITEM's rows (an entry on the Queue screen): the queue's own, then what a track has anywhere.
enum { QR_PLAY = PR_MAX, QR_MOVE, QR_REMOVE, QR_NEXT };
static int popQueueRows(int *ids, const char **rows)
{
    const Item *it = &g_pop_item;
    int n = 0;
    ids[n] = QR_PLAY, rows[n++] = "Play";
    ids[n] = QR_NEXT, rows[n++] = "Play next";
    ids[n] = QR_MOVE, rows[n++] = "Move";
    ids[n] = QR_REMOVE, rows[n++] = "Remove";
    ids[n] = PR_RADIO, rows[n++] = "Track radio";
    if (it->artist_id[0]) ids[n] = PR_ARTIST, rows[n++] = "Go to artist";
    if (it->album_id[0]) ids[n] = PR_ALBUM, rows[n++] = "Go to album";
    ids[n] = PR_LIKE, rows[n++] = tidalIsFav(ITEM_TRACK, it->id) ? "Unlike" : "Like";
    ids[n] = PR_PLAYLIST, rows[n++] = "Add to playlist";
    ids[n] = PR_CANCEL, rows[n++] = "Cancel";
    return n;
}
static int popRows(void)
{
    int ids[PR_MAX];
    const char *rows[PR_MAX];
    return g_pop == POP_ADD ? popAddRows(ids, rows) : g_pop == POP_QITEM ? popQueueRows(ids, rows) : g_pop == POP_CONFIRM ? 2 : g_pop == POP_ACCOUNTS ? g_acct_n + 2 : g_pop == POP_ARTISTS ? g_ar_n + 1 : 0;
}

// The track g_pop_vi of view g_pop_view, if it is still the one the popup was for.
static View *popPlaylistView(void)
{
    if (!g_pop_pl[0] || g_pop_view >= g_view_count) return NULL;
    View *v = &g_views[g_pop_view];
    if (v->job != JOB_PLAYLIST || strcmp(v->arg, g_pop_pl) != 0 || g_pop_vi >= v->list.count ||
        strcmp(v->list.items[g_pop_vi].id, g_pop_item.id) != 0)
        return NULL;
    return v;
}

// Remove (dir 0) or move up (-1) / down (1) the popup's track on its own playlist: the list changes
// now, TIDAL is told in the background.
static void plTrackEdit(int dir)
{
    View *v = popPlaylistView();
    if (!v) return;
    int i = g_pop_vi, pos = v->list.items[i].order;
    View *fv = findSuspend();  // filtered: the row's place in the whole list
    if (fv == v) {
        for (i = 0; i < v->list.count; i++)
            if (v->list.items[i].order == pos && strcmp(v->list.items[i].id, g_pop_item.id) == 0) break;
        if (i >= v->list.count) {
            findResume(fv);
            return;
        }
    }
    DoJob j = {.kind = DO_PL_EDIT, .op = dir ? PLE_MOVE : PLE_REMOVE, .pos = pos, .dir = dir};
    j.item = v->list.items[i];
    snprintf(j.pl, sizeof j.pl, "%s", g_pop_pl);
    if (dir == 0) {
        snprintf(g_undo_pl, sizeof g_undo_pl, "%s", g_pop_pl);
        g_undo_vi = i, g_undo_ord = pos;
        char m[300];
        snprintf(m, sizeof m, "Removed %s", v->list.items[i].title);
        undoOffer(UNDO_PL, &v->list.items[i], m);
        memmove(&v->list.items[i], &v->list.items[i + 1], sizeof(Item) * (size_t)(v->list.count - i - 1));
        v->list.count--;
        if (v->list.total > 0) v->list.total--;
        for (int k = 0; k < v->list.count; k++)
            if (v->list.items[k].order > pos) v->list.items[k].order--;
        if (v->sel >= v->list.count) v->sel = v->list.count ? v->list.count - 1 : 0;
    } else {
        int o = i + dir;
        if (o < 0 || o >= v->list.count) {
            findResume(fv);
            return;
        }
        Item t = v->list.items[i];
        v->list.items[i] = v->list.items[o];
        v->list.items[o] = t;
        int ord = v->list.items[i].order;  // the places stay where they were
        v->list.items[i].order = v->list.items[o].order;
        v->list.items[o].order = ord;
        v->sel = o;
    }
    findResume(fv);
    if (fv == v && dir)  // (still on the row that moved)
        for (int k = 0; k < v->list.count; k++)
            if (strcmp(v->list.items[k].id, j.item.id) == 0) v->sel = k;
    doPost(&j);
    LOG("ui: playlist edit %d at %d", dir, pos);
}

// ZR (or a tap) on an undo toast.
static void undoRun(void)
{
    int k = g_undo;
    g_undo = UNDO_NONE;
    g_toast_until = 0;
    LOG("ui: undo %d", k);
    if (k == UNDO_QUEUE) {
        toast(playerQueueUndo() ? "Queue put back" : "Can't undo: the track has changed");
    } else if (k == UNDO_LIKE) {
        if (!tidalIsFav(g_undo_item.kind, g_undo_item.id)) likeToggle(&g_undo_item);  // (says "Added to ...")
    } else if (k == UNDO_PL) {
        DoJob j = {.kind = DO_PL_EDIT, .op = PLE_INSERT};
        j.item = g_undo_item;
        snprintf(j.pl, sizeof j.pl, "%s", g_undo_pl);
        doPost(&j);
        // Back in the page too, if it is still open.
        View *fv = findSuspend();
        for (int vi = g_view_count - 1; vi >= 0; vi--) {
            View *v = &g_views[vi];
            if (v->job != JOB_PLAYLIST || strcmp(v->arg, g_undo_pl) != 0) continue;
            if (g_undo_vi > v->list.count) break;
            Item *grown = realloc(v->list.items, sizeof(Item) * (size_t)(v->list.count + 1));
            if (!grown) break;
            v->list.items = grown;
            memmove(&v->list.items[g_undo_vi + 1], &v->list.items[g_undo_vi],
                    sizeof(Item) * (size_t)(v->list.count - g_undo_vi));
            for (int q = 0; q < v->list.count + 1; q++)
                if (q != g_undo_vi && v->list.items[q].order >= g_undo_ord) v->list.items[q].order++;
            v->list.items[g_undo_vi] = g_undo_item;
            v->list.items[g_undo_vi].order = g_undo_ord;
            v->list.count++;
            if (v->list.total > 0) v->list.total++;
            break;
        }
        findResume(fv);
    }
}

// The playlist being renamed (from its popup) and its new name.
static Item g_ren_item;
static void plRename(const char *name)
{
    if (!name || !name[0] || strcmp(name, g_ren_item.title) == 0) return;
    DoJob j = {.kind = DO_PL_EDIT, .op = PLE_RENAME};
    j.item = g_ren_item;
    snprintf(j.pl, sizeof j.pl, "%s", g_ren_item.id);
    snprintf(j.pl_name, sizeof j.pl_name, "%s", name);
    doPost(&j);
    for (int k = 0; k < g_view_count; k++) {  // the new name everywhere it shows
        View *v = &g_views[k];
        if (v->job == JOB_PLAYLIST && strcmp(v->arg, g_ren_item.id) == 0)
            snprintf(v->title, sizeof v->title, "%s", name);
        for (int i = 0; i < v->list.count; i++)
            if (v->list.items[i].kind == ITEM_PLAYLIST && strcmp(v->list.items[i].id, g_ren_item.id) == 0)
                snprintf(v->list.items[i].title, sizeof v->list.items[i].title, "%s", name);
    }
    toast("Renaming...");
}

static void plRenameAsk(const Item *it)
{
    g_ren_item = *it;
    char name[128] = "";
    if (!harnessTakeText(name, sizeof name)) {
        g_swkbd_ok = "Rename";
        g_swkbd_init = it->title;
        bool shown = systemKeyboard("Rename the playlist", name, sizeof name);
        g_swkbd_init = NULL;
        g_swkbd_ok = "Search";
        if (!shown) {  // ours, starting from the name it has
            kbdOpen();
            g_kbd_mode = 2;
            snprintf(g_kbd_text, sizeof g_kbd_text, "%s", it->title);
            return;
        }
    }
    plRename(name);
}
static void pickOpen(const Item *it);
static float g_pop_a;  // fade
static int g_pop_shown;  // the kind on screen (still there while it fades out)

// Signs in a remembered account straight away (Switch user), or says why not.
static void switchAccount(long long id, bool from_phone)
{
    char name[96] = "";
    for (int i = 0; i < g_acct_n; i++)
        if (g_accts[i].id == id) snprintf(name, sizeof name, "%s", g_accts[i].name);
    finishAccountJobs();
    int r = g_switch_result = tidalSwitchTo(id);  // (nothing changes unless it worked)
    char msg[200];
    if (r > 0) {
        g_acct_switched = true;
        snprintf(msg, sizeof msg, "Switched to %s", name[0] ? name : "that account");
    } else if (r < 0) {  // TIDAL signed them out: sign them in again, here (the phone does its own)
        snprintf(msg, sizeof msg, "TIDAL signed %s out: sign in again", name[0] ? name : "that account");
        if (!from_phone) {
            g_login_from_settings = true;
            startLogin(false);
        }
    } else {
        snprintf(msg, sizeof msg, "Couldn't switch: try again");
    }
    toast(msg);
}

static void popPick(int row)
{
    int kind = g_pop;
    g_pop = POP_NONE;
    char msg[300];
    int pr = -1;
    if (kind == POP_ADD) {
        int ids[PR_MAX];
        const char *rows[PR_MAX];
        int n = popAddRows(ids, rows);
        if (row >= 0 && row < n) pr = ids[row];
    }
    if (kind == POP_QITEM) {
        int ids[PR_MAX];
        const char *rows[PR_MAX];
        int n = popQueueRows(ids, rows);
        if (row >= 0 && row < n) pr = ids[row];
        g_pop_item.kind = ITEM_TRACK;
        if (pr == PR_RADIO || pr == PR_ARTIST || pr == PR_ALBUM) {  // these open a page: out of the Queue screen
            g_screen = SCREEN_BROWSE;
            g_focus_bar = g_seek_grab = false;
            g_q_head = false;
        }
    }
    if (pr == PR_ARADIO) {
        char id[64], name[160], cover[64];
        snprintf(id, sizeof id, "%s", g_pop_item.id);
        snprintf(name, sizeof name, "%s", g_pop_item.title);
        snprintf(cover, sizeof cover, "%s", g_pop_item.cover);
        artistRadio(id, name, cover);
    } else if (pr == PR_RADIO) {
        char title[200];
        snprintf(title, sizeof title, "%s radio", g_pop_item.title);
        char cover[64];
        snprintf(cover, sizeof cover, "%s", g_pop_item.cover);
        openView(title, JOB_RADIO, g_pop_item.id, false);
        View *nv = &g_views[g_view_count - 1];
        snprintf(nv->cover, sizeof nv->cover, "%s", cover);
        snprintf(nv->sub, sizeof nv->sub, "Tracks like %s by %s", g_pop_item.title, g_pop_item.artist);
        nv->autoplay = true;
        g_focus_list = true;
    } else if (pr == PR_ARTIST) {
        artistGo(&g_pop_item, false);
    } else if (pr == PR_ALBUM) {
        Item it = g_pop_item;
        openView(it.album, JOB_ALBUM, it.album_id, false);
        View *nv = &g_views[g_view_count - 1];
        snprintf(nv->cover, sizeof nv->cover, "%s", it.cover);
        if (it.released) snprintf(nv->sub, sizeof nv->sub, "%s  ·  %d", it.artist, it.released / 10000);
        else snprintf(nv->sub, sizeof nv->sub, "%s", it.artist);
        g_focus_list = true;
    } else if (pr == PR_BIO) {
        const Item *it = &g_pop_item;
        if (it->kind == ITEM_ARTIST) textOpen(TEXT_BIO, it->id, it->title, "Artist bio", it->cover);
        else artistGo(it, true);
    } else if (pr == PR_MOVE) {
        moveStart(MOVE_PL);
    } else if (pr == PR_REMOVE) {
        plTrackEdit(0);
    } else if (pr == PR_RENAME) {
        plRenameAsk(&g_pop_item);
    } else if (pr == PR_DELETE) {
        popOpen(POP_CONFIRM, &g_pop_item);  // asks first, on Cancel
        g_confirm_logout = false;
        g_pop_sel = 1;
    } else if (kind == POP_ARTISTS) {
        if (row >= 0 && row < g_ar_n) artistOpen(g_ar[row].id, g_ar[row].name, g_ar[row].cover);
    } else if (kind == POP_ACCOUNTS) {
        if (row >= 0 && row < g_acct_n) {
            g_settings_page = false;
            switchAccount(g_accts[row].id, false);
        } else if (row == g_acct_n) {  // Add account: a new sign-in
            g_settings_page = false;
            g_login_from_settings = true;
            startLogin(false);
        }
    } else if (kind == POP_CONFIRM && g_confirm_bg) {
        g_confirm_bg = false;
        if (row == 0) {
            char err[160] = "";
            if (bgInstall(VERSION_STRING, err, sizeof err)) g_bg_on = true, toast("Background plugin installed: restart the console to start it");
            else toast(err);
        }
    } else if (kind == POP_CONFIRM && g_confirm_logout) {
        g_confirm_logout = false;
        if (row == 0) {
            LOG("ui: log out");
            g_settings_page = false;
            startLogin(true);
        }
    } else if (kind == POP_CONFIRM) {
        if (row == 0) {
            DoJob j = {.kind = DO_PL_EDIT, .op = PLE_DELETE};
            j.item = g_pop_item;
            snprintf(j.pl, sizeof j.pl, "%s", g_pop_item.id);
            doPost(&j);
            favDropFromViews(ITEM_PLAYLIST, g_pop_item.id);
            toast("Deleting...");
        }
    } else if (pr == PR_LIKE) {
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
            submit(it->kind == ITEM_ALBUM ? JOB_ALBUM : it->kind == ITEM_MIX ? JOB_MIX : JOB_PLAYLIST, it->id, JOB_VIEW_QUEUE);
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
        if (pr == QR_PLAY) {
            playerQueueJump(g_pop_section, g_pop_index);
            g_q_sel = 0;
            g_q_scroll_target = 0;
        } else if (pr == QR_MOVE) {
            (void)base;
            moveStart(MOVE_QUEUE);
        } else if (pr == QR_REMOVE) {
            playerQueueRemove(g_pop_section, g_pop_index);
            snprintf(msg, sizeof msg, "Removed %s", g_pop_item.title);
            undoOffer(UNDO_QUEUE, NULL, msg);
        } else if (pr == QR_NEXT && playerQueueNext(g_pop_section, g_pop_index, g_pop_item.id)) {
            g_q_sel = 0;
            g_q_scroll_target = 0;
            toast("Moved to play next");
        }
    }
}

// Move mode (Luke): "Move" in a track's hold menu picks it up; up and down carry it through
// the queue or playlist, A drops it there and B puts it back where it was.
static void moveStart(int kind)
{
    if (kind == MOVE_QUEUE) {
        if (playerQueueItems(g_pop_section, 0, NULL, 0) < 2) return;
        g_move_sec = g_pop_section;
        g_move_i = g_move_from = g_pop_index;
        snprintf(g_move_id, sizeof g_move_id, "%s", g_pop_item.id);
    } else {
        View *v = popPlaylistView();
        if (!v) return;
        g_move_view = (int)(v - g_views);
        g_move_i = g_move_from = g_pop_vi;
        g_move_ord = v->list.items[g_pop_vi].order;
        snprintf(g_move_pl, sizeof g_move_pl, "%s", g_pop_pl);
        v->sel = g_pop_vi;
    }
    g_move = kind;
    g_focus_list = true;
    memset(g_mv_off, 0, sizeof g_mv_off);
    g_mv_lift = (float)g_move_i;
    g_mv_touch = false;
    toast(g_touch_last ? "Drag it up or down, let go to drop" : "Moving: up and down to move it, A to drop, B to cancel");
}

// The queue moves on under a picked-up track (a song ends): find it again by its id, a row or
// two away; once it is the one playing there is nothing left to move.
static void moveFollow(void)
{
    if (g_move != MOVE_QUEUE) return;
    Item near[5];
    int from = g_move_i - 2 < 0 ? 0 : g_move_i - 2;
    int n = playerQueueItems(g_move_sec, from, near, 5) - from, at = -1;  // (it returns the total)
    if (n > 5) n = 5;
    for (int k = 0; k < n && at < 0; k++)
        if (!strcmp(near[k].id, g_move_id)) at = from + k;
    if (at < 0) {
        g_move = MOVE_NONE;
        toast("That track is playing now");
        return;
    }
    if (at != g_move_i) memset(g_mv_off, 0, sizeof g_mv_off), g_mv_lift += (float)(at - g_move_i), g_mv_to += at - g_move_i;
    g_move_from += at - g_move_i;
    g_move_i = at;
    PlayerStatus ps;
    playerStatus(&ps);
    g_q_sel = (g_move_sec == QUEUE_USER ? 0 : ps.queue_count) + g_move_i;
}

static View *moveView(void)
{
    if (g_move_view >= g_view_count) return NULL;
    View *v = &g_views[g_move_view];
    return v->job == JOB_PLAYLIST && !strcmp(v->arg, g_move_pl) && g_move_i < v->list.count ? v : NULL;
}

static bool moveStepRaw(int d);
// One row up or down; anim: the row it passes slides over (the d-pad; a drop has them in place)
static bool moveStep(int d)
{
    int i = g_move_i;
    if (!moveStepRaw(d)) return false;
    if (i >= 0 && i < MOVE_MAX) g_mv_off[i] = (float)d;  // the passed row was drawn one slot over
    return true;
}
static bool moveStepRaw(int d)
{
    if (g_move == MOVE_QUEUE) {
        int n = playerQueueItems(g_move_sec, 0, NULL, 0);
        if (g_move_i + d < 0 || g_move_i + d >= n) return false;
        playerQueueMove(g_move_sec, g_move_i, d);
        g_move_i += d;
        PlayerStatus ps;
        playerStatus(&ps);
        g_q_sel = (g_move_sec == QUEUE_USER ? 0 : ps.queue_count) + g_move_i;
        return true;
    }
    View *v = moveView();
    if (!v) return g_move = MOVE_NONE, false;
    int i = g_move_i, o = i + d;
    if (o < 0 || o >= v->list.count) return false;
    Item t = v->list.items[i];  // swapped here only; TIDAL gets one move when it is dropped
    v->list.items[i] = v->list.items[o];
    v->list.items[o] = t;
    int ord = v->list.items[i].order;  // the places stay where they were
    v->list.items[i].order = v->list.items[o].order;
    v->list.items[o].order = ord;
    v->sel = g_move_i = o;
    return true;
}

static void moveEnd(bool drop)
{
    int kind = g_move;
    if (!drop) {
        while (g_move_i != g_move_from && moveStep(g_move_i > g_move_from ? -1 : 1)) {}
        if (g_move) toast("Move cancelled");
    } else if (kind == MOVE_PL && g_move_i != g_move_from) {
        View *v = moveView();
        if (v) {
            DoJob j = {.kind = DO_PL_EDIT, .op = PLE_MOVE, .pos = g_move_ord};
            j.item = v->list.items[g_move_i];
            j.dir = j.item.order - g_move_ord;
            snprintf(j.pl, sizeof j.pl, "%s", g_move_pl);
            doPost(&j);
            LOG("ui: playlist move %d by %d", g_move_ord, j.dir);
        }
    }
    g_move = MOVE_NONE;
}

static void drawPopup(int kind, float a)
{
    const char *add_rows[PR_MAX];
    int add_ids[PR_MAX];
    const char *const *rows = add_rows;
    int n = 0;
    if (kind == POP_QITEM) n = popQueueRows(add_ids, add_rows);
    static const char *const confirm_rows[] = {"Delete playlist", "Cancel"}, *const logout_rows[] = {"Log out", "Cancel"},
                             *const bg_rows[] = {"Install", "Not now"};
    if (kind == POP_ADD) n = popAddRows(add_ids, add_rows), rows = add_rows;
    if (kind == POP_CONFIRM) n = 2, rows = g_confirm_bg ? bg_rows : g_confirm_logout ? logout_rows : confirm_rows;
    const char *acct_rows[ARTISTS_MAX + 1];
    if (kind == POP_ARTISTS) {
        n = 0;
        for (int i = 0; i < g_ar_n; i++) acct_rows[n++] = g_ar[i].name;
        acct_rows[n++] = "Cancel";
        rows = acct_rows;
    }
    if (kind == POP_ACCOUNTS) {
        n = 0;
        for (int i = 0; i < g_acct_n; i++) acct_rows[n++] = g_accts[i].name;
        acct_rows[n++] = "Add account";
        acct_rows[n++] = "Cancel";
        rows = acct_rows;
    }
    int w = 460, rh = n > 10 ? 42 : n > 9 ? 46 : n > 6 ? 50 : 56, h = 104 + n * rh, x = (SCREEN_W - w) / 2,
        y = (SCREEN_H - h) / 2 - 20;
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(140 * a));
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_POP_CLOSE, 0);  // a tap outside closes it
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    drawArt(g_pop_item.cover, x + 20, y + 20, 56, false);
    gfxTextFit(x + 90, y + 22, 22, FONT_BOLD, C_TEXT, g_pop_item.title, w - 110);
    gfxTextFit(x + 90, y + 52, 17, FONT_REGULAR, kind == POP_CONFIRM ? C_TEXT : C_DIM,
               kind == POP_ARTISTS ? "Pick an artist" : kind == POP_ACCOUNTS ? "Pick an account, or add another." :
               kind == POP_CONFIRM ? (g_confirm_bg ? "Music keeps playing when SW2Tide is closed and during games."
                                      : g_confirm_logout ? "You'll sign in again with the QR code."
                                                       : "Delete this playlist? This can't be undone.")
                                   : g_pop_item.subtitle, w - 110);
    for (int i = 0; i < n; i++) {
        int ry = y + 92 + i * rh;
        if (i == g_pop_sel) gfxRoundRect(x + 10, ry, w - 20, rh - 6, 12, C_ACCENT_DARK);
        gfxTextV(x + 30, ry, rh - 6, 22, i == g_pop_sel ? FONT_BOLD : FONT_REGULAR, i == n - 1 ? C_DIM : C_TEXT, rows[i]);
        hit(x + 10, ry, w - 20, rh - 6, ACT_POP_PICK, i);
        hitShape(x + 10, ry, w - 20, rh - 6, 12);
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
        hitShape(x + 10, ry, w - 20, rh - 6, 12);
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

// "Queued by Sam" for a party guest's track, ending at right; the width it took, 0 if nobody's (Luke).
static int queuedBy(const Item *it, int right, int y, uint32_t color)
{
    char by[100], t[130];
    if (!remoteQueuedBy(it, by, sizeof by)) return 0;
    snprintf(t, sizeof t, "Queued by %s", by);
    int w = gfxTextWidth(16, FONT_REGULAR, t);
    if (w > 360) w = 360;
    gfxTextFit(right - w, y, 16, FONT_REGULAR, color, t, w + 2);
    return w + 30;
}

static void drawQueue(void)
{
    PlayerStatus ps;
    playerStatus(&ps);
    int nu = ps.queue_count, nc = playerQueueItems(QUEUE_CONTEXT, 0, NULL, 0), total = nu + nc;
    if (g_q_sel >= total) g_q_sel = total > 0 ? total - 1 : 0;
    if (total == 0) g_q_head = false;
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
    g_q_scroll += (g_q_scroll_target - g_q_scroll) * (0.35f + 0.45f * g_fast);
    if (fabsf(g_q_scroll_target - g_q_scroll) < 0.5f) g_q_scroll = g_q_scroll_target;
    int oy = Q_TOP - (int)g_q_scroll;
    hit(0, Q_TOP, SCREEN_W, Q_BOTTOM - Q_TOP, ACT_Q_AREA, 0);

    // Now playing
    gfxText(Q_X, oy + np_y, 16, FONT_BOLD, C_DIM, "NOW PLAYING");
    if (ps.track.id[0]) {
        int y = oy + np_y + 32;
        drawArt(ps.track.cover, Q_X, y, 76, false);
        gfxTextFit(Q_X + 96, y + 8, 26, FONT_BOLD, C_ACCENT, ps.track.title, Q_W - 220);
        gfxTextFit(Q_X + 96, y + 44, 18, FONT_REGULAR, C_DIM, ps.track.subtitle, Q_W - 220 - queuedBy(&ps.track, Q_X + Q_W, y + 44, C_ACCENT));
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
                    nu ? "Nothing more after the queue."
                       : g_touch_last ? "Nothing else to play. Hold on a track to queue it."
                                      : "Nothing else to play. Hold A on a track to queue it.");
            continue;
        }
        int first = ((int)g_q_scroll - y0) / Q_ROW - 1, last = first + (Q_BOTTOM - Q_TOP) / Q_ROW + 3;
        if (first < 0) first = 0;
        if (last > n) last = n;
        static Item rows[16];
        int cnt = last - first > 16 ? 16 : last - first;
        if (cnt < 0) cnt = 0;  // (a picked-up track is still drawn, below)
        if (cnt > 0) playerQueueItems(sec, first, rows, cnt);
        int lifted = g_move == MOVE_QUEUE && g_move_sec == sec ? g_move_i : -1;
        static Item one;
        for (int r = 0; r <= cnt; r++) {  // r == cnt: the picked-up track, last so it is on top
            int i;
            Item *it;
            if (r == cnt) {
                if (lifted < 0) break;
                i = lifted;
                if (i >= first && i < first + cnt) it = &rows[i - first];
                else if (i < n && (playerQueueItems(sec, i, &one, 1), true)) it = &one;  // (it returns the total)
                else break;
            } else {
                i = first + r;
                if (i == lifted) continue;
                it = &rows[r];
            }
            bool moving = i == lifted;
            float off = moving ? moveLiftPos() - (float)i : g_move == MOVE_QUEUE && g_move_sec == sec ? moveRowOff(i) : 0;
            int k = base + i, y = oy + y0 + i * Q_ROW + (int)lroundf(off * Q_ROW);
            if (y + Q_ROW < Q_TOP - 10 || y > Q_BOTTOM) continue;
            bool sel = k == g_q_sel && focus;
            if (moving) moveLifted(Q_X - 10, y, Q_W + 20, Q_ROW - 6);
            else if (sel) gfxRoundRect(Q_X - 10, y, Q_W + 20, Q_ROW - 6, 10, C_ACCENT_DARK);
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
            if (itemLiked(it)) {
                heartShape(Q_X + Q_W - dw - (dw ? 15 : 8), y + 28.f, 12, 2.f, true, C_ACCENT);
                dw += dw ? 24 : 20;
            }
            dw += queuedBy(it, Q_X + Q_W - dw - (dw ? 20 : 0), y + 20, sel ? C_TEXT : C_ACCENT);
            gfxTextFit(Q_X + 68, y + 6, 21, FONT_REGULAR, ps.track.id[0] && !strcmp(ps.track.id, it->id) ? C_ACCENT : C_TEXT, it->title, Q_W - 90 - dw);
            gfxTextFit(Q_X + 68, y + 34, 16, FONT_REGULAR, C_DIM, it->subtitle, Q_W - 90 - dw);
            if (y + Q_ROW > Q_TOP && y < Q_BOTTOM) hit(Q_X - 10, y, Q_W + 20, Q_ROW - 6, ACT_Q_ITEM, k);
            if (y + Q_ROW > Q_TOP && y < Q_BOTTOM) hitShape(Q_X - 10, y, Q_W + 20, Q_ROW - 6, 10);
            if (g_move == MOVE_QUEUE && !moving) gfxRectAlpha(Q_X - 10, y, Q_W + 20, Q_ROW - 6, C_BG, 130);
        }
    }
    edgeFades(Q_X - 20, Q_W + 40, Q_TOP - 6, 610, g_q_scroll, maxs);
    // Header over the rows scrolled under it.
    gfxRect(0, 0, SCREEN_W, Q_TOP - 6, C_BG);
    hit(0, 0, SCREEN_W, Q_TOP - 6, ACT_NONE, 0);
    int bkw = drawBackPill(26, 30, 40, C_SEL);
    hit(16, 16, bkw + 20, 64, ACT_Q_BACK, 0);
    hitShape(26, 30, bkw, 40, PILL_R);
    gfxTextV(26 + bkw + 16, 30, 40, 34, FONT_BOLD, C_TEXT, "Queue");
    if (ps.track.id[0] && ps.repeat != REPEAT_ONE && !(ps.ended && ps.state == PLAYER_STOPPED)) {
        // What is left to play and, if the music stops there, when that is (Luke, 19 Dec). With
        // autoqueue or repeat on it doesn't stop, and while paused nobody knows.
        double d = ps.duration > 0 ? ps.duration : ps.track.duration;
        int left = remoteQueueSeconds() + (int)(d > ps.position ? d - ps.position : 0), mins = (left + 59) / 60;
        char t[80];
        int n = mins >= 60 ? snprintf(t, sizeof t, "%d hr %d min left", mins / 60, mins % 60) : snprintf(t, sizeof t, "%d min left", mins);
        TimeCalendarTime ct;
        TimeCalendarAdditionalInfo info;
        if (ps.state == PLAYER_PLAYING && ps.repeat == REPEAT_OFF && !g_autoqueue &&
            R_SUCCEEDED(timeToCalendarTimeWithMyRule((u64)time(NULL) + (u64)left, &ct, &info)))
            snprintf(t + n, sizeof t - (size_t)n, "  \xc2\xb7  ends %02d:%02d", ct.hour, ct.minute);
        gfxTextV(Q_X + Q_W - gfxTextWidth(18, FONT_REGULAR, t), 30, 40, 18, FONT_REGULAR, C_DIM, t);
    }
    if (total) {  // the queue and the rest of the list; the track playing goes on
        const char *cl = "Clear queue";
        int cw = gfxTextWidth(18, FONT_BOLD, cl) + 48;
        int cx = 26 + bkw + 16 + gfxTextWidth(34, FONT_BOLD, "Queue") + 28;  // after the title, as on every page (Luke, 19 Dec)
        bgOfRing = C_BG;
        if (g_q_head && !g_focus_bar) focusRing(cx, 30, cw, 40, PILL_R);
        gfxRoundRect(cx, 30, cw, 40, PILL_R, C_SEL);
        gfxTextC(cx, 30, cw, 40, 18, FONT_BOLD, C_TEXT, cl);
        hit(cx - 4, 20, cw + 8, 60, ACT_Q_CLEAR, 0);
        hitShape(cx, 30, cw, 40, PILL_R);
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

// Opening a full screen waits a moment, so the press lights its control before the page changes.
static int g_defer_act = -1, g_defer_arg;
static u64 g_defer_at;
static bool g_defer_run;

// ---------------------------------------------------------------- text pages (artist bio, album credits)

static int g_tp_kind = -1;
static char g_tp_id[64];
static char *g_tp_text;  // the UI's own copy, once it has arrived
typedef struct { int off, len, x, y, px, font, maxw; uint32_t color; } TextLine;
static TextLine *g_tp_lines;
static int g_tp_bpx = 21, g_tp_blh = 32, g_tp_lpx;  // paragraphs' size and line height (the bio panel's are smaller)
static float g_tp_per_word;  // pixels of height per word: how fast reading speed scrolls
static int g_tp_nlines, g_tp_cap, g_tp_height, g_tp_lw;  // lines' x are from the column's left
static float g_tp_scroll, g_tp_scroll_target;
// The page sits in the browse panel, under its header.
#define TP_X LIST_X
#define TP_W (LIST_W - 10)
#define TP_TOP LIST_TOP
#define TP_BOTTOM LIST_BOTTOM

static void textRequest(int kind, const char *id)
{
    mutexLock(&g_do_lock);
    bool have = g_tx_kind == kind && strcmp(g_tx_id, id) == 0 && g_tx_state != -1;
    if (!have) {
        free(g_tx);
        g_tx = NULL;
        g_tx_kind = kind;
        snprintf(g_tx_id, sizeof g_tx_id, "%s", id);
        g_tx_state = 1;
        g_tx_err[0] = 0;
    }
    mutexUnlock(&g_do_lock);
    if (have) return;
    DoJob j = {.kind = DO_TEXT, .on = kind == TEXT_CREDITS};
    snprintf(j.item.id, sizeof j.item.id, "%s", id);
    doPost(&j);
}

static void tpFree(void)
{
    free(g_tp_text);
    g_tp_text = NULL;
    g_tp_nlines = g_tp_height = 0;
}

// A text view's arg is "b:<artist id>" (bio) or "c:<album id>" (credits).
static void tpUse(int kind, const char *id)
{
    if (kind == g_tp_kind && strcmp(id, g_tp_id) == 0) return;
    tpFree();
    g_tp_kind = kind;
    snprintf(g_tp_id, sizeof g_tp_id, "%s", id);
    g_tp_scroll = g_tp_scroll_target = 0;
    textRequest(kind, id);
}

static void textOpen(int kind, const char *id, const char *title, const char *sub, const char *cover)
{
    if (!id || !id[0]) return;
    char arg[80];
    snprintf(arg, sizeof arg, "%c:%s", kind == TEXT_CREDITS ? 'c' : 'b', id);
    g_tp_kind = -1;  // a fresh page, from the top
    tpUse(kind, id);
    openView(title, JOB_TEXT, arg, false);
    View *v = &g_views[g_view_count - 1];
    snprintf(v->sub, sizeof v->sub, "%s", sub);
    snprintf(v->cover, sizeof v->cover, "%s", cover ? cover : "");
    g_screen = SCREEN_BROWSE;
    g_focus_bar = false;
    g_focus_list = true;
    LOG("ui: %s for %s", kind == TEXT_CREDITS ? "credits" : "bio", title);
}

static void tpAdd(int off, int len, int x, int y, int px, int font, uint32_t color, int maxw)
{
    if (g_tp_nlines == g_tp_cap) {
        int cap = g_tp_cap * 2 + 64;
        TextLine *m = realloc(g_tp_lines, sizeof(TextLine) * (size_t)cap);
        if (!m) return;
        g_tp_lines = m;
        g_tp_cap = cap;
    }
    g_tp_lines[g_tp_nlines++] = (TextLine){off, len, x, y, px, font, maxw, color};
}

// Word-wraps text[off, off+n) into lines no wider than w; returns how many.
static int tpWrap(int off, int n, int x, int w, int px, int font, uint32_t color, int lh, int y)
{
    const char *t = g_tp_text;
    char buf[1024];
    int lines = 0, a = off, end = off + n;
    while (a < end) {
        while (a < end && t[a] == ' ') a++;
        if (a >= end) break;
        int b = a, fit = -1;
        while (b < end) {
            int e = b;
            while (e < end && t[e] == ' ') e++;
            while (e < end && t[e] != ' ') e++;
            int len = e - a < (int)sizeof buf - 1 ? e - a : (int)sizeof buf - 1;
            memcpy(buf, t + a, (size_t)len);
            buf[len] = 0;
            if (fit >= 0 && gfxTextWidth(px, font, buf) > w - 12) break;  // a margin: Fit's own measure may differ a little
            fit = e;
            b = e;
        }
        tpAdd(a, fit - a, x, y + lines * lh, px, font, color, w);
        lines++;
        a = fit;
    }
    return lines;
}

static void tpLayout(int w)
{
    g_tp_nlines = 0;
    g_tp_lw = w;
    const char *t = g_tp_text;
    int y = 0;
    for (int a = 0; t[a];) {
        int e = a;
        while (t[e] && t[e] != '\n') e++;
        int n = e - a;
        const char *tab = memchr(t + a, '\t', (size_t)n);
        if (n == 0) {
            y += 14;
        } else if (t[a] == '\x01') {  // a heading
            if (y) y += 14;
            y += 38 * tpWrap(a + 1, n - 1, 0, w, 23, FONT_BOLD, C_ACCENT, 38, y);
        } else if (tab) {  // a role, and who
            int k = (int)(tab - (t + a));
            tpAdd(a, k, 0, y + 2, 17, FONT_BOLD, C_DIM, 300);
            int l = tpWrap(a + k + 1, n - k - 1, 320, w - 320, 19, FONT_REGULAR, C_TEXT, 28, y);
            y += 28 * (l ? l : 1) + 8;
        } else {  // a paragraph, a little space after it
            y += g_tp_blh * tpWrap(a, n, 0, w, g_tp_bpx, FONT_REGULAR, C_TEXT, g_tp_blh, y) + g_tp_blh * 7 / 16;
        }
        a = t[e] ? e + 1 : e;
    }
    g_tp_height = y;
    g_tp_lpx = g_tp_bpx;
    int words = 0;
    for (int i = 0; t[i]; i++) words += (unsigned char)t[i] > ' ' && (i == 0 || (unsigned char)t[i - 1] <= ' ');
    g_tp_per_word = words ? (float)y / (float)words : 0.f;
}

static uint32_t mixRGB(uint32_t a, uint32_t b, float t)  // a to b, t 0..1
{
    int k = (int)(t * 256.f);
    uint32_t r = ((a & 0xff) * (256 - k) + (b & 0xff) * k) >> 8;
    uint32_t g = (((a >> 8) & 0xff) * (256 - k) + ((b >> 8) & 0xff) * k) >> 8;
    uint32_t bl = (((a >> 16) & 0xff) * (256 - k) + ((b >> 16) & 0xff) * k) >> 8;
    return RGB(r, g, bl);
}

// Draws the laid-out lines from y0 (already scrolled), each fading out as it nears an edge:
// fully shown between top1 and bottom1, gone at top0 and bottom0, so none pops in or out.
static void tpDraw(int x, float y0, int top0, int top1, int bottom1, int bottom0, uint32_t bg)
{
    char buf[1024];
    for (int i = 0; i < g_tp_nlines; i++) {
        const TextLine *l = &g_tp_lines[i];
        float ly = y0 + l->y, lb = ly + l->px * 1.25f;
        float a = fminf((ly - top0) / (float)(top1 - top0), (bottom0 - lb) / (float)(bottom0 - bottom1));
        if (a <= 0.f) continue;
        if (a > 1.f) a = 1.f;
        a = a * a * (3.f - 2.f * a);  // eased
        int n = l->len < (int)sizeof buf - 1 ? l->len : (int)sizeof buf - 1;
        memcpy(buf, g_tp_text + l->off, (size_t)n);
        buf[n] = 0;
        gfxTextFitF(x + l->x, ly, l->px, l->font, a < 1.f ? mixRGB(bg, l->color, a) : l->color, buf, l->maxw);
    }
}

// Scrolls text by itself at reading speed (about 4 words a second, 240 a minute): a pause
// first, a pause at the end, then back to the top. Pressing Up or Down holds it a moment.
static void autoScroll(float *target, float maxs, float words_per_s, bool on)
{
    if (!on || maxs <= 0 || g_tp_per_word <= 0) {
        g_auto_hold = 2.f;
        return;
    }
    if (g_auto_hold > 0) {
        g_auto_hold -= g_dt;
        return;
    }
    if (*target >= maxs) {
        *target = 0;
        g_auto_hold = 2.5f;
        return;
    }
    *target += words_per_s * g_tp_per_word * g_dt;
    if (*target >= maxs) *target = maxs, g_auto_hold = 4.f;
}

static void drawTextBody(View *v)
{
    if (v->job == JOB_ALBUM) tpUse(TEXT_CREDITS, v->arg);
    else if (strlen(v->arg) > 2) tpUse(v->arg[0] == 'c' ? TEXT_CREDITS : TEXT_BIO, v->arg + 2);
    g_tp_bpx = 21, g_tp_blh = 32;
    int state;
    char err[256];
    mutexLock(&g_do_lock);
    bool mine = g_tx_kind == g_tp_kind && strcmp(g_tx_id, g_tp_id) == 0;
    state = mine ? g_tx_state : 1;
    snprintf(err, sizeof err, "%s", g_tx_err);
    if (mine && state == 2 && !g_tp_text && g_tx) {
        g_tp_text = strdup(g_tx);
        g_tp_nlines = 0;
    }
    mutexUnlock(&g_do_lock);
    if (g_tp_text && (!g_tp_nlines || g_tp_lw != TP_W || g_tp_lpx != g_tp_bpx)) tpLayout(TP_W);

    float maxs = (float)(g_tp_height - (TP_BOTTOM - TP_TOP) + 20);
    bool credits = v->job == JOB_ALBUM || v->arg[0] == 'c';
    autoScroll(&g_tp_scroll_target, maxs, credits ? 8.f : 4.f, g_focus_list && !g_focus_bar && g_head_sel < 0 && !g_sort_menu && !g_pop);
    if (g_tp_scroll_target > maxs) g_tp_scroll_target = maxs;
    if (g_tp_scroll_target < 0) g_tp_scroll_target = 0;
    g_tp_scroll += (g_tp_scroll_target - g_tp_scroll) * 0.35f;
    if (fabsf(g_tp_scroll_target - g_tp_scroll) < 0.5f) g_tp_scroll = g_tp_scroll_target;
    float oy = TP_TOP + 10 - g_tp_scroll;
    if (g_tp_text) {
        tpDraw(TP_X, oy, TP_TOP - 6, TP_TOP + 10, TP_BOTTOM - 24, TP_BOTTOM, C_BG);
        int area = TP_BOTTOM - TP_TOP;
        if (g_tp_height > area) {
            int bar = area * area / g_tp_height;
            if (bar < 30) bar = 30;
            int y = TP_TOP + (int)((area - bar) * g_tp_scroll / (maxs > 1 ? maxs : 1));
            gfxRect(LIST_X + LIST_W + 20, y, 4, bar, C_SEL);
        }
    } else if (state == -1) {
        gfxTextFit(TP_X, TP_TOP + 10, 22, FONT_REGULAR, C_DIM, err[0] ? err : "Nothing here.", TP_W);
    }
}

// An artist page's header (it scrolls with the rows): the picture, the name, and the bio in a
// panel that A (or a tap) steps into to scroll.
static void drawArtistHero(View *v, int y)
{
    if (y + ARTIST_HERO < LIST_TOP - 10) return;
    int s = 236, x = LIST_X;
    const char *pic = v->cover;
    for (int i = 0; !pic[0] && i < v->list.count; i++)  // tidalArtist puts the picture on the first row title
        if (v->list.items[i].kind == ITEM_HEADER) pic = v->list.items[i].cover;
    drawArt(pic, x, y + 6, s, true);
    int tx = x + s + 28, w = LIST_X + LIST_W - tx;
    const int radio_w = 168;
    gfxTextFit(tx, y + 4, 38, FONT_BOLD, C_TEXT, v->title, w - PAGE_LIKE_W - radio_w - 32);
    {  // Artist radio, left of the heart
        int rx = LIST_X + LIST_W - PAGE_LIKE_W - 16 - radio_w, ry = y + 8;
        bgOfRing = C_BG;
        bool f = g_focus_list && !g_focus_bar && g_art_radio && !g_bio_pop;
        drawPillButton(rx, ry, radio_w, 40, "Artist radio", f, false, false, ACT_ART_RADIO, 0);
    }
    {  // the artist's heart, at the end of the name's line
        int hx = LIST_X + LIST_W - PAGE_LIKE_W, hy = y + 8, hh = 40;
        bool liked = tidalIsFav(ITEM_ARTIST, v->arg);
        bgOfRing = C_BG;
        if (g_focus_list && !g_focus_bar && g_art_like && !g_bio_pop) focusRing(hx, hy, PAGE_LIKE_W, hh, PILL_R);
        gfxRoundRect(hx, hy, PAGE_LIKE_W, hh, PILL_R, C_SEL);
        heartShape(hx + PAGE_LIKE_W / 2.f, hy + hh / 2.f - 1.f, 22.f, 2.4f, liked, liked ? C_ACCENT : C_TEXT);
        hit(hx, hy - 8, PAGE_LIKE_W, hh + 16, ACT_PAGE_LIKE, 1);
        hitShape(hx, hy, PAGE_LIKE_W, hh, PILL_R);
    }
    int px = tx, py = y + 62, pw = w, ph = s + 6 - 62, padx = 18, pady = 16;
    bool focus = g_focus_list && !g_focus_bar && g_bio_sel && !g_bio_pop;
    bgOfRing = C_BG;
    if (focus) focusRing(px, py, pw, ph, 14);  // (it fills its middle: before the panel)
    gfxRoundRect(px, py, pw, ph, 14, C_PANEL);
    hit(px, py, pw, ph, ACT_BIO, 0);
    tpUse(TEXT_BIO, v->arg);
    int state;
    mutexLock(&g_do_lock);
    bool mine = g_tx_kind == TEXT_BIO && strcmp(g_tx_id, v->arg) == 0;
    state = mine ? g_tx_state : 1;
    if (mine && state == 2 && !g_tp_text && g_tx) {
        g_tp_text = strdup(g_tx);
        g_tp_nlines = 0;
    }
    mutexUnlock(&g_do_lock);
    int cw = pw - padx - 14;  // the scroll bar sits in the last few pixels
    if (!g_tp_text || g_bio_pop) {  // (the popup lays the words out wider: leave them to it)
        if (!g_tp_text && state == -1) gfxText(px + padx, py + pady, 19, FONT_REGULAR, C_DIM, "No bio for this artist.");
        return;
    }
    g_tp_bpx = 19, g_tp_blh = 27;
    if (!g_tp_nlines || g_tp_lw != cw || g_tp_lpx != g_tp_bpx) tpLayout(cw);
    int top = py + pady, bottom = py + ph - pady, area = bottom - top;
    float maxs = (float)(g_tp_height - area);
    autoScroll(&g_bio_scroll_target, maxs, 4.f, focus);
    if (g_bio_scroll_target > maxs) g_bio_scroll_target = maxs;
    if (g_bio_scroll_target < 0) g_bio_scroll_target = 0;
    g_bio_scroll += (g_bio_scroll_target - g_bio_scroll) * 0.35f;
    if (fabsf(g_bio_scroll_target - g_bio_scroll) < 0.5f) g_bio_scroll = g_bio_scroll_target;
    tpDraw(px + padx, top - g_bio_scroll, py + 2, top, bottom, py + ph - 2, C_PANEL);  // fading in the padding
    if (maxs > 0) {  // how far through: a thin bar down the panel's right
        int bar = area * area / g_tp_height;
        if (bar < 24) bar = 24;
        gfxRect(px + pw - 8, top + (int)((area - bar) * g_bio_scroll / maxs), 3, bar, C_DIM);
    }
}

// The whole bio over most of the browse panel: Up and Down (or by itself) to scroll, A or B to close.
static void drawBioPopup(View *v)
{
    int x = LIST_X - 14, y = 22, w = LIST_W + 40, h = LIST_BOTTOM - 10 - y, padx = 30;
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_BIO, 1);  // a tap outside closes
    gfxRectAlpha(SIDEBAR_W, 0, SCREEN_W - SIDEBAR_W, LIST_BOTTOM + 4, RGB(0, 0, 0), 150);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    hit(x, y, w, h, ACT_NONE, 0);
    int cw = w - 2 * padx, top = y + 74, bottom = y + h - 22, area = bottom - top;
    if (g_tp_text) {
        g_tp_bpx = 21, g_tp_blh = 32;
        if (!g_tp_nlines || g_tp_lw != cw || g_tp_lpx != g_tp_bpx) tpLayout(cw);
        float maxs = (float)(g_tp_height - area);
        autoScroll(&g_biop_scroll_target, maxs, 4.f, true);
        if (g_biop_scroll_target > maxs) g_biop_scroll_target = maxs;
        if (g_biop_scroll_target < 0) g_biop_scroll_target = 0;
        g_biop_scroll += (g_biop_scroll_target - g_biop_scroll) * 0.35f;
        if (fabsf(g_biop_scroll_target - g_biop_scroll) < 0.5f) g_biop_scroll = g_biop_scroll_target;
        tpDraw(x + padx, top - g_biop_scroll, y + 54, top, bottom - 10, y + h - 6, C_PANEL);
        if (maxs > 0) {
            int bar = area * area / g_tp_height;
            if (bar < 30) bar = 30;
            gfxRect(x + w - 12, top + (int)((area - bar) * g_biop_scroll / maxs), 4, bar, C_DIM);
        }
    }
    gfxTextFit(x + padx, y + 18, 30, FONT_BOLD, C_TEXT, v->title, cw - 160);
    const char *hint = "B to close";
    gfxText(x + w - padx - gfxTextWidth(16, FONT_BOLD, hint), y + 30, 16, FONT_BOLD, C_DIM, hint);
}

static void barFocus(bool on);

// Up and Down scroll, ZR / ZL a page, Left back to the sidebar (B is the browse screen's).
static void textInput(u64 down, u64 fresh)
{
    int page = TP_BOTTOM - TP_TOP - 60;
    float maxs = (float)(g_tp_height - (TP_BOTTOM - TP_TOP) + 20);
    if (down & (HidNpadButton_AnyUp | HidNpadButton_AnyDown)) g_auto_hold = 3.f;
    if (down & HidNpadButton_AnyUp) g_tp_scroll_target -= 64;
    if (down & HidNpadButton_AnyDown) {
        if (g_tp_scroll_target < maxs) g_tp_scroll_target += 64;
        else if (fresh & HidNpadButton_AnyDown) barFocus(true);  // past the end: on to the mini player
    }
    if ((down & HidNpadButton_ZR) && !(bindAll() & HidNpadButton_ZR)) g_tp_scroll_target += page;
    if ((down & HidNpadButton_ZL) && !(bindAll() & HidNpadButton_ZL)) g_tp_scroll_target -= page;
    if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
}

// A new party admin password, typed just now (nothing typed: left as it was).
static void partyPassword(const char *pw)
{
    if (!pw[0]) return;
    if (strlen(pw) < 4) return toast("Use at least 4 characters");
    toast(remotePartySetPassword(pw) ? "Party admin password saved" : "Couldn't save the password");
}

static void doAction(int act, int arg)
{
    if ((act == ACT_VIS || act == ACT_OPEN_PLAYER) && !g_defer_run && g_screen != SCREEN_VIS) {
        bool shown = false;
        for (int i = 0; i < g_hit_count; i++) shown |= g_hits[i].act == act && g_hits[i].arg == arg;
        if (shown) {
            pressFeedback(act, arg);
            g_defer_act = act;
            g_defer_arg = arg;
            g_defer_at = armGetSystemTick() + armNsToTicks(110000000ull);
            return;
        }
    }
    pressFeedback(act, arg);
    View *v = g_view_count ? &g_views[g_view_count - 1] : NULL;
    switch (act) {
    case ACT_MENU:
        g_menu = arg;
        g_focus_list = arg != MENU_SEARCH && arg != MENU_EXIT;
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
    case ACT_HOME_LINK:  // Explore's Genres / Moods buttons
        g_home_tabs = false;
        openView(arg ? "Moods" : "Genres", JOB_LINKS, arg ? "Moods" : "Genres", false);
        g_focus_list = true;
        break;
    case ACT_HOME_TAB:
        openView("Home", JOB_HOME, arg ? "1" : "0", true);
        g_focus_list = true;
        g_home_tabs = true;
        g_home_tab_sel = arg;
        break;
    // Switch User keeps this account until the new one is approved, so B on the sign-in screen cancels.
    case ACT_ACCOUNT:  // arg 1: Log out (asks first); 0: Switch user
        if (arg == 1) {
            Item it = {0};
            snprintf(it.title, sizeof it.title, "Log out of TIDAL");
            popOpen(POP_CONFIRM, &it);
            g_confirm_logout = true;
            g_pop_sel = 1;  // on Cancel
            g_focus_list = true, g_set_sel = SET_ROW_ACCOUNT, g_set_col = 1;
            break;
        }
        g_acct_n = tidalAccounts(g_accts, 6);
        if (g_acct_n > 0) {  // accounts signed in before: pick one, no new sign-in
            Item it = {0};
            snprintf(it.title, sizeof it.title, "Switch user");
            popOpen(POP_ACCOUNTS, &it);
            g_focus_list = true, g_set_sel = SET_ROW_ACCOUNT, g_set_col = 0;
            break;
        }
        g_settings_page = false;
        g_login_from_settings = true;  // B on the sign-in screen comes back here
        startLogin(false);
        break;
    case ACT_SETTING:
        g_focus_list = true;
        g_set_tabs = false;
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
    case ACT_ANIM:  // a load-in style; -1: the next one (the Settings row's button)
        g_focus_list = true;
        if (arg < 0) {
            g_set_sel = SET_ROW_ANIM, g_set_col = 0;
            arg = (g_anim + 1) % ANIM_COUNT;
        }
        g_anim = g_anim_sel = arg;
        g_anim_t0 = armGetSystemTick();
        saveSettings();
        LOG("ui: load-in animation %s", ANIM_NAMES[g_anim]);
        break;
    case ACT_CTL_OPEN:  // arg 1: Credits, 2: the load-in animation test
        g_anim_page = arg == 2;
        g_anim_sel = g_anim;
        g_anim_t0 = armGetSystemTick();
        g_credits = arg == 1;
        g_ctl_page = true;
        g_ctl_sel = 0;
        g_ctl_listen = false;
        g_focus_list = true;
        break;
    case ACT_CTL_BACK:
        g_ctl_page = g_ctl_listen = false;
        g_set_sel = g_anim_page ? SET_ROW_ANIM : g_credits ? SET_ROW_CREDITS : 3;
        g_set_col = g_anim_page ? 1 : 0;
        g_credits = g_anim_page = false;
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
    case ACT_GAPLESS:
        g_focus_list = true;
        g_set_sel = SET_ROW_GAPLESS;
        g_set_col = 0;
        g_gapless = !g_gapless;
        playerSetGapless(g_gapless);
        saveSettings();
        break;
    case ACT_XFADE:
        g_focus_list = true;
        g_set_sel = SET_ROW_XFADE;
        g_set_col = arg;
        if (arg == 0) {  // the next length (and on)
            int k = 0;
            for (int i = 0; i < XFADE_COUNT; i++)
                if (XFADE_SECONDS[i] == g_xfade_s) k = i;
            if (g_xfade_on) g_xfade_s = XFADE_SECONDS[(k + 1) % XFADE_COUNT];
            g_xfade_on = true;
        } else {
            g_xfade_on = !g_xfade_on;
        }
        playerSetCrossfade(g_xfade_on ? g_xfade_s : 0);
        saveSettings();
        LOG("ui: crossfade %s, %d s", g_xfade_on ? "on" : "off", g_xfade_s);
        break;
    case ACT_VSHUF:
        g_focus_list = true;
        g_set_sel = SET_ROW_VSHUF;
        g_set_col = arg + 1;
        if (arg == 0) {  // the next interval; settable while the cycle is off too (Luke)
            int k = 0;
            for (int i = 0; i < VSHUF_MIN_COUNT; i++)
                if (VSHUF_MINUTES[i] == g_vshuf_min) k = i;
            g_vshuf_min = VSHUF_MINUTES[(k + 1) % VSHUF_MIN_COUNT];
        } else if (g_vshuf_on) {
            g_vshuf_on = false;
        } else {
            vshufStart();
        }
        saveSettings();
        LOG("ui: visualiser cycle %s, %d min", g_vshuf_on ? "on" : "off", g_vshuf_min);
        break;
    case ACT_VISLYR:
        g_focus_list = true;
        g_set_sel = SET_ROW_VISLYR;
        g_set_col = 0;
        g_vis_lyrics = !g_vis_lyrics;
        saveSettings();
        break;
    case ACT_REMOTE:
        g_focus_list = true;
        g_set_sel = SET_ROW_REMOTE;
        g_remote_on = !g_remote_on;
        remoteSetEnabled(g_remote_on);
        g_set_col = settingCols(SET_ROW_REMOTE) - 1;
        saveSettings();
        LOG("ui: phone remote %s", g_remote_on ? "on" : "off");
        break;
    case ACT_PARTY:
        if (!g_remote_on) break;
        g_focus_list = true;
        g_set_sel = SET_ROW_PARTY;
        g_set_col = 0;
        remotePartySet(!remotePartyOn());
        LOG("ui: party mode %s", remotePartyOn() ? "on" : "off");
        break;
    case ACT_PLIMIT: {  // arg: which limit * 3 + column (songs, time, switch)
        if (!g_remote_on) break;
        static const int songs[] = {1, 2, 3, 4, 5, 6, 8, 10, 15, 20}, mins[] = {5, 10, 15, 20, 30, 45, 60, 120, 180, 240, 360, 720};
        int which = arg / 3, col = arg % 3;
        g_focus_list = true;
        g_set_sel = which ? SET_ROW_PLIM_NEXT : SET_ROW_PLIM_ADD;
        g_set_col = col;
        PartyLimit l = remotePartyLimit(which);
        if (col == 2) l.on = !l.on;
        else {  // the next one up (a phone can set any number), and round again
            const int *v = col ? mins : songs, n = col ? 12 : 10;
            int *cur = col ? &l.mins : &l.n, k = 0;
            while (k < n && v[k] <= *cur) k++;
            *cur = v[k % n];
        }
        remotePartySetLimit(which, l);
        break;
    }
    case ACT_PARTYPW: {
        if (!g_remote_on) break;
        g_focus_list = true;
        g_set_sel = SET_ROW_PARTYPW;
        g_set_col = 0;
        char pw[128] = "";
        if (!harnessTakeText(pw, sizeof pw)) {
            g_swkbd_ok = "Save";
            g_swkbd_pw = true;
            bool shown = systemKeyboard("Party admin password", pw, sizeof pw);
            g_swkbd_ok = "Search";
            g_swkbd_pw = false;
            if (!shown) {  // ours
                kbdOpen();
                g_kbd_mode = 3;
                break;
            }
        }
        partyPassword(pw);
        memset(pw, 0, sizeof pw);
        break;
    }
    case ACT_BGPLUGIN: {
        g_focus_list = true;
        g_set_sel = SET_ROW_BG;
        g_set_col = 0;
        char err[160] = "";
        if (!g_bg_on) {
            if (bgInstall(VERSION_STRING, err, sizeof err)) g_bg_on = true, toast("Background plugin installed: restart the console to start it");
            else toast(err);
        } else {
            if (bgUninstall(err, sizeof err)) g_bg_on = false, toast("Background plugin removed");
            else toast(err);
        }
        break;
    }
    case ACT_BGPLAY:
        if (!g_bg_on) break;
        g_focus_list = true;
        g_set_sel = SET_ROW_BGPLAY;
        g_set_col = 0;
        g_bg_play = !g_bg_play;
        saveSettings();
        break;
    case ACT_AUTOQUEUE:
        g_set_sel = SET_ROW_AUTOQUEUE;
        g_set_col = 0;
        g_autoqueue = !g_autoqueue;
        playerSetAutoqueue(g_autoqueue);
        saveSettings();
        break;
    case ACT_UPDATE:
    case ACT_UPD_PICK:
    case ACT_UPD_CANCEL: updAction(act, arg); break;
    case ACT_SLEEP:
        g_focus_list = true;
        g_set_sel = SET_ROW_SLEEP;
        g_set_col = arg;
        g_sleep_min = SLEEP_MINUTES[arg];
        int secs = g_sleep_min * 60;
        FILE *dev = DEV_BUILD ? fopen(APP_DIR "/dev-sleep-secs", "r") : NULL;  // development: a short timer, in seconds
        if (dev) {
            if (g_sleep_min && fscanf(dev, "%d", &secs) != 1) secs = g_sleep_min * 60;
            fclose(dev);
        }
        playerSetSleep(secs);  // from now
        LOG("ui: sleep timer %d min", g_sleep_min);
        break;
    case ACT_SS:
        g_focus_list = true;
        g_set_sel = SET_ROW_SS;
        g_set_col = arg;
        ssSettingChange(arg);
        break;
    case ACT_QUEUE_OPEN:
        if (g_screen == SCREEN_QUEUE) {  // the Queue button again: it closes, like B
            doAction(ACT_Q_BACK, 0);
            break;
        }
        {
            g_queue_back = g_screen;
            g_queue_focus.bar = g_focus_bar;
            g_queue_focus.list = g_focus_list;
            g_queue_focus.bar_sel = g_bar_sel;
            g_queue_focus.head_sel = g_head_sel;
            g_q_sel = 0;
            g_q_head = false;
            g_q_scroll = g_q_scroll_target = 0;
        }
        g_focus_bar = g_seek_grab = false;
        g_drag_seek = -1;
        g_screen = SCREEN_QUEUE;
        break;
    case ACT_Q_BACK:
        g_screen = g_queue_back == SCREEN_QUEUE ? SCREEN_BROWSE : g_queue_back;
        // Back where it was: on the Queue button if it came from there, else the same list row.
        g_focus_bar = g_queue_focus.bar;
        g_seek_grab = false;
        g_bar_sel = g_queue_focus.bar_sel;
        g_focus_list = g_queue_focus.list;
        g_head_sel = g_queue_focus.head_sel;
        break;
    case ACT_PAGE_LIKE:
        if (arg == 1 && v && v->job == JOB_ARTIST && v->arg[0]) {  // the artist page's heart
            Item it = {0};
            it.kind = ITEM_ARTIST;
            it.available = true;
            snprintf(it.id, sizeof it.id, "%s", v->arg);
            snprintf(it.title, sizeof it.title, "%s", v->title);
            snprintf(it.artist, sizeof it.artist, "%s", v->title);
            snprintf(it.cover, sizeof it.cover, "%s", v->cover);
            likeToggle(&it);
            break;
        }
        if (v && pageLikeable(v)) {
            Item it = pageItem(v);
            likeToggle(&it);
        }
        break;
    case ACT_UNDO:
        if (undoShowing()) undoRun();
        break;
    case ACT_ART_RADIO:
        if (v && v->job == JOB_ARTIST && v->arg[0]) {
            const char *pic = v->cover;
            for (int i = 0; !pic[0] && i < v->list.count; i++)
                if (v->list.items[i].kind == ITEM_HEADER) pic = v->list.items[i].cover;
            char id[64], name[160], cover[64];
            snprintf(id, sizeof id, "%s", v->arg);
            snprintf(name, sizeof name, "%s", v->title);
            snprintf(cover, sizeof cover, "%s", pic);
            artistRadio(id, name, cover);
        }
        break;
    case ACT_BIO:  // the artist's bio panel: open it in a popup (arg 1: close the popup)
        if (arg == 1) {
            g_bio_pop = false;
            break;
        }
        g_focus_list = true;
        g_focus_bar = false;
        g_bio_sel = g_bio_pop = true;
        g_biop_scroll = g_biop_scroll_target = 0;
        g_auto_hold = 2.f;
        break;
    case ACT_ALB_ARTIST: {
        View *av = g_view_count && !g_settings_page ? &g_views[g_view_count - 1] : NULL;
        const Item *t = albumArtistItem(av);
        if (!t) break;
        artistGo(t, false);
        break;
    }
    case ACT_INFO: {
        View *iv = g_view_count && !g_settings_page ? &g_views[g_view_count - 1] : NULL;
        if (iv && iv->job == JOB_ALBUM) {  // the credits take the tracks' place, and back
            g_alb_credits = !g_alb_credits;
            if (g_alb_credits) g_tp_kind = -1, tpUse(TEXT_CREDITS, iv->arg), g_auto_hold = 2.f;
            LOG("ui: %s for %s", g_alb_credits ? "credits" : "tracks", iv->title);
        }
        else if (iv && iv->job == JOB_ARTIST) textOpen(TEXT_BIO, iv->arg, iv->title, "Artist bio", iv->cover);
        break;
    }
    case ACT_Q_CLEAR:
        playerQueueClear();
        g_q_head = false;
        g_q_sel = 0;
        undoOffer(UNDO_QUEUE, NULL, "Queue cleared");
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
        if (g_screen != SCREEN_PLAYER && g_screen != SCREEN_VIS && g_screen != SCREEN_LYRICS) g_full_return = g_screen;
        if (g_focus_bar && g_bar_sel == BAR_ART) g_bar_sel = BAR_PLAY;  // the player opens with Play selected
        g_screen = SCREEN_PLAYER;
        break;
    case ACT_LYRICS:
        if (g_screen == SCREEN_LYRICS) {  // the button again closes them; the cursor stays on it
            g_seek_grab = false;
            g_drag_seek = -1;
            g_screen = g_lyr_via_player ? SCREEN_PLAYER : g_full_return;
            if (g_focus_bar) g_bar_sel = BAR_LYRICS;
            break;
        }
        if (g_screen != SCREEN_PLAYER && g_screen != SCREEN_VIS) g_full_return = g_screen;
        g_lyr_via_player = g_screen == SCREEN_PLAYER;
        g_screen = SCREEN_LYRICS;
        g_focus_bar = true;
        g_bar_sel = BAR_LYRICS;
        break;
    case ACT_LYRIC_SEEK: {
        PlayerStatus ps;
        playerStatus(&ps);
        const LyricLine *lines;
        int count;
        bool synced;
        if (lyricsLock(ps.track.id, &lines, &count, &synced) == LYR_READY && synced && arg >= 0 && arg < count)
            playerSeek(lines[arg].t);
        lyricsRelease();
        break;
    }
    case ACT_SET_TAB:  // a Settings category: its first row
        if (arg >= 0 && arg < SET_TABS) {
            if (settingTab(g_set_sel) != arg) g_set_scroll = g_set_scroll_target = 0;
            g_set_sel = SET_TAB_ROWS[arg][0];
            g_set_col = 0;
            g_set_tab_sel = arg;
            LOG("ui: settings tab %s", SET_TAB_NAMES[arg]);
        }
        break;
    case ACT_FULL_LINK: {  // a full-screen player's title (its album, at it), artist or album
        PlayerStatus ps;
        playerStatus(&ps);
        Item t = ps.track;
        if (!t.id[0] || (arg == 1 ? !t.artist_id[0] : !t.album_id[0])) break;
        if (arg == 1) {
            artistGo(&t, false);
            break;
        }
        g_full_link = -1;
        g_focus_bar = g_seek_grab = false;
        g_drag_seek = -1;
        g_screen = SCREEN_BROWSE;
        openView(t.album, JOB_ALBUM, t.album_id, false);
        View *nv = &g_views[g_view_count - 1];
        snprintf(nv->cover, sizeof nv->cover, "%s", t.cover);
        snprintf(nv->sub, sizeof nv->sub, "%s", t.artist);
        if (arg == 0) snprintf(nv->want, sizeof nv->want, "%s", t.id);
        g_focus_list = true;
        g_head_sel = -1;
        LOG("ui: %s from the full-screen player", arg == 0 ? "track's album" : "album");
        break;
    }
    case ACT_CLOSE:
        g_focus_bar = g_seek_grab = false;
        g_drag_seek = -1;
        g_screen = g_screen == SCREEN_VIS && g_vis_via_player                 ? SCREEN_PLAYER
                 : g_screen == SCREEN_LYRICS && g_lyr_via_player ? SCREEN_PLAYER
                                                                  : g_full_return;
        break;
    case ACT_VIS:
        // The visualiser button opens the visualisers straight away; the fullscreen player
        // is only opened from the artwork and track name in the bar.
        if (g_screen != SCREEN_PLAYER && g_screen != SCREEN_VIS && g_screen != SCREEN_LYRICS) g_full_return = g_screen;
        if (g_screen != SCREEN_VIS) g_vis_via_player = g_screen == SCREEN_PLAYER;
        g_screen = SCREEN_VIS;
        break;
    case ACT_VIS_UI:
        g_vis_ui_until = armGetSystemTick() > g_vis_ui_until ? armGetSystemTick() + armNsToTicks(6000000000ull) : 0;
        break;
    case ACT_VIS_STYLE:
        if (arg == VIS_SHUFFLE) {  // Shuffle toggles; a style picks it and stops shuffling
            if (g_vshuf_on) g_vshuf_on = false, LOG("ui: visualiser shuffle off");
            else vshufStart();
            g_vis_ui_until = armGetSystemTick() + armNsToTicks(6000000000ull);
            saveSettings();
            break;
        }
        if (g_vshuf_on) g_vshuf_on = false, LOG("ui: visualiser shuffle off");
        g_vis_style = arg;
        g_vis_ui_until = armGetSystemTick() + armNsToTicks(6000000000ull);
        g_vis_fresh = true;
        saveSettings();
        break;
    case ACT_SORT_MENU:
        g_sort_menu = !g_sort_menu;
        if (v) g_sort_sel = g_sort[v->job < JOB_KINDS ? v->job : 0];
        break;
    case ACT_SORT_CLOSE: g_sort_menu = false; break;
    case ACT_FILTER_MENU:
        if (g_filter_menu) filterClose();
        else if (v && v->job == JOB_SEARCH) {
            g_filter_menu = true;
            g_filter_was = g_sfilter;
            g_filter_sel = 0;
            g_sort_menu = false;
        }
        break;
    case ACT_FILTER_PICK:
        if (arg >= 0 && arg < 4) g_sfilter ^= 1 << arg, g_filter_sel = arg;
        break;
    case ACT_FILTER_CLOSE: filterClose(); break;
    case ACT_VPICK_OPEN:
        g_focus_list = true;
        g_set_sel = SET_ROW_VSHUF;
        g_set_col = 0;
        g_vpick = true;
        g_vpick_sel = 0;
        break;
    case ACT_VPICK:
        if (arg < 0 || arg >= VIS_STYLES) break;
        g_vpick_sel = arg;
        g_vshuf_skip ^= 1u << arg;
        if (g_vshuf_skip == (1u << VIS_STYLES) - 1) {  // (the last one can't go)
            g_vshuf_skip ^= 1u << arg;
            toast("The cycle needs at least one visualiser");
            break;
        }
        g_vshuf_pos = VIS_STYLES;  // a fresh order from the ticked ones
        break;
    case ACT_VPICK_CLOSE:
        if (g_vpick) saveSettings();
        g_vpick = false;
        break;
    case ACT_QR:
        if (arg == 1) {
            g_qr_pop = false;
            break;
        }
        g_focus_list = true;
        g_set_sel = SET_ROW_REMOTE;
        g_set_col = 0;
        g_qr_pop = g_remote_on && remoteUrl()[0];
        break;
    case ACT_FIND:
        if (v && findActive(v)) {  // on "Find: word": the filter off
            findClear();
            LOG("ui: find filter off (%d rows)", v->list.count);
        } else findAsk();
        break;
    case ACT_EQ_PRESET:
        eqUsePreset(arg);
        g_eq_row = 1, g_eq_col = arg;
        break;
    case ACT_EQ_MODE:
        g_focus_list = true, g_set_sel = 0, g_set_col = arg;
        eqSlotStep(arg);
        break;
    case ACT_EQ_TOGGLE:
        if (g_screen == SCREEN_BROWSE) g_focus_list = true, g_set_sel = 0, g_set_col = g_eqm_cur;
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

// Move mode by touch, as in the web remote: the row follows the finger, the others slide out of
// its way, and letting go drops it where the gap is.
static void moveTouch(bool touching, int y)
{
    static bool down;
    static int sy;
    static float s0, edge_t;  // the list's scroll when the finger went down; time spent at an edge
    View *mv = g_move == MOVE_PL ? moveView() : NULL;
    if (g_move == MOVE_PL && !mv) return (void)(g_move = MOVE_NONE);
    float *scroll = g_move == MOVE_QUEUE ? &g_q_scroll_target : &mv->scroll_target;
    if (touching && !down) {
        down = true, sy = y;
        s0 = *scroll, edge_t = 0;
        g_mv_touch = true;
        g_mv_to = g_move_i;
        g_mv_lift = (float)g_move_i;
        return;
    }
    if (touching) {
        // Held near the top or bottom: the list scrolls, faster the deeper in and the longer held.
        int top = g_move == MOVE_QUEUE ? Q_TOP : LIST_TOP, bot = g_move == MOVE_QUEUE ? Q_BOTTOM : LIST_BOTTOM, zone = 90;
        float depth = y > bot - zone ? (float)(y - (bot - zone)) / zone : y < top + zone ? -(float)(top + zone - y) / zone : 0;
        if (depth > 1) depth = 1;
        if (depth < -1) depth = -1;
        int n = g_move == MOVE_QUEUE ? playerQueueItems(g_move_sec, 0, NULL, 0) : mv->list.count;
        int rh = g_move == MOVE_QUEUE ? Q_ROW : viewRowH(mv), cols = g_move == MOVE_QUEUE ? 1 : LIST_COLS;
        // Not past the ends of its own list (the queue's section): the row would be left behind
        // off screen while the view went on.
        float here = (float)g_move_i + ((float)(y - sy) + (*scroll - s0)) / (float)rh * (float)cols;
        if ((depth > 0 && here >= n - 1) || (depth < 0 && here <= 0)) depth = 0;
        if (depth != 0) {
            edge_t += 1.f / 60.f;
            float accel = 1.f + (edge_t > 2.f ? 2.f : edge_t) * 1.5f;  // up to 4x after 2 s
            *scroll += depth * (3.f + 15.f * fabsf(depth)) * accel;
            if (*scroll < 0) *scroll = 0;
            if (g_move == MOVE_QUEUE) g_q_scroll = g_q_scroll_target;  // (drawQueue keeps it in range)
            else clampScroll(mv), mv->scroll = mv->scroll_target;
        } else edge_t = 0;
        float p = (float)g_move_i + ((float)(y - sy) + (*scroll - s0)) / (float)rh * (float)cols;
        if (p < 0) p = 0;
        if (p > n - 1) p = (float)(n - 1);
        g_mv_lift = p;
        g_mv_to = (int)lroundf(p);
        return;
    }
    if (down) {
        down = false;
        g_mv_touch = false;
        int to = g_mv_to;
        while (g_move_i < to && moveStepRaw(1)) {}
        while (g_move_i > to && moveStepRaw(-1)) {}
        memset(g_mv_off, 0, sizeof g_mv_off);  // the others are already in their new places
        moveEnd(true);  // let go: dropped there
    }
}

static void handleTouch(void)
{
    HidTouchScreenState ts = {0};
    bool touching = hidGetTouchScreenStates(&ts, 1) && ts.count > 0;
    int x = 0, y = 0;
    if (!touching && harnessTouch(&x, &y)) touching = true;  // (the test harness)
    else if (touching) {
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
    if (g_move && !g_pop) {
        g_touch.down = false;
        moveTouch(touching, y);
        return;
    }
    View *v = (g_screen == SCREEN_BROWSE && g_view_count) ? &g_views[g_view_count - 1] : NULL;
    Touch *t = &g_touch;
    if (touching && !t->down) {
        const Hit *h = hitAt(x, y);
        *t = (Touch){true, x, y, x, y, false, h ? h->act : ACT_NONE, v ? v->scroll_target : 0, 0, y, h ? h->arg : 0};
        t->t0 = armGetSystemTick();
        g_touch_last = true;
        if (h) pressFeedback(h->act, h->arg);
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
        if (t->moved) g_press.at = 0;
        // Held still on a row or tile: it lights as if the cursor were on it, and stays lit (no flash
        // fading off) through the hold and its menu.
        if (!t->moved && !g_pop && armTicksToNs(armGetSystemTick() - t->t0) >= 120000000ull) {
            if (t->act == ACT_ITEM && v && t->arg >= 0 && t->arg < v->list.count && v->list.items[t->arg].kind != ITEM_HEADER) {
                if (v->sel != t->arg || !g_focus_list || g_focus_bar) {
                    v->sel = t->arg;
                    g_focus_list = true;
                    g_focus_bar = false;
                    g_head_sel = -1;
                    g_bio_sel = g_art_like = g_art_radio = false;
                }
                g_press.at = 0;
            } else if (t->act == ACT_Q_ITEM) {
                g_q_sel = t->arg;
                g_press.at = 0;
            }
        }
        if (!t->moved && !t->long_fired && !g_pop && (t->act == ACT_ITEM || t->act == ACT_Q_ITEM) &&
            armTicksToNs(armGetSystemTick() - t->t0) >= (u64)(HOLD_S * 1e9f)) {
            t->long_fired = true;
            if (t->act == ACT_ITEM && v && t->arg >= 0 && t->arg < v->list.count) {
                v->sel = t->arg;  // lit as if the cursor had landed on it
                g_focus_list = true;
                g_focus_bar = false;
                g_head_sel = -1;
                g_bio_sel = g_art_like = g_art_radio = false;
            }
            if (t->act == ACT_ITEM) popForItem(v, t->arg);
            else popForQueue(t->arg);
        }
        bool settings_drag = v && g_settings_page && !g_ctl_page;
        // A drag on a row of tiles: its first move says which way, sideways slides that row.
        if (t->moved && !t->axis && !t->long_fired && v && (t->act == ACT_LIST_AREA || t->act == ACT_ITEM)) {
            int s = abs(x - t->sx) > abs(y - t->sy) ? homeShelfAtY(v, t->sy) : -1;
            t->axis = s >= 0 ? 2 : 1;
            t->hshelf = s;
            t->hstart = s >= 0 ? g_home_x_target[s] : 0;
            t->last_x = x;
            t->hvel = 0;
            if (s >= 0) LOG("touch: sideways drag on row %d", s);
        }
        if (t->axis == 2 && !t->long_fired) {
            homeSetX(v, t->hshelf, t->hstart - (float)(x - t->sx));
            t->hvel = (float)(t->last_x - x);
            t->last_x = x;
            t->vel = 0;
        } else if (t->long_fired) {
        } else if (t->moved && g_screen == SCREEN_QUEUE) {
            g_q_scroll_target = t->start_scroll - (float)(y - t->sy);
            g_q_scroll = g_q_scroll_target;
        } else if (t->moved && settings_drag) {
            g_set_scroll_target = t->start_scroll - (float)(y - t->sy);
            if (g_set_scroll_target < 0) g_set_scroll_target = 0;
            if (g_set_scroll_target > settingScrollMax()) g_set_scroll_target = settingScrollMax();
            g_set_scroll = g_set_scroll_target;
            t->vel = (float)(t->last_y - y);  // a flick carries on, as in the lists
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
    if (v && t->axis == 2 && fabsf(t->hvel) > 0.5f && t->hshelf >= 0) {  // a flick keeps the row sliding
        homeSetX(v, t->hshelf, g_home_x_target[t->hshelf] + t->hvel);
        t->hvel *= 0.94f;
    }
    if (v && fabsf(t->vel) > 0.5f && g_settings_page) {  // the settings page keeps sliding too
        if (g_ctl_page) t->vel = 0;
        g_set_scroll_target += t->vel;
        if (g_set_scroll_target < 0) g_set_scroll_target = 0, t->vel = 0;
        if (g_set_scroll_target > settingScrollMax()) g_set_scroll_target = settingScrollMax(), t->vel = 0;
        g_set_scroll = g_set_scroll_target;
        t->vel *= 0.94f;
    } else if (v && fabsf(t->vel) > 0.5f) {
        v->scroll_target += t->vel;
        clampScroll(v);
        v->scroll = v->scroll_target;
        t->vel *= 0.94f;
    }
}

static void moveSelection(View *v, int delta)
{
    int n = albumTracks(v);  // (an album's rows have their own moves)
    if (!n) return;
    int s = v->sel + delta;
    if (s < 0) s = 0;
    if (s >= n) s = n - 1;
    v->sel = s;
    keepSelectionVisible(v);
}

// Up (-1) or Down (1) in a list, several rows at once when it has sped up; stays in its column.
static void moveRows(View *v, int dir, int cols)
{
    int n = albumTracks(v), row = v->sel / cols, last = (n - 1) / cols, step = g_rep_n;
    if (dir < 0 && step > row) step = row;
    if (dir > 0 && step > last - row) step = last - row;
    if (step > 0) moveSelection(v, dir * step * cols);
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

// How far into speeding up a hold of t seconds is: gently at first.
static float fastCurve(float t)
{
    float u = (t - FAST_WAIT) / FAST_RAMP;
    u = u < 0 ? 0 : u > 1 ? 1 : u;
    return u * u;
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
    if (g_screen != SCREEN_PLAYER && g_screen != SCREEN_LYRICS) g_full_link = -1;
    if (g_full_link >= 0) {  // on the title, artist or album: Left/Right between them, Down back
        PlayerStatus ps;
        playerStatus(&ps);
        // Two lines: the title above, artist · album below. Up/Down step a line (the timeline is
        // under the second), Left/Right go between artist and album.
        bool can[3] = {ps.track.album_id[0] != 0, ps.track.artist_id[0] != 0, ps.track.album_id[0] != 0};
        if ((down & HidNpadButton_AnyLeft) && g_full_link == 2 && can[1]) g_full_link = 1;
        if ((down & HidNpadButton_AnyRight) && g_full_link == 1 && can[2]) g_full_link = 2;
        if ((down & HidNpadButton_AnyUp) && g_full_link > 0 && can[0]) g_full_link = 0;
        if (down & HidNpadButton_AnyDown) {
            if (g_full_link == 0 && (can[1] || can[2])) g_full_link = can[1] ? 1 : 2;
            else g_full_link = -1, g_bar_sel = BAR_SEEK;
        } else if (down & HidNpadButton_A) doAction(ACT_FULL_LINK, g_full_link);
        else if (down & HidNpadButton_B) {
            g_full_link = -1;
            barFocus(false);
            doAction(ACT_CLOSE, 0);
        }
        return;
    }
    int n = barCount(), before = g_bar_sel;
    PlayerStatus now;
    playerStatus(&now);
    bool art = g_screen != SCREEN_PLAYER && g_screen != SCREEN_LYRICS && now.track.id[0];  // the bar shows a cover
    if (g_bar_sel == BAR_ART && !art) g_bar_sel = BAR_SEEK;
    if ((down & HidNpadButton_AnyLeft) && g_bar_sel == BAR_SEEK && art) g_bar_sel = BAR_ART;
    else if ((down & HidNpadButton_AnyLeft) && g_bar_sel > 0 && g_bar_sel != BAR_ART) g_bar_sel--;
    else if ((down & HidNpadButton_AnyLeft) && g_screen == SCREEN_BROWSE) {
        barFocus(false);
        g_focus_list = false;
        return;
    }
    if ((down & HidNpadButton_AnyRight) && g_bar_sel == BAR_ART) g_bar_sel = BAR_SEEK;
    else if ((down & HidNpadButton_AnyRight) && g_bar_sel < n - 1) g_bar_sel++;
    if (down & HidNpadButton_A) {
        if (g_bar_sel == BAR_SEEK) {
            PlayerStatus ps;
            playerStatus(&ps);
            if (ps.duration > 0) {
                pressFeedback(ACT_SEEK, 0);
                g_seek_grab = true;
                g_drag_seek = ps.position;
            }
        } else {
            static const int acts[] = {ACT_NONE, ACT_PREV, ACT_PLAYPAUSE, ACT_NEXT, ACT_SHUFFLE, ACT_REPEAT, ACT_LIKE,
                                       ACT_QUEUE_OPEN, ACT_LYRICS, ACT_VIS, ACT_OPEN_PLAYER};
            int sel = g_bar_sel;
            doAction(acts[sel], 0);
            if (sel == BAR_VIS || (sel == BAR_QUEUE && g_screen == SCREEN_QUEUE)) barFocus(false);
        }
    }
    if ((g_screen == SCREEN_PLAYER || g_screen == SCREEN_LYRICS) && (down & HidNpadButton_AnyUp) &&
        before == BAR_SEEK && g_bar_sel == BAR_SEEK) {  // Up from the timeline: onto the names
        PlayerStatus ps;
        playerStatus(&ps);
        g_full_link = ps.track.artist_id[0] ? 1 : ps.track.album_id[0] ? 2 : -1;  // the line above first
        if (g_full_link >= 0) return;
    }
    if (g_screen == SCREEN_PLAYER) {
        // Three rows: the position bar, Prev / Play / Next, then Shuffle .. Visualiser.
        // Up and Down move between them, onto the control nearest above or below.
        // Left and Right stay on a row: they don't wrap from Next on to Shuffle, or Prev to the bar.
        if ((before == BAR_NEXT && g_bar_sel == BAR_SHUFFLE) || (before == BAR_SHUFFLE && g_bar_sel == BAR_NEXT) ||
            (before == BAR_PREV && g_bar_sel == BAR_SEEK))
            g_bar_sel = before;
        bool row1 = g_bar_sel >= BAR_PREV && g_bar_sel <= BAR_NEXT;
        if (down & HidNpadButton_AnyUp) {
            if (row1) g_bar_sel = BAR_SEEK;
            else if (g_bar_sel != BAR_SEEK)
                g_bar_sel = g_bar_sel <= BAR_REPEAT ? BAR_PREV : g_bar_sel <= BAR_QUEUE ? BAR_PLAY : BAR_NEXT;
        } else if (down & HidNpadButton_AnyDown) {
            if (g_bar_sel == BAR_SEEK) g_bar_sel = BAR_PLAY;
            else if (row1) g_bar_sel = g_bar_sel == BAR_PREV ? BAR_REPEAT : g_bar_sel == BAR_PLAY ? BAR_LIKE : BAR_LYRICS;
        }
        if (down & HidNpadButton_B) {
            barFocus(false);
            doAction(ACT_CLOSE, 0);
        }
        return;
    }
    if (g_screen == SCREEN_LYRICS) {  // the timeline above one row of controls
        if ((before == BAR_PREV && g_bar_sel == BAR_SEEK)) g_bar_sel = before;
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

// Minus: the visualisers (the style used last; Left/Right change it there), then back.
static void cycleFullscreen(void)
{
    if (g_screen == SCREEN_VIS) doAction(ACT_CLOSE, 0);
    else doAction(ACT_VIS, 0);
}

// Full-screen page changes crossfade: the frame shown last is kept when the page changes and mixed
// over the new page for PAGE_FADE_S.
static float g_page_t = 1.f;
static u64 g_page_key;

static u64 pageKey(void)
{
    u64 k = 1469598103934665603ull ^ (u64)(g_screen + 1);
    if (g_screen == SCREEN_VIS) k = k * 1099511628211ull ^ (u64)(g_vis_style + 1);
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
    // At most a 30th of a second a frame: the first frame of a new page can be slow (a
    // visualiser setting up), and a long step there would skip most of the fade.
    g_page_t += fminf(g_dt, 1.f / 30);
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
    case SCREEN_LYRICS: drawLyrics(); break;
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
        {  // the sidebar and the bar are painted whole, so only the page itself is cleared
            static int side;
            if (side != SIDEBAR_W) gfxClear(C_BG);
            else gfxRect(SIDEBAR_W, 80, SCREEN_W - SIDEBAR_W, SCREEN_H - 80, C_BG);  // (the header above is filled after the list;
                                                                                     // tiles cut by the bar are drawn under it)
            drawBrowse();
            side = SIDEBAR_W;
        }
        drawNowPlaying();
        if (fadeTo(&g_sort_a, g_sort_menu && v) > 0.f && v) {
            g_hit_off = !g_sort_menu;
            drawSortMenu(v, g_sort_a);
            g_hit_off = false;
        }
        if (fadeTo(&g_filter_a, g_filter_menu) > 0.f) {
            g_hit_off = !g_filter_menu;
            drawFilterMenu(g_filter_a);
            g_hit_off = false;
        }
        if (fadeTo(&g_vpick_a, g_vpick) > 0.f) {
            g_hit_off = !g_vpick;
            drawVisPick(g_vpick_a);
            g_hit_off = false;
        }
        if (fadeTo(&g_qr_a, g_qr_pop) > 0.f) {
            g_hit_off = !g_qr_pop;
            drawQrPop(g_qr_a);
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

// ---------------------------------------------------------------- phone remote

// Runs what the phone remote asked for (remote.c), on the main loop, and tells it what's shown.
static void remoteRun(u64 now)
{
    static const char *const SCREENS[] = {"login", "browse", "player", "vis", "eq", "queue", "lyrics"};
    RemoteUi ui = {.screen = g_screen >= 0 && g_screen < 7 ? SCREENS[g_screen] : "",
                   .vis_style = g_vshuf_on ? VIS_SHUFFLE : g_vis_style,
                   .vis_lyrics = g_vis_lyrics,
                   .vis_shuf_min = g_vshuf_min,
                   .autoqueue = g_autoqueue,
                   .eq_on = g_eq_on,
                   .eq_preset = eqPresetIndex(),
                   .eq_out = g_eqm_cur == 2 ? "Headphones" : g_eqm_cur == 1 ? "Docked" : "Handheld"};
    for (int p = 0; p < eqPresetTotal() && p < REMOTE_EQ_MAX; p++)
        snprintf(ui.eq_names[ui.eq_count++], sizeof ui.eq_names[0], "%s", eqPresetName(p));
    if (g_ss_active) ui.screen = "screensaver";
    remoteSetUi(&ui);
    RemoteCmd c;
    for (int n = 0; n < 8 && remoteTake(&c); n++) {
        g_ss_last_input = now;  // the phone counts as someone using it (the loop's now: a later tick would wrap)
        if (g_ss_active) {
            g_ss_active = false;
            LOG("ui: screensaver off (phone)");
        }
        bool full = g_screen == SCREEN_PLAYER || g_screen == SCREEN_VIS || g_screen == SCREEN_LYRICS;
        g_defer_run = true;  // no waiting for a press flash: nothing was pressed here
        switch (c.op) {
        case RC_TOGGLE: playerToggle(); break;
        case RC_NEXT: playerNext(); break;
        case RC_PREV: playerPrev(); break;
        case RC_SEEK: playerSeek(c.t); break;
        case RC_SHUFFLE:
            if (c.a < 0 || (c.a != 0) != g_shuffle) doAction(ACT_SHUFFLE, 0);
            break;
        case RC_REPEAT:
            if (c.a < 0 || c.a > 2) doAction(ACT_REPEAT, 0);
            else g_repeat = c.a, playerSetRepeat(g_repeat), saveSettings();
            break;
        case RC_LIKE: doAction(ACT_LIKE, 0); break;
        case RC_LIKE_ITEM:
            likeToggle(&c.item);
            toast(tidalIsFav(c.item.kind, c.item.id) ? "Added to your collection" : "Removed from your collection");
            break;
        case RC_VIEW:
            if (g_screen == SCREEN_LOGIN) break;
            if (c.a == RV_PLAYER && g_screen != SCREEN_PLAYER) doAction(ACT_OPEN_PLAYER, 0);
            else if (c.a == RV_LYRICS && g_screen != SCREEN_LYRICS) doAction(ACT_LYRICS, 0);
            else if (c.a == RV_VIS && g_screen != SCREEN_VIS) doAction(ACT_VIS, 0), g_vis_quiet = true;
            else if (c.a == RV_CLOSE && full) {
                g_vis_via_player = g_lyr_via_player = false;  // straight back to browsing
                doAction(ACT_CLOSE, 0);
            }
            break;
        case RC_VIS_STYLE:
            if (g_screen == SCREEN_LOGIN || c.a < 0 || c.a > VIS_SHUFFLE) break;
            if (g_screen != SCREEN_VIS) doAction(ACT_VIS, 0);
            g_vis_quiet = true;
            g_vis_name_at = 0;
            if (c.a == VIS_SHUFFLE && g_vshuf_on) break;  // the phone's Shuffle chip only turns it on
            doAction(ACT_VIS_STYLE, c.a);
            g_vis_ui_until = g_vis_name_at = 0;  // picked on the phone: nothing over it on the TV (Luke)
            break;
        case RC_VIS_SHUF_MIN:
            for (int i = 0; i < VSHUF_MIN_COUNT; i++)
                if (VSHUF_MINUTES[i] == c.a) {
                    g_vshuf_min = c.a;
                    g_vshuf_t = 0;
                    saveSettings();
                    char msg[48];
                    if (c.a) snprintf(msg, sizeof msg, "Visualiser cycle: every %d min", c.a);
                    else snprintf(msg, sizeof msg, "Visualiser cycle: every song");
                    toast(msg);
                }
            break;
        case RC_VIS_LYRICS:
            g_vis_lyrics = c.a < 0 ? !g_vis_lyrics : c.a != 0;
            saveSettings();
            toast(g_vis_lyrics ? "Lyrics on visualisers: On" : "Lyrics on visualisers: Off");
            break;
        case RC_Q_JUMP: playerQueueJump(c.a, c.b); break;
        case RC_Q_REMOVE: playerQueueRemove(c.a, c.b); break;
        case RC_Q_MOVE: playerQueueMove(c.a, c.b, c.c < 0 ? -1 : 1); break;
        case RC_Q_NEXT: playerQueueNext(c.a, c.b, c.item.id); break;
        case RC_Q_CLEAR:
            playerQueueClear();
            toast("Queue cleared");
            break;
        case RC_PLAY_LIST:
            if (c.a >= 0 && (c.a != 0) != g_shuffle) {
                g_shuffle = c.a != 0;
                playerSetShuffle(g_shuffle);
                saveSettings();
            }
            playerPlayList(c.items, c.count, c.b);
            playerSetContextName(c.s);
            break;
        case RC_EQ:  // the equaliser of the output in use
            if (c.a >= 0 && c.a < eqPresetTotal()) {
                eqUsePreset(c.a);
                if (!c.a) g_eq_on = true, eqApply(), saveSettings();  // (Flat picked: on, as the others)
            } else if (c.a < 0) {
                g_eq_on = c.b != 0;
                eqApply();
                saveSettings();
            }
            break;
        case RC_ADD: {
            int added = playerQueueAdd(c.items, c.count, c.a != 0);
            char msg[256];
            if (c.count == 1) snprintf(msg, sizeof msg, "%s: %s", c.a ? "Playing next" : "Added to queue", c.items[0].title);
            else snprintf(msg, sizeof msg, "%s: %d tracks", c.a ? "Playing next" : "Added to queue", added);
            toast(msg);
            break;
        }
        }
        g_defer_run = false;
        LOG("remote: did %d", (int)c.op);
        free(c.items);
    }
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

// The right stick never moves the cursor: it only scrolls. The panel the cursor is on wins
// (the artist's bio), else the scrolling area that has the focus.
static void rightStickScroll(PadState *pad)
{
    HidAnalogStickState r = padGetStickPos(pad, 1);
    float y = r.y / 32767.f, a = fabsf(y);
    static float pushed;  // seconds pushed well over the same way: it speeds up, as a held button does
    static bool was_up;
    if (a < 0.6f || (y > 0) != was_up) pushed = 0;
    else pushed += g_dt;
    was_up = y > 0;
    if (a < 0.2f) return;
    a = (a - 0.2f) / 0.8f;
    bool lists = g_screen == SCREEN_QUEUE || (g_screen == SCREEN_BROWSE && !g_settings_page);
    float d = -copysignf((150.f + 2200.f * a * a) * (1 + 2 * (lists ? fastCurve(pushed) : 0)), y) * g_dt;  // up scrolls up
    if (g_screen == SCREEN_QUEUE) {
        g_q_scroll_target += d;  // the queue clamps it as it draws
        return;
    }
    if (g_screen != SCREEN_BROWSE || !g_focus_list || g_focus_bar || g_pop || g_kbd || !g_view_count) return;
    if (g_settings_page) {
        if (g_ctl_page) return;
        g_set_scroll_target += d;
        if (g_set_scroll_target < 0) g_set_scroll_target = 0;
        if (g_set_scroll_target > settingScrollMax()) g_set_scroll_target = settingScrollMax();
        return;
    }
    View *v = &g_views[g_view_count - 1];
    // Text that scrolls itself waits a moment after the stick lets go.
    if (v->job == JOB_ARTIST && g_bio_pop) g_biop_scroll_target += d, g_auto_hold = 3.f;  // clamped as it draws
    else if (v->job == JOB_ARTIST && g_bio_sel) g_bio_scroll_target += d, g_auto_hold = 3.f;
    else if (v->job == JOB_TEXT || (v->job == JOB_ALBUM && g_alb_credits)) g_tp_scroll_target += d, g_auto_hold = 3.f;
    else {
        v->scroll_target += d;
        clampScroll(v);
    }
}

// ---------------------------------------------------------------- Self-update
// As in SW2SNES: Settings > Updates checks Rodpad/SW2Tide's newest GitHub release and asks before
// downloading; "at start" checks quietly once the app is up and offers each new version once.
// The download replaces this NRO (the old one is kept as .old until the next start) and the app
// restarts into it through hbmenu.
enum { UPDUI_NONE, UPDUI_PROGRESS, UPDUI_ASK, UPDUI_MSG };
static int g_upd_ui, g_upd_sel;
static float g_upd_a;
static char g_upd_text[3][120], g_upd_yes[24], g_upd_no[24];
static bool g_upd_quiet, g_upd_restart;
static u64 g_upd_next;  // the next periodic check (start, back from sleep, every 30 minutes)
static char g_upd_announced[32];  // the last version offered by the check at start
#define UPD_PREFS APP_DIR "/update.txt"

static void updLoadPrefs(void)
{
    FILE *f = fopen(UPD_PREFS, "r");
    if (!f) return;
    char line[96], v[64];
    int n;
    while (fgets(line, sizeof line, f)) {
        (void)n;  // ("auto": the switch is gone; checks are always on)
        if (sscanf(line, "announced %63s", v) == 1) snprintf(g_upd_announced, sizeof g_upd_announced, "%s", v);
    }
    fclose(f);
}
static void updSavePrefs(void)
{
    FILE *f = fopen(UPD_PREFS, "w");
    if (!f) return;
    fprintf(f, "auto %d\nannounced %s\n", g_upd_auto ? 1 : 0, g_upd_announced[0] ? g_upd_announced : "-");
    fclose(f);
}

static const char *updRowLabel(void)
{
    static char s[32];
    UpdStatus u = updStatus();
    if (u.phase == UPD_CHECKING && !g_upd_quiet) return "Checking...";
    if (u.phase == UPD_DOWNLOADING) {
        if (u.size) snprintf(s, sizeof s, "Downloading %d%%", (int)(u.got * 100 / u.size));
        else snprintf(s, sizeof s, "Downloading...");
        return s;
    }
    return g_upd_avail[0] ? "Update" : "Check now";
}

// A box with up to three lines and one or two buttons (yes/no), or just progress.
static void updShow(int ui, const char *l0, const char *l1, const char *l2, const char *yes, const char *no)
{
    g_upd_ui = ui;
    snprintf(g_upd_text[0], sizeof g_upd_text[0], "%s", l0 ? l0 : "");
    snprintf(g_upd_text[1], sizeof g_upd_text[1], "%s", l1 ? l1 : "");
    snprintf(g_upd_text[2], sizeof g_upd_text[2], "%s", l2 ? l2 : "");
    snprintf(g_upd_yes, sizeof g_upd_yes, "%s", yes ? yes : "");
    snprintf(g_upd_no, sizeof g_upd_no, "%s", no ? no : "");
    g_upd_sel = 0;
}

static bool updNetUp(void)
{
    NifmInternetConnectionType type;
    u32 strength = 0;
    NifmInternetConnectionStatus status;
    return R_SUCCEEDED(nifmGetInternetConnectionStatus(&type, &strength, &status)) &&
           status == NifmInternetConnectionStatus_Connected;
}

static void updManualCheck(void)
{
    UpdPhase p = updStatus().phase;
    if (p == UPD_DOWNLOADING) {  // one already going: show its progress again
        g_upd_ui = UPDUI_PROGRESS;
        return;
    }
    if (p == UPD_CHECKING && g_upd_quiet) {  // the check at start is still out: show it instead
        g_upd_quiet = false;
        updShow(UPDUI_PROGRESS, NULL, NULL, NULL, NULL, NULL);
        return;
    }
    if (updCheck()) {
        g_upd_quiet = false;
        updShow(UPDUI_PROGRESS, NULL, NULL, NULL, NULL, NULL);
        LOG("update: checking (running %s)", APP_VERSION);
    }
}

static void updAction(int act, int arg)
{
    if (act == ACT_UPDATE) {
        g_focus_list = true;
        g_set_sel = SET_ROW_UPDATE;
        g_set_col = arg;
        if (arg == 1) {
            g_upd_auto = !g_upd_auto;
            updSavePrefs();
            LOG("ui: check for updates at start %s", g_upd_auto ? "on" : "off");
        } else if (g_upd_avail[0] && updStatus().phase == UPD_IDLE && updDownload()) {
            g_upd_ui = UPDUI_PROGRESS;  // Update: straight to the download
            LOG("update: downloading %s", g_upd_avail);
        } else updManualCheck();
    } else if (act == ACT_UPD_PICK) {
        if (g_upd_ui == UPDUI_ASK && arg == 0) {
            if (updDownload()) {
                g_upd_ui = UPDUI_PROGRESS;
                LOG("update: downloading %s", updStatus().latest);
            } else g_upd_ui = UPDUI_NONE, updReset();
        } else {
            g_upd_ui = UPDUI_NONE;
            updReset();
        }
    } else if (act == ACT_UPD_CANCEL) {
        if (g_upd_ui == UPDUI_PROGRESS) {
            updAbort();
            g_upd_ui = UPDUI_NONE;
            toast("Update cancelled");
        } else {
            g_upd_ui = UPDUI_NONE;
            updReset();
        }
    }
}

// Installing replaces this app's file and restarts it through hbmenu.
static void updInstallNow(void)
{
    char err[160];
    saveSettings();
    updStop();
    romfsExit();  // romfs holds the running file open (the fonts are already in memory)
    if (!updInstall(err, sizeof err)) {
        romfsInit();
        LOG("update: install failed: %s", err);
        updReset();
        updShow(UPDUI_MSG, "The update could not be installed:", err, "Your current version is unchanged.", NULL, "OK");
        return;
    }
    LOG("update: installed %s over %s", updStatus().latest, updSelfPath());
    g_upd_restart = true;
    g_quit = true;
}

// Answers the updater's results with questions. The check at start waits until the app is up
// (signed in, nothing else open), and says nothing unless there is a version it hasn't offered.
static void updPoll(void)
{
    u64 now = armGetSystemTick();
    // Back from sleep (frames stop while the console sleeps): checks again once the network is back.
    static u64 last_frame;
    static int net_tries;
    if (last_frame && now - last_frame > armNsToTicks(10ull * 1000000000ull)) {
        g_upd_next = now + armNsToTicks(5ull * 1000000000ull);
        net_tries = 6;
        LOG("update: back from sleep");
    }
    last_frame = now;
    if (g_upd_auto && now >= g_upd_next && g_screen != SCREEN_LOGIN && !g_kbd && !g_pop && !g_pick && g_frame > 180) {
        g_upd_next = now + armNsToTicks(30ull * 60 * 1000000000ull);
        if (!updNetUp() && net_tries > 0) {  // the network can take a while after sleep: tries again in 5 s
            net_tries--;
            g_upd_next = now + armNsToTicks(5ull * 1000000000ull);
        } else if (updNetUp() && updStatus().phase == UPD_IDLE && g_upd_ui == UPDUI_NONE && updCheck()) {
            g_upd_quiet = true;
            LOG("update: quiet check (running %s)", APP_VERSION);
        }
    }
    static UpdPhase shown = UPD_IDLE;
    UpdStatus u = updStatus();
    if (u.phase == shown) return;
    if (g_screen == SCREEN_LOGIN || g_kbd || g_pop || g_pick) return;  // waits for those to close
    shown = u.phase;
    char have[40], latest[40], mb[24], l0[120], l1[120];
    updFriendly(APP_VERSION, have, sizeof have);
    updFriendly(u.latest, latest, sizeof latest);
    snprintf(mb, sizeof mb, "%d MB", (int)((u.size + 524288) / 1048576));
    if (g_upd_quiet) {
        if (u.phase == UPD_CHECKING) return;
        g_upd_quiet = false;
        if (u.phase == UPD_CHECKED) g_upd_known = true;
        if (u.phase == UPD_CHECKED) snprintf(g_upd_avail, sizeof g_upd_avail, "%s", u.compare > 0 && u.has_asset ? u.latest : "");
        if (u.phase == UPD_CHECKED && u.compare > 0 && u.has_asset && strcmp(u.latest, g_upd_announced) != 0 &&
            g_upd_ui == UPDUI_NONE) {
            snprintf(g_upd_announced, sizeof g_upd_announced, "%s", u.latest);
            updSavePrefs();
            LOG("update: offered %s at start (running %s)", u.latest, APP_VERSION);
            snprintf(l0, sizeof l0, "SW2Tide %s is available (you have %s).", latest, have);
            snprintf(l1, sizeof l1, "Download it now? It is %s.", mb);
            updShow(UPDUI_ASK, l0, l1, NULL, "Download", "Not now");
        } else {
            if (u.phase == UPD_FAILED) LOG("update: quiet check: %s", u.message);
            else if (u.phase == UPD_CHECKED) LOG("update: quiet check: newest %s (running %s)", u.latest, APP_VERSION);
            updReset();
            shown = UPD_IDLE;
        }
        return;
    }
    if (u.phase == UPD_FAILED) {
        LOG("update: %s", u.message);
        updShow(UPDUI_MSG, "Update", u.message, NULL, NULL, "OK");
    } else if (u.phase == UPD_CHECKED) {
        LOG("update: newest %s (running %s)", u.latest, APP_VERSION);
        g_upd_known = true;
        snprintf(g_upd_avail, sizeof g_upd_avail, "%s", u.compare > 0 && u.has_asset ? u.latest : "");
        if (u.compare == 0) {
            snprintf(l0, sizeof l0, "SW2Tide %s is the newest version.", have);
            updShow(UPDUI_MSG, "No update available", l0, NULL, NULL, "OK");
        } else if (!u.has_asset) {
            snprintf(l0, sizeof l0, "Version %s has no download for this app yet.", latest);
            updShow(UPDUI_MSG, l0, "Try again later.", NULL, NULL, "OK");
        } else if (u.compare > 0) {
            snprintf(l0, sizeof l0, "Version %s is available (you have %s).", latest, have);
            snprintf(l1, sizeof l1, "Download it now? It is %s.", mb);
            updShow(UPDUI_ASK, l0, l1, NULL, "Download", "Not now");
        } else {
            snprintf(l0, sizeof l0, "The newest release is %s, older than yours (%s).", latest, have);
            snprintf(l1, sizeof l1, "Install %s instead? It is %s.", latest, mb);
            updShow(UPDUI_ASK, l0, l1, NULL, "Install", "Keep mine");
            g_upd_sel = 1;  // keeping yours is the default here
        }
    } else if (u.phase == UPD_DOWNLOADED) {  // installs at once
        LOG("update: %s downloaded", u.latest);
        updInstallNow();
    } else if (u.phase == UPD_IDLE) shown = UPD_IDLE;
}

// The update's box: progress (checking, then the download's bar), a question or a message.
static void drawUpdate(float a)
{
    UpdStatus u = updStatus();
    int lines = 0;
    for (int i = 0; i < 3; i++) lines += g_upd_text[i][0] != 0;
    int w = 760, h = g_upd_ui == UPDUI_PROGRESS ? 250 : 130 + lines * 40, x = (SCREEN_W - w) / 2,
        y = (SCREEN_H - h) / 2 - 20;
    gfxRectAlpha(0, 0, SCREEN_W, SCREEN_H, RGB(0, 0, 0), (int)(170 * a));
    hit(0, 0, SCREEN_W, SCREEN_H, ACT_NONE, 0);  // what's behind takes no taps
    if (a < 1.f) gfxLayerBegin(x - 2, y - 2, w + 4, h + 4);
    gfxRoundRect(x - 2, y - 2, w + 4, h + 4, 18, C_SEL);
    gfxRoundRect(x, y, w, h, 16, C_PANEL);
    if (g_upd_ui == UPDUI_PROGRESS) {
        bool dl = u.phase == UPD_DOWNLOADING || u.phase == UPD_DOWNLOADED;
        char title[80], lv[40];
        updFriendly(u.latest, lv, sizeof lv);
        if (u.phase == UPD_DOWNLOADED) snprintf(title, sizeof title, "Installing %s...", lv);
        else if (dl) snprintf(title, sizeof title, "Downloading SW2Tide %s", lv);
        else snprintf(title, sizeof title, "Checking for updates...");
        gfxTextFit(x + 30, y + 28, 26, FONT_BOLD, C_TEXT, title, w - 60);
        int bx = x + 30, by = y + 96, bw = w - 60, bh = 26;
        gfxRoundRect(bx, by, bw, bh, bh / 2, C_BG);
        if (dl && u.size) {
            float f = fminf(1.f, (float)u.got / (float)u.size);
            if (f > 0) gfxRoundRect(bx, by, (int)fmaxf((float)bh, bw * f), bh, bh / 2, C_ACCENT);
            char info[64];
            snprintf(info, sizeof info, "%.1f of %.1f MB  (%d%%)", u.got / 1048576.0, u.size / 1048576.0, (int)(f * 100));
            gfxText(bx, by + bh + 12, 18, FONT_REGULAR, C_DIM, info);
        }
        if (u.phase != UPD_DOWNLOADED) {
            int pw = 160, py = y + h - 70;
            drawPillButton(x + w - 30 - pw, py, pw, 48, "B  Cancel", true, false, false, ACT_UPD_CANCEL, 0);
        }
    } else {
        int ty = y + 30;
        for (int i = 0; i < 3; i++) {
            if (!g_upd_text[i][0]) continue;
            gfxTextFit(x + 30, ty, i == 0 ? 22 : 20, i == 0 ? FONT_BOLD : FONT_REGULAR, i == 0 ? C_TEXT : C_DIM,
                       g_upd_text[i], w - 60);
            ty += 40;
        }
        int pw = 180, py = y + h - 76, gap = 16;
        if (g_upd_yes[0]) {
            drawPillButton(x + w - 30 - 2 * pw - gap, py, pw, 48, g_upd_yes, g_upd_sel == 0, true, false, ACT_UPD_PICK, 0);
            drawPillButton(x + w - 30 - pw, py, pw, 48, g_upd_no, g_upd_sel == 1, false, false, ACT_UPD_PICK, 1);
        } else {
            drawPillButton(x + w - 30 - pw, py, pw, 48, g_upd_no, true, false, false, ACT_UPD_PICK, 1);
        }
    }
    if (a < 1.f) gfxLayerEnd((int)(a * 255));
}

int main(int argc, char **argv)
{
    updConfigure("Rodpad/SW2Tide", "sw2tide.nro", APP_VERSION,
                 argc > 0 && argv[0] && argv[0][0] ? argv[0] : APP_DIR "/sw2tide.nro");
    updCleanup();  // a previous update's old file
    romfsInit();
    initSockets();
    nifmInitialize(NifmServiceType_User);
    harnessInit(VERSION_STRING);
    netInit();
    // The background player (plugin/) lets go of audio and the phone port while we run,
    // and is kept at this app's version.
    g_bg_on = bgInstalled();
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
    lyricsInit();
    // The background player, when installed, plays for us: the app is its screen, and the music
    // never stops as the app opens or closes (Luke, 17 Dec). An older one hands over instead.
    bool handed = false, linked = false;
    if (bgInstalled()) {
        if (bgSync(VERSION_STRING) > 0) {  // a new core: it reloads, then answers the link
            for (int i = 0; i < 16 && !(linked = linkConnect()); i++) svcSleepThread(250000000ULL);  // (a black screen meanwhile: keep it short)
        } else {
            linked = linkConnect();
        }
        if (!linked) handed = bgHandOver();  // as late as possible: the music stops here until the app plays it
    }
    bool audio_ok = playerInit();
    playerProbeAudio();
    bool signed_in = tidalInit();
    artInit();
    LOG("init: gfx %d audio %d signed_in %d lossless %d ip %s", gfx_ok, audio_ok, signed_in, tidalIsLossless(),
        harnessAddress());
    useBestQuality();
    for (int i = 0; i < VIS_STYLES; i++) g_vis_pick_names[i] = VIS_STYLE_NAMES[i];
    g_vis_pick_names[VIS_SHUFFLE] = "Cycle";  // not "Shuffle": that is playback shuffle (Luke)
    remoteSetVisNames(g_vis_pick_names, VIS_STYLES + 1);
    remoteSetRoute(appRoute);
    remoteInit();
    updLoadPrefs();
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
    mutexInit(&g_col_lock);
    collageLoad();
    g_col_run = true;
    g_col_prime = true;
    threadCreate(&g_col_thread, collageMain, NULL, NULL, 0x40000, 0x2C, -2);
    threadStart(&g_col_thread);
    if (signed_in) {
        DoJob j = {.kind = DO_FAV_LOAD};
        doPost(&j);
    }

    bool login_waiting = false;
    int login_result = 0;
    u64 next_poll = 0;
    if (signed_in) {
        g_screen = SCREEN_BROWSE;
        openView("Home", JOB_HOME, "0", true);
        char rp[96];
        resumePath(rp, sizeof rp, tidalUserId());
        playerRestore(rp);
        if (remove(APP_DIR "/app-resume") == 0 && handed && !linked) playerToggle();  // a stale flag (crash) is just removed  // the background player was playing: carry on
    } else {
        submit(JOB_LOGIN_START, NULL, -1);
        login_waiting = true;
    }

    u64 prev = 0, repeat_at = 0;
    while (appletMainLoop() && !harnessQuitRequested()) {
        if (linked) linkTick();
        // Once, a few seconds in: kaiHEN is there but not our background player: offer it.
        static bool bg_offer_done;
        if (!bg_offer_done && g_screen == SCREEN_BROWSE && !g_pop && !g_settings_page && armTicksToNs(armGetSystemTick()) > 0) {
            static u64 seen;
            if (!seen) seen = armGetSystemTick();
            if (armTicksToNs(armGetSystemTick() - seen) > 3000000000ULL) {
                bg_offer_done = true;
                struct stat st;
                if (!g_bg_on && stat("sdmc:/kaihen", &st) == 0 && stat(BG_ASKED_FILE, &st) != 0) {
                    FILE *f = fopen(BG_ASKED_FILE, "w");  // asked: never again, whatever the answer
                    if (f) fclose(f);
                    Item it = {0};
                    snprintf(it.title, sizeof it.title, "Install the background plugin?");
                    popOpen(POP_CONFIRM, &it);
                    g_confirm_bg = true;
                    g_pop_sel = 0;
                    LOG("ui: offered the background player");
                }
            }
        }
        themeFrame();
        {  // The playing track's cover: the Album art theme's colour; and the next track's cover, loaded early.
            PlayerStatus tps;
            playerStatus(&tps);
            Art ta;
            if (themeGet() == THEME_ALBUM && tps.track.cover[0] && artLarge(tps.track.cover, &ta)) themeSetArt(ta.vivid);
            static char peeked[64];
            static u64 peek_frame;
            if (tps.track.id[0] && (strcmp(peeked, tps.track.id) != 0 || g_frame - peek_frame > 120)) {
                snprintf(peeked, sizeof peeked, "%s", tps.track.id);
                peek_frame = g_frame;
                Item nx;
                if (playerPeekNext(&nx) && nx.cover[0]) artLargeNext(nx.cover), artPrefetch(nx.cover, 75);
            }
        }
        gfxSetPanelNoise(0, C_PANEL, 72);  // 6 levels +20% (Luke)  // panels get a subtle grain, chosen rows and pills too
        gfxSetPanelNoise(1, C_ACCENT_DARK, 72);
        gfxSetPanelNoise(2, C_SEL, 0);  // no grain on buttons or the sidebar's cursor (Luke, 17 Dec)
        g_frame++;
        padUpdate(&pad);
        artFrame();
        u64 held = (padGetButtons(&pad) & ~(u64)(HidNpadButton_StickRUp | HidNpadButton_StickRDown |
                                                  HidNpadButton_StickRLeft | HidNpadButton_StickRRight)) |
                   harnessHeldButtons();
        rightStickScroll(&pad);
        u64 down = held & ~prev;
        u64 fresh = down;
        if (down) g_touch_last = false;
        u64 now = armGetSystemTick();
        {
            static u64 last;
            g_dt = last ? fminf(0.1f, armTicksToNs(now - last) / 1e9f) : 0.016f;
            last = now;
        }
        u64 rep_mask = HidNpadButton_AnyUp | HidNpadButton_AnyDown | HidNpadButton_AnyLeft | HidNpadButton_AnyRight;
        static u64 held_since;
        static float owed;  // rows due but not yet stepped
        g_rep_n = 1;
        if (down & rep_mask) repeat_at = now + armNsToTicks(380000000ull), held_since = now, owed = 0, g_fast = 0;
        else if (!(held & rep_mask)) g_fast = 0;
        else if (now >= repeat_at) {
            bool can = g_fast_frame + 1 == g_frame && (held & (HidNpadButton_AnyUp | HidNpadButton_AnyDown));
            g_fast = can ? fastCurve(armTicksToNs(now - held_since) / 1e9f) : 0;
            if (g_fast > 0) {
                owed += (14.3f + (FAST_MAX - 14.3f) * g_fast) * g_dt;
                if (owed >= 1) {
                    g_rep_n = (int)owed;
                    owed -= (float)g_rep_n;
                    down |= held & rep_mask;
                }
            } else {
                down |= held & rep_mask;
                repeat_at = now + armNsToTicks(70000000ull);
            }
        }
        prev = held;

        remoteRun(now);
        // Screensaver: starts after g_ss_min minutes with no buttons, stick or touch; the input
        // that wakes it is swallowed (buttons until let go, a touch until lifted).
        bool skip_touch = false;
        {
            static u64 swallow;
            static bool swallow_touch;
            HidTouchScreenState sst = {0};
            bool touching = hidGetTouchScreenStates(&sst, 1) && sst.count > 0;
            if (!g_ss_last_input || held || touching) g_ss_last_input = now;
            sleepTimerTick(now);
            if (g_ss_active) {
                if (held || touching || !g_ss_on) {
                    g_ss_active = false;
                    swallow = held;
                    swallow_touch = touching;
                    g_hold_at = 0;
                    LOG("ui: screensaver off");
                } else {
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
            if (g_ss_on && g_screen != SCREEN_LOGIN && g_screen != SCREEN_VIS && !g_kbd &&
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
                if (!g_vis_quiet) g_vis_name_at = armGetSystemTick();  // say which one it is, and that it can change
            }
            g_vis_quiet = false;
            last_screen = g_screen;
            if (g_screen != SCREEN_VIS) gfxSetLowRes(false);
            if (g_screen != SCREEN_PLAYER && g_screen != SCREEN_LYRICS) gfxSnapshotDrop();
        }
        if (gfxDisplayPoll() && g_screen == SCREEN_VIS) g_vis_fresh = true;  // docked, undocked or the TV changed
        eqModeCheck();

        mutexLock(&g_job_lock);
        if (g_partial_count) {
            int vi = g_partial_view;
            if (vi >= 0 && vi < g_view_count && g_views[vi].seq == g_partial_seq) {
                View *v = &g_views[vi];
                View *fv = findSuspend();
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
                findResume(fv);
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
                if (v->sel >= 0 && v->sel < v->list.count) snprintf(sel_id, sizeof sel_id, "%s", v->list.items[v->sel].id);
                bool refind = findRestore(v);  // filtered: the new list is filtered again below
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
                for (int i = 0; v->want[0] && i < v->list.count; i++)
                    if (v->list.items[i].kind == ITEM_TRACK && strcmp(v->list.items[i].id, v->want) == 0) v->sel = i;
                v->want[0] = 0;
                if (refind && !findApply(v)) g_find[0] = 0;
                LOG("ui: %s: %d items%s%s", v->title, v->list.count, v->list.error[0] ? " - " : "", v->list.error);
                if (v->autoplay && v->list.count) {
                    v->autoplay = false;
                    playerPlayList(v->list.items, v->list.count, 0);
                    playerSetContextName(v->title);
                } else if (v->autoplay) {
                    v->autoplay = false;
                    toast(strncmp(v->arg, "a:", 2) ? "No radio for this track" : "No radio for this artist");
                }
            }
        }
        TidalLogin login = g_login;
        mutexUnlock(&g_job_lock);

        artistPoll();
        {  // Home's "New from artists you like" row, when it has just been worked out (tidal.c)
            static unsigned nr_seen;
            unsigned nv = tidalNewForYouVersion();
            View *hv = g_view_count ? &g_views[0] : NULL;
            if (nv != nr_seen && hv && hv->job == JOB_HOME && !strcmp(hv->arg, "0") && !hv->loading && hv->list.count) {
                nr_seen = nv;
                ItemList row;
                int old = -1, old_n = 0, at = 1;
                for (int i = 0; i < hv->list.count; i++)
                    if (hv->list.items[i].kind == ITEM_HEADER && !strcmp(hv->list.items[i].id, "nr-mine")) old = i;
                for (int i = old + 1; old >= 0 && i < hv->list.count && hv->list.items[i].kind != ITEM_HEADER; i++) old_n++;
                // Only a row that isn't there yet goes in (one that is there stays until Home is opened again).
                if (old < 0 && tidalNewForYouRow(&row)) {
                    while (at < hv->list.count && hv->list.items[at].kind != ITEM_HEADER) at++;
                    Item *grown = realloc(hv->list.items, sizeof(Item) * (size_t)(hv->list.count + row.count));
                    if (grown) {
                        hv->list.items = grown;
                        memmove(grown + at + row.count, grown + at, sizeof(Item) * (size_t)(hv->list.count - at));
                        memcpy(grown + at, row.items, sizeof(Item) * (size_t)row.count);
                        hv->list.count += row.count;
                        hv->list.total = hv->list.count;
                        for (int i = 0; i < hv->list.count; i++) grown[i].order = i;
                        if (hv->sel >= at) hv->sel += row.count;
                        LOG("ui: home gets its new-releases row (%d albums)", row.count - 1);
                    }
                    itemListFree(&row);
                }
                (void)old_n;
            }
        }
        if (g_rx_switch) {  // the phone page picked a remembered account
            g_acct_n = tidalAccounts(g_accts, 6);
            g_settings_page = false;
            g_pop = POP_NONE;
            switchAccount(g_rx_switch, true);
            g_rx_switch = 0;
        }
        if ((g_screen == SCREEN_LOGIN && signed_in && login_result == 1) || (g_acct_switched && tidalSignedIn())) {
            g_acct_switched = false;
            login_result = 0;
            g_login_from_settings = false;
            if (g_settings_user != tidalUserId()) {
                char rp[96];  // the last user's saved queue isn't theirs to come back to
                resumePath(rp, sizeof rp, g_settings_user);
                remove(rp);
                playerResetAccount();
                loadSettings();
                historyClear();
                g_recent_at = 0;
                g_profile_done = false;
                g_profile_name[0] = 0;
                free(g_avatar);
                g_avatar = NULL;
                tidalClearFavorites();
                itemListFree(&g_mypl);
                g_mypl_state = 0;
                g_do_msg[0] = 0;
                g_toast_until = 0;
                g_qadd_seq = 0;
                g_focus_bar = g_seek_grab = false;
                g_focus_list = false;
            }
            g_screen = SCREEN_BROWSE;
            g_menu = MENU_HOME;
            openView("Home", JOB_HOME, "0", true);
            g_col_prime = true;  // the genre and mood collages, for this account's country
            DoJob j = {.kind = DO_FAV_LOAD};
            doPost(&j);
        }

        mutexLock(&g_do_lock);
        if (g_do_msg[0]) {
            toast(g_do_msg);
            g_do_msg[0] = 0;
        }
        mutexUnlock(&g_do_lock);

        if (!g_kbd && (down & HidNpadButton_ZR) && !(bindAll() & HidNpadButton_ZR) && undoShowing()) {
            undoRun();
            down &= ~(u64)HidNpadButton_ZR;
            fresh &= ~(u64)HidNpadButton_ZR;
        }
        if (g_undo && !undoShowing()) g_undo = UNDO_NONE;

        g_hit_count = 0;
        if (g_kbd) {
            if (down & HidNpadButton_AnyLeft) kbdMove(-1, 0);
            if (down & HidNpadButton_AnyRight) kbdMove(1, 0);
            if (down & HidNpadButton_AnyUp) kbdMove(0, -1);
            if (down & HidNpadButton_AnyDown) kbdMove(0, 1);
            if (down & HidNpadButton_A) doAction(ACT_KEY, g_kbd_sel);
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
        if (g_upd_ui) {  // the update's box takes the buttons
            if (g_upd_ui == UPDUI_PROGRESS) {
                if (down & HidNpadButton_B) doAction(ACT_UPD_CANCEL, 0);
            } else {
                if ((down & HidNpadButton_AnyLeft) && g_upd_yes[0]) g_upd_sel = 0;
                if ((down & HidNpadButton_AnyRight) && g_upd_yes[0]) g_upd_sel = 1;
                if (fresh & HidNpadButton_A) doAction(ACT_UPD_PICK, g_upd_yes[0] ? g_upd_sel : 1);
                else if (down & HidNpadButton_B) doAction(ACT_UPD_PICK, 1);
            }
            down = fresh = 0;
            g_hold_at = 0;
        }
        if (g_pop) {
            int n = popRows();
            if ((down & HidNpadButton_AnyUp) && g_pop_sel > 0) g_pop_sel--;
            if ((down & HidNpadButton_AnyDown) && g_pop_sel < n - 1) g_pop_sel++;
            if (fresh & HidNpadButton_A) doAction(ACT_POP_PICK, g_pop_sel);
            else if (down & HidNpadButton_B) g_pop = POP_NONE;
            down = fresh = 0;  // the screen underneath gets no buttons
            g_hold_at = 0;
        }
        moveFollow();
        if (g_move) {  // a picked-up track takes the buttons
            if (down & HidNpadButton_AnyUp) moveStep(-1);
            if (down & HidNpadButton_AnyDown) moveStep(1);
            if (fresh & HidNpadButton_A) moveEnd(true);
            else if (down & HidNpadButton_B) moveEnd(false);
            down = fresh = 0;
            g_hold_at = 0;
        }
        if (g_pick) {
            int n = pickRows();
            if ((down & HidNpadButton_AnyUp) && g_pick_sel > 0) g_pick_sel--;
            if ((down & HidNpadButton_AnyDown) && g_pick_sel < n - 1) g_pick_sel++;
            if (fresh & HidNpadButton_A) doAction(ACT_PICK_ROW, g_pick_sel);
            else if (down & HidNpadButton_B) g_pick = false;
            down = fresh = 0;
            g_hold_at = 0;
        }
        if (g_vpick || g_qr_pop) {  // Settings' two pop-ups take the buttons
            if (!(g_screen == SCREEN_BROWSE && g_settings_page)) doAction(ACT_VPICK_CLOSE, 0), g_qr_pop = false;
            else if (g_qr_pop) {
                if (fresh & (HidNpadButton_A | HidNpadButton_B)) g_qr_pop = false;
            } else {
                int c = g_vpick_sel / VPICK_ROWS, r = g_vpick_sel % VPICK_ROWS;
                if ((down & HidNpadButton_AnyUp) && r > 0) g_vpick_sel--;
                if ((down & HidNpadButton_AnyDown) && r < VPICK_ROWS - 1 && g_vpick_sel + 1 < VIS_STYLES) g_vpick_sel++;
                if ((down & HidNpadButton_AnyLeft) && c > 0) g_vpick_sel -= VPICK_ROWS;
                if ((down & HidNpadButton_AnyRight) && g_vpick_sel + VPICK_ROWS < VIS_STYLES) g_vpick_sel += VPICK_ROWS;
                if (fresh & HidNpadButton_A) doAction(ACT_VPICK, g_vpick_sel);
                else if (down & HidNpadButton_B) doAction(ACT_VPICK_CLOSE, 0);
            }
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
            if (down & g_bind[BIND_PLAY]) doAction(ACT_PLAYPAUSE, 0);
            if ((down & g_bind[BIND_PREV]) && !g_seek_grab) doAction(ACT_PREV, 0);
            if ((down & g_bind[BIND_NEXT]) && !g_seek_grab) doAction(ACT_NEXT, 0);
            // On a visualiser the full-screen button waits: a tap closes it as before, holding it for HOLD_S
            // toggles Lyrics on visualisers (Luke, 13 Dec).
            static u64 minus_at;
            static bool minus_fired;
            if ((down & g_bind[BIND_FULL]) && g_screen == SCREEN_VIS) {
                minus_at = armGetSystemTick();
                minus_fired = false;
            } else if (down & g_bind[BIND_FULL]) cycleFullscreen();
            if (minus_at) {
                if (g_screen != SCREEN_VIS) minus_at = 0;
                else if (held & g_bind[BIND_FULL]) {
                    if (!minus_fired && armTicksToNs(armGetSystemTick() - minus_at) >= (u64)(HOLD_S * 1e9f)) {
                        minus_fired = true;
                        g_vis_lyrics = !g_vis_lyrics;
                        saveSettings();
                        toast(g_vis_lyrics ? "Lyrics on visualisers: On" : "Lyrics on visualisers: Off");
                        LOG("ui: vis lyrics %s (hold)", g_vis_lyrics ? "on" : "off");
                    }
                } else {
                    if (!minus_fired) cycleFullscreen();
                    minus_at = 0;
                }
            }
            bool has_bar = g_screen == SCREEN_BROWSE || g_screen == SCREEN_EQ || g_screen == SCREEN_PLAYER ||
                           g_screen == SCREEN_QUEUE || g_screen == SCREEN_LYRICS;
            bool full = g_screen == SCREEN_PLAYER || g_screen == SCREEN_LYRICS;
            if (!has_bar) barFocus(false);
            if ((down & g_bind[BIND_BAR]) && has_bar && !full) barFocus(!g_focus_bar);
            if (full && !g_focus_bar) barFocus(true);  // its controls always have the cursor
            if ((down & g_bind[BIND_SORT]) && g_screen == SCREEN_BROWSE) barFocus(false);  // ZL sorts from anywhere
            down &= ~(g_bind[BIND_PLAY] | g_bind[BIND_PREV] | g_bind[BIND_NEXT] | g_bind[BIND_FULL] | g_bind[BIND_BAR] |
                      0);
            if (g_focus_bar) {
                barInput(down);
                down = 0;  // the screen underneath gets nothing
            }
        }
        if (g_rx_acct) {  // from the phone page
            int a = g_rx_acct;
            LOG("remote: account %s from the phone", a == 1 ? "sign-in" : a == 2 ? "cancel" : "sign-out");
            if (a == 1) {
                g_settings_page = false;
                g_pop = POP_NONE;
                g_login_from_settings = false;
                startLogin(false);
            } else if (a == 2) {
                if (g_screen == SCREEN_LOGIN && tidalSignedIn()) g_screen = SCREEN_BROWSE;
            } else {
                g_settings_page = false;
                g_pop = POP_NONE;
                startLogin(true);
            }
            g_rx_acct = 0;
        }
        if (g_screen == SCREEN_LOGIN) {
            if (!login_waiting && login_result == 0 && login.device_code[0] && now >= next_poll) {
                submit(JOB_LOGIN_POLL, NULL, -1);
                login_waiting = true;
            }
            if ((down & HidNpadButton_B) && !login_waiting && tidalSignedIn()) {
                g_screen = SCREEN_BROWSE;
                if (g_login_from_settings) {  // back to the TIDAL account row, as it was
                    g_settings_page = true;
                    g_ctl_page = false;
                    g_focus_list = true;
                    g_focus_bar = false;
                    g_menu = MENU_SETTINGS;
                    g_set_sel = SET_ROW_ACCOUNT;
                    g_set_col = 0;
                }
                g_login_from_settings = false;
            }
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
                if (down & HidNpadButton_A) {
                    pressFeedback(ACT_EQ_BAND, g_eq_sel);
                    g_eq_grab = true;
                }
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
                    if (g_eq_col < total) doAction(ACT_EQ_PRESET, g_eq_col);
                    else doAction(ACT_EQ_SAVE, 0);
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
                g_fast_frame = g_frame;
                if (down & HidNpadButton_AnyUp) {
                    if (g_q_sel > 0) g_q_sel = g_q_sel > g_rep_n ? g_q_sel - g_rep_n : 0;
                    else if ((fresh & HidNpadButton_AnyUp) && total) g_q_head = true;
                }
                if (down & HidNpadButton_AnyDown) {
                    if (g_q_sel < total - 1) g_q_sel = g_q_sel + g_rep_n < total ? g_q_sel + g_rep_n : total - 1;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                // ZR / ZL page down / up when no shortcut has them.
                if ((down & HidNpadButton_ZR) && !(bindAll() & HidNpadButton_ZR))
                    g_q_sel = g_q_sel + 7 < total ? g_q_sel + 7 : (total ? total - 1 : 0);
                if ((down & HidNpadButton_ZL) && !(bindAll() & HidNpadButton_ZL)) g_q_sel = g_q_sel > 7 ? g_q_sel - 7 : 0;
                int ha = total ? holdA(held, down) : 0;
                if (ha == 1) doAction(ACT_Q_ITEM, g_q_sel);
                else if (ha == 2) popForQueue(g_q_sel);
                if (down & HidNpadButton_B) doAction(ACT_Q_BACK, 0);
            }
            drawScreen();
        } else if (g_screen == SCREEN_PLAYER || g_screen == SCREEN_VIS || g_screen == SCREEN_LYRICS) {
            PlayerStatus ps;
            playerStatus(&ps);
            if (down & HidNpadButton_A) doAction(ACT_PLAYPAUSE, 0);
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
            if (v && !g_sort_menu && !g_filter_menu && !g_settings_page && (down & g_bind[BIND_SORT]) && sortCount(v->job) > 1) {
                g_sort_menu = true;
                g_sort_sel = g_sort[v->job];
                g_head_sel = -1;
                down &= ~g_bind[BIND_SORT];
            }
            if (g_filter_menu && !(v && v->job == JOB_SEARCH)) g_filter_menu = false;
            if (g_filter_menu) {
                if ((down & HidNpadButton_AnyUp) && g_filter_sel > 0) g_filter_sel--;
                if ((down & HidNpadButton_AnyDown) && g_filter_sel < 3) g_filter_sel++;
                if (down & HidNpadButton_A) doAction(ACT_FILTER_PICK, g_filter_sel);
                if (down & HidNpadButton_B) filterClose();
            } else if (v && g_sort_menu) {
                int n = sortCount(v->job);
                if ((down & HidNpadButton_AnyUp) && g_sort_sel > 0) g_sort_sel--;
                if ((down & HidNpadButton_AnyDown) && g_sort_sel < n - 1) g_sort_sel++;
                if (down & HidNpadButton_A) doAction(ACT_SORT_PICK, g_sort_sel);
                if (down & (HidNpadButton_B | g_bind[BIND_SORT])) g_sort_menu = false;
            } else if (!g_focus_list) {
                // B from the sidebar heads home.
                if (down & HidNpadButton_B) {
                    bool home = !g_settings_page && g_view_count == 1 && g_views[0].job == JOB_HOME;
                    if (home && (fresh & HidNpadButton_B)) barFocus(true);  // and from home, onto Now Playing
                    if (!home) {
                        g_menu = MENU_HOME;
                        openView("Home", JOB_HOME, "0", true);
                    }
                    g_menu = MENU_HOME;
                }
                if ((down & HidNpadButton_AnyUp) && g_menu > 0) g_menu--;
                if (down & HidNpadButton_AnyDown) {
                    if (g_menu < MENU_COUNT - 1) g_menu++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);  // not on key repeat
                }
                if (down & HidNpadButton_A) doAction(ACT_MENU, g_menu);
                if ((down & HidNpadButton_AnyRight) && (g_settings_page || (v && (v->list.count || v->job == JOB_TEXT)))) {
                    g_focus_list = true;
                    // Deep in a long list, the way back to its buttons: left, then right lands on Play
                    // (or Find, or sort); Down from there is the track it was on (Luke, 19 Dec).
                    if (!g_settings_page && v->list.count && !shelfView(v) && v->job != JOB_TEXT && v->scroll_target > 4 &&
                        !(v->job == JOB_ALBUM && g_alb_credits))
                        g_head_sel = viewHasPlayButtons(v) ? 0 : findable(v) ? 7 : sortCount(v->job) > 1 ? 2 : -1;
                }
                else if ((down & HidNpadButton_AnyRight) && v && v->job == JOB_SEARCH && !v->loading)
                    g_focus_list = true, g_head_sel = 5;  // no results: onto the filter
            } else if (g_settings_page && g_ctl_page && g_anim_page) {
                int was = g_anim_sel;
                if ((down & HidNpadButton_AnyUp) && g_anim_sel > 0) g_anim_sel--;
                if (down & HidNpadButton_AnyDown) {
                    if (g_anim_sel < ANIM_COUNT - 1) g_anim_sel++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                if (g_anim_sel != was) g_anim_t0 = armGetSystemTick();  // straight into the new one
                if ((down & HidNpadButton_AnyLeft) && (fresh & HidNpadButton_AnyLeft)) g_focus_list = false;
                if (down & HidNpadButton_A) doAction(ACT_ANIM, g_anim_sel);
                if (down & HidNpadButton_B) doAction(ACT_CTL_BACK, 0);
            } else if (g_settings_page && g_ctl_page && g_credits) {
                if ((down & HidNpadButton_AnyLeft) && (fresh & HidNpadButton_AnyLeft)) g_focus_list = false;
                if (down & (HidNpadButton_A | HidNpadButton_B)) doAction(ACT_CTL_BACK, 0);
            } else if (g_settings_page && g_ctl_page) {
                if ((down & HidNpadButton_AnyUp) && g_ctl_sel > 0) g_ctl_sel--;
                if (down & HidNpadButton_AnyDown) {
                    if (g_ctl_sel < BIND_COUNT) g_ctl_sel++;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                if ((down & HidNpadButton_AnyLeft) && (fresh & HidNpadButton_AnyLeft)) g_focus_list = false;
                if (down & HidNpadButton_A) doAction(ACT_CTL_ROW, g_ctl_sel);
                if (down & HidNpadButton_B) doAction(ACT_CTL_BACK, 0);
            } else if (g_settings_page && g_set_tabs) {
                // On the category tabs: Left/Right only move the cursor; A opens the tab it is on
                // (A on the open one, or Down, goes into its rows), as on Home.
                if ((down & HidNpadButton_AnyRight) && g_set_tab_sel < SET_TABS - 1) g_set_tab_sel++;
                if (down & HidNpadButton_AnyLeft) {
                    if (g_set_tab_sel > 0) g_set_tab_sel--;
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                }
                if (down & HidNpadButton_A) {
                    if (g_set_tab_sel != settingTab(g_set_sel)) doAction(ACT_SET_TAB, g_set_tab_sel);
                    else g_set_tabs = false;
                }
                if (down & HidNpadButton_AnyDown) g_set_tabs = false, g_set_tab_sel = settingTab(g_set_sel);
                if (down & HidNpadButton_B) g_focus_list = false;
            } else if (g_settings_page) {
                if (down & HidNpadButton_AnyUp) {
                    int up = settingStep(g_set_sel, -1);
                    if (up >= 0) g_set_sel = up;
                    else if (fresh & HidNpadButton_AnyUp) g_set_tabs = true, g_set_tab_sel = settingTab(g_set_sel);
                }
                if (down & HidNpadButton_AnyDown) {
                    int dn = settingStep(g_set_sel, 1);
                    if (dn >= 0) g_set_sel = dn;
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
                    if (g_set_sel == 0) doAction(g_set_col == EQ_SLOTS ? ACT_EQ_OPEN : ACT_EQ_MODE, g_set_col);
                    else if (g_set_sel == 2) doAction(ACT_THEME, g_set_col);
                    else if (g_set_sel == 3) doAction(ACT_CTL_OPEN, 0);
                    else if (g_set_sel == SET_ROW_CREDITS) doAction(ACT_CTL_OPEN, 1);
                    else if (g_set_sel == SET_ROW_AUTOQUEUE) doAction(ACT_AUTOQUEUE, 0);
                    else if (g_set_sel == SET_ROW_VISLYR) doAction(ACT_VISLYR, 0);
                    else if (g_set_sel == SET_ROW_VSHUF) g_set_col ? doAction(ACT_VSHUF, g_set_col - 1) : doAction(ACT_VPICK_OPEN, 0);
                    else if (g_set_sel == SET_ROW_ANIM) g_set_col ? doAction(ACT_CTL_OPEN, 2) : doAction(ACT_ANIM, -1);
                    else if (g_set_sel == SET_ROW_REMOTE) doAction(g_set_col == settingCols(SET_ROW_REMOTE) - 1 ? ACT_REMOTE : ACT_QR, 0);
                    else if (g_set_sel == SET_ROW_PARTY) doAction(ACT_PARTY, 0);
                    else if (g_set_sel == SET_ROW_PARTYPW) doAction(ACT_PARTYPW, 0);
                    else if (g_set_sel == SET_ROW_PLIM_ADD || g_set_sel == SET_ROW_PLIM_NEXT)
                        doAction(ACT_PLIMIT, (g_set_sel == SET_ROW_PLIM_NEXT) * 3 + g_set_col);
                    else if (g_set_sel == SET_ROW_BG) doAction(ACT_BGPLUGIN, 0);
                    else if (g_set_sel == SET_ROW_BGPLAY) doAction(ACT_BGPLAY, 0);
                    else if (g_set_sel == SET_ROW_GAPLESS) doAction(ACT_GAPLESS, 0);
                    else if (g_set_sel == SET_ROW_XFADE) doAction(ACT_XFADE, g_set_col);
                    else if (g_set_sel == SET_ROW_SS) doAction(ACT_SS, g_set_col);
                    else if (g_set_sel == SET_ROW_ACCOUNT) doAction(ACT_ACCOUNT, g_set_col == 1 ? 1 : 0);
                    else if (g_set_sel == SET_ROW_SLEEP) doAction(ACT_SLEEP, g_set_col);
                    else if (g_set_sel == SET_ROW_UPDATE) doAction(ACT_UPDATE, g_set_col);
                    else doAction(ACT_NORM, (g_set_col + 1) % 3);  // columns: Track, Album, switch
                }
                if (down & HidNpadButton_B) g_focus_list = false;
            } else if (v && v->loading && !v->list.count && v->job != JOB_TEXT) {
                // A page still loading: the cursor waits in it. Up and Down used to wander off to the
                // header and the bottom bar, as an empty list has no rows to move over (Luke, 19 Dec).
                g_head_sel = -1;
                if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                if (down & HidNpadButton_B) {
                    if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                    else g_focus_list = false;
                }
            } else if (v && v->job == JOB_ARTIST && g_bio_pop) {
                g_head_sel = -1;
                if (down & (HidNpadButton_AnyUp | HidNpadButton_AnyDown)) g_auto_hold = 3.f;
                if (down & HidNpadButton_AnyUp) g_biop_scroll_target -= 64;
                if (down & HidNpadButton_AnyDown) g_biop_scroll_target += 64;
                if (down & (HidNpadButton_A | HidNpadButton_B)) g_bio_pop = false;
            } else if (v && g_head_sel >= 0) {
                // On the header: Play, Shuffle Play (albums and playlists), then sort.
                bool play = viewHasPlayButtons(v), sort = sortCount(v->job) > 1;
                // Left to right: an album's Play (0), Shuffle Play (1), Credits (3), heart (4), then sort (2)
                // in the header; a playlist's heart comes before its Play.
                int ord[8], no = 0, at = 0;
                bool like = pageLikeable(v);
                if (like && !heroView(v)) ord[no++] = 4;
                if (play) ord[no++] = 0, ord[no++] = 1;
                if (play && albumArtistItem(v)) ord[no++] = 6;
                if (viewHasInfo(v)) ord[no++] = 3;
                if (like && heroView(v)) ord[no++] = 4;
                if (v->job == JOB_SEARCH) ord[no++] = 5;
                if (findable(v)) ord[no++] = 7;
                if (sort) ord[no++] = 2;
                while (at < no && ord[at] != g_head_sel) at++;
                if (down & HidNpadButton_AnyLeft) {
                    if (at > 0 && at < no) g_head_sel = ord[at - 1];
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false, g_head_sel = -1;
                }
                if ((down & HidNpadButton_AnyRight) && at + 1 < no) g_head_sel = ord[at + 1];
                if (down & HidNpadButton_AnyDown) g_head_sel = -1;
                if (down & HidNpadButton_A) {
                    if (g_head_sel == 7) {
                        doAction(ACT_FIND, 0);
                    } else if (g_head_sel == 6) {
                        doAction(ACT_ALB_ARTIST, 0);
                    } else if (g_head_sel == 5) {
                        doAction(ACT_FILTER_MENU, 0);
                    } else if (g_head_sel == 4) {
                        doAction(ACT_PAGE_LIKE, 0);
                    } else if (g_head_sel == 3) {
                        doAction(ACT_INFO, 0);
                    } else if (g_head_sel == 2) {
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
            } else if (v && v->job == JOB_HOME && g_home_tabs) {
                g_head_sel = -1;
                if ((down & HidNpadButton_AnyRight) && g_home_tab_sel < 1) g_home_tab_sel++;
                if (down & HidNpadButton_AnyLeft) {
                    if (g_home_tab_sel > 0) g_home_tab_sel--;
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                }
                if (down & HidNpadButton_A) {
                    if (g_home_tab_sel != atoi(v->arg)) doAction(ACT_HOME_TAB, g_home_tab_sel);
                    else g_home_tabs = false;
                }
                if ((down & HidNpadButton_AnyDown) && v->list.count) g_home_tabs = false;
                if (down & HidNpadButton_B) g_focus_list = false;
            } else if (v && v->job == JOB_ALBUM && g_alb_credits) {
                // The credits in the tracks' place: Up and Down scroll, then on to the buttons or the
                // mini player; B goes back to the tracks.
                g_head_sel = -1;
                float maxs = (float)(g_tp_height - (TP_BOTTOM - TP_TOP) + 20);
                if (down & (HidNpadButton_AnyUp | HidNpadButton_AnyDown)) g_auto_hold = 3.f;
                if (down & HidNpadButton_AnyUp) {
                    if (g_tp_scroll_target > 0) g_tp_scroll_target -= 64;
                    else if (fresh & HidNpadButton_AnyUp) g_head_sel = 3;
                }
                if (down & HidNpadButton_AnyDown) {
                    if (g_tp_scroll_target < maxs) g_tp_scroll_target += 64;
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                if (down & HidNpadButton_B) g_alb_credits = false;
            } else if (v && v->job == JOB_ARTIST && g_art_radio) {
                g_head_sel = -1;
                if (down & HidNpadButton_A) doAction(ACT_ART_RADIO, 0);
                else if (down & HidNpadButton_AnyDown) g_art_radio = false, g_bio_sel = true;
                else if (fresh & HidNpadButton_AnyRight) g_art_radio = false, g_art_like = true;
                else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                else if (down & HidNpadButton_B) {
                    g_art_radio = false;
                    if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                }
            } else if (v && v->job == JOB_ARTIST && g_art_like) {
                g_head_sel = -1;
                if (down & HidNpadButton_A) doAction(ACT_PAGE_LIKE, 1);
                if (down & HidNpadButton_AnyDown) g_art_like = false, g_bio_sel = true;
                if (fresh & HidNpadButton_AnyLeft) g_art_like = false, g_art_radio = true;
                if (down & HidNpadButton_B) {
                    g_art_like = false;
                    if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                }
            } else if (v && v->job == JOB_ARTIST && g_bio_sel) {
                g_head_sel = -1;
                {
                    if (down & HidNpadButton_A) doAction(ACT_BIO, 0);
                    if (fresh & HidNpadButton_AnyUp) g_bio_sel = false, g_art_like = true;
                    if (down & HidNpadButton_AnyDown) g_bio_sel = false;
                    if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                    if (down & HidNpadButton_B) {
                        g_bio_sel = false;
                        if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                    }
                }
            } else if (v && v->job == JOB_TEXT) {
                g_head_sel = -1;
                textInput(down, fresh);
                if (down & HidNpadButton_B) itemListFree(&g_views[--g_view_count].list);
            } else if (v && v->job == JOB_ALBUM && v->sel >= albumTracks(v)) {
                // An album's rows under its tracks: as Home's, Up from the first back to the tracks.
                g_head_sel = -1;
                homeFixSel(v);
                Shelf sh[HOME_ROWS_MAX];
                int n = homeShelves(v, sh, HOME_ROWS_MAX), pos = 0;
                int s = homeShelfOf(sh, n, v->sel, &pos);
                if (down & HidNpadButton_AnyUp) {
                    if (s > 0) homeToShelf(v, sh, s, pos, s - 1);
                    else if (fresh & HidNpadButton_AnyUp) v->sel = albumTracks(v) - 1, keepSelectionVisible(v);
                }
                if (down & HidNpadButton_AnyDown) {
                    if (s >= 0 && s < n - 1) homeToShelf(v, sh, s, pos, s + 1);
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                if ((down & HidNpadButton_AnyRight) && s >= 0 && pos < sh[s].count - 1) v->sel++, homeShow(v);
                if (down & HidNpadButton_AnyLeft) {
                    if (pos > 0) v->sel--, homeShow(v);
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                }
                int ha = holdA(held, down);
                if (ha == 1) doAction(ACT_ITEM, v->sel);
                else if (ha == 2) popForItem(v, v->sel);
                if ((down & HidNpadButton_B) && g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
            } else if (v && shelfView(v)) {
                g_head_sel = -1;
                homeFixSel(v);
                Shelf sh[HOME_ROWS_MAX];
                int n = homeShelves(v, sh, HOME_ROWS_MAX), pos = 0;
                int s = homeShelfOf(sh, n, v->sel, &pos);
                if (down & HidNpadButton_AnyUp) {
                    if (s > 0) homeToShelf(v, sh, s, pos, s - 1);
                    else if ((fresh & HidNpadButton_AnyUp) && v->job == JOB_HOME) g_home_tabs = true, g_home_tab_sel = atoi(v->arg);
                    else if ((fresh & HidNpadButton_AnyUp) && v->job == JOB_ARTIST) g_bio_sel = true, v->scroll_target = 0;
                }
                if (down & HidNpadButton_AnyDown) {
                    if (s >= 0 && s < n - 1) homeToShelf(v, sh, s, pos, s + 1);
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                }
                if ((down & HidNpadButton_AnyRight) && s >= 0 && pos < sh[s].count - 1) v->sel++, homeShow(v);
                if (down & HidNpadButton_AnyLeft) {
                    if (pos > 0) v->sel--, homeShow(v);
                    else if (fresh & HidNpadButton_AnyLeft) g_focus_list = false;
                }
                int ha = holdA(held, down);
                if (ha == 1) doAction(ACT_ITEM, v->sel);
                else if (ha == 2) popForItem(v, v->sel);
                if (down & HidNpadButton_B) {
                    if (v->job != JOB_HOME && g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
                    else g_focus_list = false;
                }
            } else if (v) {
                int cols = viewCols(v);
                g_head_sel = -1;
                g_fast_frame = g_frame;
                int nt = albumTracks(v);
                bool top = v->sel < cols, bottom = v->sel / cols == (nt - 1) / cols;
                if ((down & HidNpadButton_AnyUp) && top) {
                    if ((fresh & HidNpadButton_AnyUp) && viewHasPlayButtons(v)) g_head_sel = 0;
                    else if ((fresh & HidNpadButton_AnyUp) && v->job == JOB_SEARCH) g_head_sel = 5;
                    else if ((fresh & HidNpadButton_AnyUp) && findable(v)) g_head_sel = 7;  // (the leftmost now)
                    else if ((fresh & HidNpadButton_AnyUp) && sortCount(v->job) > 1) g_head_sel = 2;
                    else if ((fresh & HidNpadButton_AnyUp) && viewHasInfo(v)) g_head_sel = 3;
                } else if (down & HidNpadButton_AnyUp) moveRows(v, -1, cols);
                if ((down & HidNpadButton_AnyDown) && bottom && !v->more) {
                    if ((fresh & HidNpadButton_AnyDown) && nt < v->list.count) v->sel = nt + 1, homeShow(v);  // into its rows
                    else if (fresh & HidNpadButton_AnyDown) barFocus(true);
                } else if (down & HidNpadButton_AnyDown) moveRows(v, 1, cols);
                if ((down & HidNpadButton_AnyRight) && v->sel % cols < cols - 1) moveSelection(v, 1);
                if (down & HidNpadButton_AnyLeft) {
                    if (v->sel % cols > 0) moveSelection(v, -1);
                    else g_focus_list = false;
                }
                // A quick press opens or plays (on release); held, the Play next / Add to queue popup.
                int ha = holdA(held, down);
                if (ha == 1) doAction(ACT_ITEM, v->sel);
                else if (ha == 2) popForItem(v, v->sel);
                if (down & HidNpadButton_B) {
                    if (findActive(v)) findClear();  // first the filter off, then back
                    else if (g_view_count > 1) itemListFree(&g_views[--g_view_count].list);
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
            updPoll();
            if (fadeTo(&g_upd_a, g_upd_ui != UPDUI_NONE) > 0.f) {
                static int upd_shown;
                if (g_upd_ui) upd_shown = g_upd_ui;
                int keep = g_upd_ui;
                g_upd_ui = upd_shown;
                g_hit_off = !keep;
                drawUpdate(g_upd_a);
                g_hit_off = false;
                g_upd_ui = keep;
            }
            u64 tn = armGetSystemTick();
            if (tn < g_toast_until && tn >= g_toast_at) {
                float a = fminf(1.f, fminf(armTicksToNs(tn - g_toast_at) / 1e9f / FADE_IN_S,
                                           armTicksToNs(g_toast_until - tn) / 1e9f / 0.25f));
                int w = gfxTextWidth(22, FONT_REGULAR, g_toast) + 48;
                gfxPatchSave((SCREEN_W - w) / 2, 540, w, 50);
                if (a < 1.f) gfxLayerBegin((SCREEN_W - w) / 2, 540, w, 50);
                gfxRoundRect((SCREEN_W - w) / 2, 540, w, 50, 12, RGB(50, 54, 66));
                gfxTextC((SCREEN_W - w) / 2, 540, w, 50, 22, FONT_REGULAR, C_TEXT, g_toast);
                if (undoShowing()) hit((SCREEN_W - w) / 2, 530, w, 70, ACT_UNDO, 0);
                if (a < 1.f) gfxLayerEnd((int)(a * 255));
            }
        }
        drawPressFeedback();
        gfxEndFrame();
        if (g_defer_act >= 0 && armGetSystemTick() >= g_defer_at) {
            int a = g_defer_act;
            g_defer_act = -1;
            g_defer_run = true;
            doAction(a, g_defer_arg);
            g_defer_run = false;
        }
    }

    LOG("exiting");
    remoteExit();
    if (tidalSignedIn() && g_settings_user == tidalUserId()) {
        char rp[96];
        resumePath(rp, sizeof rp, g_settings_user);
        playerSave(rp);
        PlayerStatus ps;  // the background player carries on playing if we were
        playerStatus(&ps);
        bool playing = ps.state == PLAYER_PLAYING || ps.state == PLAYER_LOADING;
        if (linkOn()) {
            if (playing && !g_bg_play) playerToggle();  // "Carry on playing when closed" is off
        } else if (g_bg_on && g_bg_play && playing) {
            FILE *f = fopen(APP_DIR "/plugin-resume", "w");
            if (f) fclose(f);
        }
    }
    playerExit();
    lyricsExit();
    tidalNewForYouStop();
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
    g_col_run = false;
    threadWaitForExit(&g_col_thread);
    threadClose(&g_col_thread);
    artExit();
    gfxExit();
    appletSetMediaPlaybackState(false);
    updStop();
    netExit();
    harnessExit();
    nifmExit();
    socketExit();
    romfsExit();
    harnessApplyNextLoad();
    if (g_upd_restart && envHasNextLoad()) {  // starts again, updated
        char args[300];
        snprintf(args, sizeof args, "\"%s\"", updSelfPath());
        envSetNextLoad(updSelfPath(), args);
    }
    return 0;
}
