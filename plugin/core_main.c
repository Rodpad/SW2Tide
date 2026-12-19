// SW2Tide background player: the plugin's "core", an NRO that the wrapper
// (wrapper_main.cpp, /kaihen/plugins/sw2tide.nso) loads into its process at boot.
// It is SW2Tide without a screen: the player, the TIDAL client and the phone
// remote, so music plays and is controlled from the phone with the app closed,
// also while a game runs.
//
// The phone page is the app's own remote.html (embedded: no romfs here), told
// "headless" so it greys out what needs the screen (lyrics, visualisers, the
// full-screen player). Extra endpoints (remoteSetRoute), all under /api/x/:
//   GET  /api/x/account   signed in, who, and any sign-in in progress
//   POST /api/x/login     start a TIDAL device sign-in (keeps the current account
//                         until the new one is approved: that is "switch user")
//   POST /api/x/logincancel
//   POST /api/x/signout
//   GET  /api/x/accounts  accounts signed in here before (never signed out), but this one
//   POST /api/x/switch?id=N  make one of those the signed-in account (no new sign-in)
//   POST /api/x/pause     the app is starting: save the queue, let go of audio and
//                         the port. We come back once the app has closed.
//   GET  /api/x/info      version
//
// Shutdown rule from SW2Transfer (it halts the console if broken): every FILE
// must be closed before fsdevUnmountAll(). The log opens and closes per line.
#include <switch.h>
#include <curl/curl.h>
#include <jansson.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <unistd.h>

#include "../source/eq.h"
#include "../source/harness.h"
#include "../source/net.h"
#include "../source/player.h"
#include "../source/remote.h"
#include "../source/tidal.h"
#include "core_link.h"

void coreLogOpen(void);
void coreLogClose(void);
extern const unsigned char asset_remote_html[];
extern const size_t asset_remote_html_size;

// ---------------------------------------------------------------- process setup
// As SW2Transfer's core: the wrapper owns the process and hands us a heap.
extern char *fake_heap_start;
extern char *fake_heap_end;
void __libnx_init_time(void);
u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0;
u32 __nx_fs_num_sessions = 4;
void __appInit(void) {}
void __appExit(void) {}
static size_t g_heap_size;
void __libnx_initheap(void)
{
    if (!envHasHeapOverride()) svcExitProcess();
    fake_heap_start = (char *)envGetHeapOverrideAddr();
    fake_heap_end = fake_heap_start + envGetHeapOverrideSize();
    g_heap_size = envGetHeapOverrideSize();
}

#define HANDED_FILE APP_DIR "/plugin-handed"    // we handed the music to the app (our process id)
#define RESTART_FILE APP_DIR "/plugin-restart"  // the wrapper loads the core file again
#define STOP_FILE APP_DIR "/plugin-stop"        // stop until the console restarts
#define RUNNING_FILE APP_DIR "/plugin-running.txt"
#define GUARD_FILE APP_DIR "/plugin-guard"
#define RESUME_FILE APP_DIR "/plugin-resume"    // was playing when a live update reloaded us
#define APP_HARNESS_PORT 28300  // the app always serves this while it is open

static void sleepMs(int ms) { svcSleepThread((u64)ms * 1000000ULL); }
static bool exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

// ---------------------------------------------------------------- state
static Mutex g_lock;
static TidalLogin g_login;
static int g_login_state;  // 0 none, 1 waiting for approval, 2 failed
static char g_login_err[256];
static u64 g_login_next;  // tick of the next poll
static volatile bool g_pause_asked, g_signout_asked, g_signed_in_now;
static volatile long long g_switch_to;
static volatile int g_switch_result;  // /api/x/switch: the main loop does it
static long long g_user;  // whose settings and queue are loaded
static volatile bool g_fav_due;

// Fetches the profile name (tidalLoadProfile needs real buffers: it clears them first).
static void loadProfile(void)
{
    char name[128], pic[512];
    tidalLoadProfile(name, sizeof name, pic, sizeof pic);
}

static void queuePath(char *out, int size, long long user) { snprintf(out, size, APP_DIR "/queue-%lld.bin", user); }

static void useBestQuality(void) { playerSetQuality(tidalIsLossless() ? "LOSSLESS" : "HIGH"); }

// The equaliser has a slot for each output (main.c EQ_SLOT_KEY): handheld, docked and
// headphones (jack, USB, Bluetooth). With the app closed we follow the output ourselves.
static struct { bool on, have; float db[EQ_BANDS]; } g_eqs[3];
static int g_eq_slot = -1;
// The user's saved equalisers (the app's eq_saved), offered to the phone after the built-in ones.
static struct { char name[40]; float db[EQ_BANDS]; } g_eq_saved[REMOTE_EQ_MAX - EQ_PRESET_COUNT];
static int g_eq_saved_n;
static bool g_remote_ok = true;  // Settings > Phone remote (off: no phone page from us either)
static void loadEqSlots(json_t *o)
{
    static const char *const KEY[3] = {"eq_hand", "eq_dock", "eq_phones"};
    for (int m = 0; m < 3; m++) {
        json_t *e = json_object_get(o, KEY[m]), *db = json_object_get(e, "db");
        g_eqs[m].have = json_is_object(e);
        g_eqs[m].on = json_is_true(json_object_get(e, "on"));
        for (int i = 0; i < EQ_BANDS; i++) g_eqs[m].db[i] = (float)json_number_value(json_array_get(db, i));
    }
    json_t *saved = json_object_get(o, "eq_saved");
    g_eq_saved_n = 0;
    for (size_t p = 0; p < json_array_size(saved) && g_eq_saved_n < REMOTE_EQ_MAX - EQ_PRESET_COUNT; p++) {
        json_t *e = json_array_get(saved, p);
        const char *nm = json_string_value(json_object_get(e, "name"));
        snprintf(g_eq_saved[g_eq_saved_n].name, sizeof g_eq_saved[0].name, "%s", nm ? nm : "My EQ");
        for (int i = 0; i < EQ_BANDS; i++)
            g_eq_saved[g_eq_saved_n].db[i] = (float)json_number_value(json_array_get(json_object_get(e, "db"), (size_t)i));
        g_eq_saved_n++;
    }
    g_eq_slot = -1;  // applied at the next check
}
static int eqSlotNow(void)
{
    static int ok = -1;
    if (ok < 0) {
        ok = R_SUCCEEDED(audctlInitialize());
        LOG("core: audctl %s", ok ? "open: the equaliser follows the output" : "not available");
    }
    AudioTarget t = AudioTarget_Invalid;
    if (!ok || R_FAILED(audctlGetActiveOutputTarget(&t))) return -1;
    if (t == AudioTarget_Headphone || t == AudioTarget_UsbOutputDevice || t == AudioTarget_Bluetooth) return 2;
    if (t == AudioTarget_Tv) return 1;
    if (t == AudioTarget_Speaker) return 0;
    return -1;
}
static void eqFollowOutput(void)
{
    int m = eqSlotNow();
    if (m < 0 || m == g_eq_slot || !g_eqs[m].have) return;
    g_eq_slot = m;
    eqSet(g_eqs[m].db, g_eqs[m].on);
    LOG("core: equaliser for %s (%s)", m == 2 ? "headphones" : m == 1 ? "docked" : "handheld", g_eqs[m].on ? "on" : "off");
}
static const float *eqPresetDb(int p) { return p < EQ_PRESET_COUNT ? EQ_PRESETS[p].db : g_eq_saved[p - EQ_PRESET_COUNT].db; }
// The phone changed the equaliser while the app is closed: the slot of the output in use
// (handheld when the output isn't known), saved where the app reads it.
static void eqFromPhone(int preset, bool on)
{
    int m = g_eq_slot >= 0 ? g_eq_slot : eqSlotNow();
    if (m < 0) m = 0;
    if (preset >= 0 && preset < EQ_PRESET_COUNT + g_eq_saved_n) {
        memcpy(g_eqs[m].db, eqPresetDb(preset), sizeof g_eqs[m].db);
        g_eqs[m].on = true;
    } else if (preset < 0) {
        g_eqs[m].on = on;
    } else return;
    g_eqs[m].have = true;
    g_eq_slot = m;
    eqSet(g_eqs[m].db, g_eqs[m].on);
    static const char *const KEY[3] = {"eq_hand", "eq_dock", "eq_phones"};
    char path[128];
    snprintf(path, sizeof path, APP_DIR "/settings-%lld.json", tidalUserId());
    json_t *o = json_load_file(path, 0, NULL);
    if (!o) return;  // (no settings yet: the app makes them)
    json_t *db = json_array();
    for (int i = 0; i < EQ_BANDS; i++) json_array_append_new(db, json_real(g_eqs[m].db[i]));
    json_object_set_new(o, KEY[m], json_pack("{s:b, s:o}", "on", g_eqs[m].on, "db", db));
    if (json_dump_file(o, path, JSON_COMPACT) != 0) LOG("core: couldn't save the equaliser");
    json_decref(o);
    LOG("core: equaliser from the phone: slot %d %s, preset %d", m, g_eqs[m].on ? "on" : "off", preset);
}
static int eqPresetNow(int m)
{
    for (int p = 0; m >= 0 && p < EQ_PRESET_COUNT + g_eq_saved_n; p++) {
        bool same = true;
        for (int i = 0; i < EQ_BANDS; i++)
            if (fabsf(eqPresetDb(p)[i] - g_eqs[m].db[i]) > 0.01f) same = false;
        if (same) return p;
    }
    return -1;
}
// The sleep timer has ended (the music has faded out and paused): the console goes to sleep, as
// by a short press of its power button, with the app open or closed (Luke, 18 Dec).
static void saveQueue(void);
static bool consoleSleep(void)
{
    struct stat dev;  // development: with this file on the card the console stays awake
    if (DEV_BUILD && stat(APP_DIR "/dev-nosleep", &dev) == 0) {
        LOG("core: sleep timer done (dev-nosleep: staying awake)");
        return true;
    }
    Result rc = hiddbgInitialize();
    if (R_FAILED(rc)) {
        LOG("core: sleep timer: hid:dbg %08x", rc);
        return false;
    }
    HiddbgSleepButtonAutoPilotState st = {.buttons = 1};
    rc = hiddbgSetSleepButtonAutoPilotState(&st);
    svcSleepThread(150000000ull);
    Result rc2 = hiddbgUnsetSleepButtonAutoPilotState();  // (never left held: that is the power menu)
    hiddbgExit();
    LOG("core: sleep timer: power button %08x, released %08x", rc, rc2);
    return R_SUCCEEDED(rc);
}
static void sleepTimerCheck(void)
{
    static int seen = -1;
    PlayerStatus ps;
    playerStatus(&ps);
    if (seen < 0 || ps.sleep_fired < seen) seen = ps.sleep_fired;
    if (ps.sleep_fired == seen) return;
    seen = ps.sleep_fired;
    saveQueue();
    if (!consoleSleep()) playerSleepFailed();
}
static void reloadEqSlots(void)
{
    char path[128];
    snprintf(path, sizeof path, APP_DIR "/settings-%lld.json", tidalUserId());
    json_t *o = json_load_file(path, 0, NULL);
    if (o) loadEqSlots(o), g_remote_ok = !json_is_false(json_object_get(o, "remote")), json_decref(o);
}

// The app's per-user settings that change the sound (main.c loadSettings).
static void loadAudioSettings(void)
{
    char path[128];
    snprintf(path, sizeof path, APP_DIR "/settings-%lld.json", tidalUserId());
    json_t *o = json_load_file(path, 0, NULL);
    if (!o) return;
    playerSetShuffle(json_is_true(json_object_get(o, "shuffle")));
    playerSetRepeat((int)json_integer_value(json_object_get(o, "repeat")) % 3);
    playerSetNormalise((int)json_integer_value(json_object_get(o, "norm")) % 3);
    json_t *g = json_object_get(o, "gapless");
    playerSetGapless(!g || json_is_true(g));
    playerSetAutoqueue(!json_is_false(json_object_get(o, "autoqueue")));
    playerSetCrossfade(json_is_true(json_object_get(o, "xfade_on")) ? (int)json_integer_value(json_object_get(o, "xfade_s")) : 0);
    json_t *eq = json_object_get(o, "eq");
    float db[EQ_BANDS] = {0};
    for (int i = 0; i < EQ_BANDS && i < (int)json_array_size(eq); i++) db[i] = (float)json_number_value(json_array_get(eq, i));
    eqSet(db, json_is_true(json_object_get(o, "eq_on")));
    loadEqSlots(o);
    g_remote_ok = !json_is_false(json_object_get(o, "remote"));
    json_decref(o);
    LOG("core: settings of user %lld loaded", tidalUserId());
}

// After a sign-in, or at start: this user's settings, likes and last queue.
static void loadUser(void)
{
    g_user = tidalUserId();
    useBestQuality();
    loadAudioSettings();
    g_fav_due = true;  // likes load once the music is going (network: it slowed hand-overs)
    char rp[96];
    queuePath(rp, sizeof rp, g_user);
    playerRestore(rp);
}

static void saveQueue(void)
{
    if (!tidalSignedIn() || g_user != tidalUserId()) return;
    char rp[96];
    queuePath(rp, sizeof rp, g_user);
    playerSave(rp);
}

// The linked app signed in someone else (it then restores their queue and settings).
void coreAccountChanged(void)
{
    tidalReload();
    tidalClearFavorites();
    g_user = tidalUserId();
    LOG("core: the app changed the account to %lld", g_user);
    if (tidalSignedIn()) loadProfile(), g_fav_due = true;
}

// ---------------------------------------------------------------- /api/x/
static json_t *accountJson(void)
{
    json_t *o = json_object();
    json_object_set_new(o, "signed_in", json_boolean(tidalSignedIn()));
    json_object_set_new(o, "user", json_string(tidalUserName() ? tidalUserName() : ""));
    json_object_set_new(o, "lossless", json_boolean(tidalIsLossless()));
    mutexLock(&g_lock);
    json_object_set_new(o, "login", json_string(g_login_state == 1 ? "waiting" : g_login_state == 2 ? "failed" : ""));
    if (g_login_state == 1) {
        char url[160];
        snprintf(url, sizeof url, "%s%s", strncmp(g_login.url, "http", 4) ? "https://" : "", g_login.url);
        json_object_set_new(o, "url", json_string(url));
        json_object_set_new(o, "code", json_string(g_login.user_code));
    }
    if (g_login_state == 2) json_object_set_new(o, "error", json_string(g_login_err));
    mutexUnlock(&g_lock);
    return o;
}

static json_t *route(const char *method, const char *path, const char *query)
{
    bool post = !strcmp(method, "POST");
    if (!strcmp(path, "/api/x/info")) return json_pack("{s:s, s:b}", "version", APP_VERSION, "plugin", 1);
    if (!strcmp(path, "/api/x/account")) return accountJson();
    if (!strcmp(path, "/api/x/accounts")) {
        TidalAccount a[8];
        int n = tidalAccounts(a, 8);
        json_t *arr = json_array();
        for (int i = 0; i < n; i++)
            json_array_append_new(arr, json_pack("{s:I, s:s, s:s}", "id", (json_int_t)a[i].id, "name", a[i].name, "pic", a[i].pic));
        return json_pack("{s:o}", "accounts", arr);
    }
    if (!post) return NULL;
    if (!strcmp(path, "/api/x/login")) {
        TidalLogin l;
        bool ok = tidalLoginStart(&l);
        mutexLock(&g_lock);
        if (ok) {
            g_login = l;
            g_login_state = 1;
            g_login_next = armGetSystemTick() + armNsToTicks((u64)(l.interval ? l.interval : 3) * 1000000000ull);
        } else {
            g_login_state = 2;
            snprintf(g_login_err, sizeof g_login_err, "%s", l.error[0] ? l.error : "Couldn't reach TIDAL");
        }
        mutexUnlock(&g_lock);
        LOG("core: sign-in started from the phone: %s", ok ? "ok" : l.error);
        return accountJson();
    }
    if (!strcmp(path, "/api/x/logincancel")) {
        mutexLock(&g_lock);
        g_login_state = 0;
        mutexUnlock(&g_lock);
        return accountJson();
    }
    if (!strcmp(path, "/api/x/switch")) {
        const char *q = query ? strstr(query, "id=") : NULL;
        long long want = q ? atoll(q + 3) : 0;
        if (want <= 0) return json_pack("{s:s}", "error", "No account");
        g_switch_result = 0;
        g_switch_to = want;
        for (int i = 0; i < 200 && g_switch_to; i++) sleepMs(50);
        json_t *o = accountJson();
        if (g_switch_result < 0) json_object_set_new(o, "relogin", json_true());
        else if (tidalUserId() != want) json_object_set_new(o, "error", json_string("Couldn't switch: try again"));
        return o;
    }
    if (!strcmp(path, "/api/x/signout")) {
        g_signout_asked = true;  // the main loop does it (it owns the player)
        for (int i = 0; i < 40 && g_signout_asked; i++) sleepMs(50);
        return accountJson();
    }
    if (!strcmp(path, "/api/x/pause")) {
        g_pause_asked = true;
        return json_pack("{s:b}", "ok", 1);
    }
    return NULL;
}

// Polls a sign-in in progress (the main loop, every few seconds).
static void pollLogin(void)
{
    mutexLock(&g_lock);
    bool due = g_login_state == 1 && armGetSystemTick() >= g_login_next;
    TidalLogin l = g_login;
    mutexUnlock(&g_lock);
    if (!due) return;
    long long before = tidalUserId();
    int r = tidalLoginPoll(&l);
    mutexLock(&g_lock);
    if (g_login_state != 1) r = 0;  // cancelled meanwhile
    else if (r == 1) g_login_state = 0;
    else if (r < 0) {
        g_login_state = 2;
        snprintf(g_login_err, sizeof g_login_err, "%s", r == -2 ? "The code ran out. Try again." : l.error);
    } else
        g_login_next = armGetSystemTick() + armNsToTicks((u64)(l.interval ? l.interval : 3) * 1000000000ull);
    mutexUnlock(&g_lock);
    if (r == 1) {
        LOG("core: signed in as %lld (was %lld)", tidalUserId(), before);
        if (tidalUserId() != before) {
            saveQueue();
            playerStop();
            playerResetAccount();
            tidalClearFavorites();
            loadProfile();
            loadUser();
        }
    }
}

// ---------------------------------------------------------------- sockets
static bool initSockets(void)
{
    SocketInitConfig c = *socketGetDefaultInitConfig();
    c.tcp_tx_buf_size = 0x10000;
    c.tcp_rx_buf_size = 0x40000;
    c.tcp_tx_buf_max_size = 0x40000;
    c.tcp_rx_buf_max_size = 0x100000;
    c.udp_tx_buf_size = 0;
    c.udp_rx_buf_size = 0;
    c.sb_efficiency = 4;
    c.num_bsd_sessions = 6;
    c.bsd_service_type = BsdServiceType_Auto;
    Result rc = socketInitialize(&c);
    if (R_FAILED(rc)) LOG("core: sockets 0x%x", rc);
    return R_SUCCEEDED(rc);
}

// True while the SW2Tide app is open: it listens on this port of the console itself (a release
// answers nothing there; a developer build has its dev server on it).
static bool appOpen(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return false;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(APP_HARNESS_PORT)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool up = connect(s, (struct sockaddr *)&a, sizeof a) == 0;
    close(s);
    return up;
}

// ---------------------------------------------------------------- the loop
static volatile bool g_active;  // player and remote running (not handed to the app)
bool coreActive(void) { return g_active; }

// The resume flag is honoured only when it belongs to this boot: a flag left behind by a
// crash or hang must not start music at the next boot (Luke, 17 Dec). The core writes its
// process id (a live update keeps the process); the app writes an empty file at exit,
// which counts only right after a hand-over to it.
// How much of the heap is in use (newlib's view): logged at each start and stop (Luke asked)
static void logHeap(const char *when)
{
    struct mallinfo mi = mallinfo();
    LOG("core: heap %s: %u KB in use, %u KB free of %u KB", when, (unsigned)(mi.uordblks >> 10),
        (unsigned)(mi.fordblks >> 10), (unsigned)(mi.arena >> 10));
}

static u64 myPid(void)
{
    u64 pid = 0;
    svcGetProcessId(&pid, CUR_PROCESS_HANDLE);
    return pid;
}
static void writeResume(void)
{
    FILE *f = fopen(RESUME_FILE, "w");
    if (f) fprintf(f, "%llu", (unsigned long long)myPid()), fclose(f);
}
static bool takeResume(bool after_app)
{
    FILE *f = fopen(RESUME_FILE, "r");
    if (!f) return false;
    char buf[32] = "";
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    remove(RESUME_FILE);
    buf[n] = 0;
    bool ok = n ? strtoull(buf, NULL, 10) == myPid() : after_app;
    if (!ok) LOG("core: ignored a stale resume flag");
    return ok;
}

static bool startActive(bool after_app)
{
    if (!playerInit()) {
        LOG("core: no audio output");
        return false;
    }
    if (tidalSignedIn()) loadUser();
    if (takeResume(after_app)) {  // a live update, or the app closed while playing: carry on
        PlayerStatus ps;
        playerStatus(&ps);
        if (ps.state == PLAYER_PAUSED) playerToggle();
    }
    remoteSetPage((const char *)asset_remote_html, asset_remote_html_size);
    remoteSetRoute(route);
    remoteInit();
    g_active = true;
    LOG("core: playing and serving the phone page");
    logHeap("playing");
    return true;
}

static void stopActive(void)
{
    if (!g_active) return;
    logHeap("stopping");
    saveQueue();
    playerExit();  // the audio is free before the server goes: the app waits for the server
    remoteExit();
    g_active = false;
}

static void takeCommands(void)
{
    static RemoteUi ui;  // (big: the preset names)
    int m = g_eq_slot;
    ui = (RemoteUi){.screen = "plugin", .headless = true, .eq_on = m >= 0 && g_eqs[m].on, .eq_preset = eqPresetNow(m),
                    .eq_out = m == 2 ? "Headphones" : m == 1 ? "Docked" : m == 0 ? "Handheld" : ""};
    for (int p = 0; p < EQ_PRESET_COUNT + g_eq_saved_n && p < REMOTE_EQ_MAX; p++)
        snprintf(ui.eq_names[ui.eq_count++], sizeof ui.eq_names[0], "%s", p < EQ_PRESET_COUNT ? EQ_PRESETS[p].name : g_eq_saved[p - EQ_PRESET_COUNT].name);
    remoteSetUi(&ui);
    RemoteCmd c;
    for (int n = 0; n < 8 && remoteTake(&c); n++) {
        switch (c.op) {
        case RC_TOGGLE: playerToggle(); break;
        case RC_NEXT: playerNext(); break;
        case RC_PREV: playerPrev(); break;
        case RC_SEEK: playerSeek(c.t); break;
        case RC_SHUFFLE: {
            PlayerStatus ps;
            playerStatus(&ps);
            playerSetShuffle(c.a < 0 ? !ps.shuffle : c.a != 0);
            break;
        }
        case RC_REPEAT: {
            PlayerStatus ps;
            playerStatus(&ps);
            playerSetRepeat(c.a < 0 || c.a > 2 ? (ps.repeat + 1) % 3 : c.a);
            break;
        }
        case RC_LIKE:
        case RC_LIKE_ITEM: {
            Item it = c.item;
            if (c.op == RC_LIKE) {
                PlayerStatus ps;
                playerStatus(&ps);
                it = ps.track;
                it.kind = ITEM_TRACK;
            }
            if (!it.id[0]) break;
            bool on = !tidalIsFav(it.kind, it.id);
            tidalFavMark(it.kind, it.id, on);
            char err[160];
            if (!tidalSetFav(it.kind, it.id, on, err, sizeof err)) tidalFavMark(it.kind, it.id, !on), LOG("core: like failed: %s", err);
            break;
        }
        case RC_Q_JUMP: playerQueueJump(c.a, c.b); break;
        case RC_Q_REMOVE: playerQueueRemove(c.a, c.b); break;
        case RC_Q_MOVE: playerQueueMove(c.a, c.b, c.c < 0 ? -1 : 1); break;
        case RC_Q_NEXT: playerQueueNext(c.a, c.b, c.item.id); break;
        case RC_Q_CLEAR: playerQueueClear(); break;
        case RC_PLAY_LIST:
            if (c.a >= 0) playerSetShuffle(c.a != 0);
            playerPlayList(c.items, c.count, c.b);
            playerSetContextName(c.s);
            break;
        case RC_ADD: playerQueueAdd(c.items, c.count, c.a != 0); break;
        case RC_EQ: eqFromPhone(c.a, c.b != 0); break;
        default: break;  // views and visualisers need the app's screen
        }
        free(c.items);
    }
}

static int leave(int code, bool sockets)
{
    LOG("core: returning to the wrapper (%d)", code);
    { FILE *g = fopen(GUARD_FILE, "w"); if (g) fclose(g); }
    tidalNewForYouStop();
    netExit();
    if (sockets) socketExit();
    nifmExit();
    timeExit();
    coreLogClose();  // nothing touches sdmc: after this
    fsdevUnmountAll();
    fsExit();
    smExit();
    return code;
}

int main(int argc, char **argv)
{
    (void)argc, (void)argv;
    if (R_FAILED(smInitialize())) return 1;
    FsFileSystem sd;
    if (R_FAILED(fsInitialize()) || R_FAILED(fsOpenSdCardFileSystem(&sd))) {
        smExit();
        return 1;
    }
    fsdevMountDevice("sdmc", sd);
    if (R_SUCCEEDED(timeInitialize())) __libnx_init_time();
    mkdir(APP_DIR, 0777);
    coreLogOpen();
    {
        u64 mask = 0, used = 0, total = 0;
        svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        LOG("SW2Tide " APP_VERSION " background player, heap %u MB, cores 0x%llx, memory %llu of %llu KB",
            (unsigned)(g_heap_size >> 20), (unsigned long long)mask, (unsigned long long)(used >> 10),
            (unsigned long long)(total >> 10));
    }
    { FILE *f = fopen(RUNNING_FILE, "w"); if (f) fprintf(f, "%s\n", APP_VERSION), fclose(f); }
    remove(STOP_FILE);
    if (!initSockets()) return leave(1, false);
    nifmInitialize(NifmServiceType_User);
    netInit();
    mutexInit(&g_lock);
    // Reloaded for a hand-over (see below): wait until the app has closed and stayed closed
    // before anything else, so the two never work on the session or the audio together.
    bool handed = false;
    {
        FILE *f = fopen(HANDED_FILE, "r");
        if (f) {
            char buf[32] = "";
            size_t n = fread(buf, 1, sizeof buf - 1, f);
            fclose(f);
            remove(HANDED_FILE);
            buf[n] = 0;
            handed = n && strtoull(buf, NULL, 10) == myPid();
        }
    }
    if (handed) {
        LOG("core: reloaded fresh for the app, waiting for it to close");
        sleepMs(8000);
        for (int closed = 0; closed < 12;) {  // 3 s closed in a row
            if (exists(STOP_FILE) || exists(RESTART_FILE)) break;
            closed = appOpen() ? 0 : closed + 1;
            sleepMs(250);
        }
        LOG("core: the app closed, taking over again");
    }
    bool signed_in = tidalInit();
    LOG("core: signed in %d (%s)", signed_in, tidalUserName() ? tidalUserName() : "");
    if (signed_in) loadProfile();
    remove(GUARD_FILE);  // started: from here a console restart loads the core again
    coreLinkStart();  // the app links to us when it opens (it answers only while we play)

    u64 handed_at = handed ? armGetSystemTick() - armNsToTicks(9000000000ULL) : 0;  // (already waited)
    bool closed_ok = handed;  // the wait above already saw it closed for 3 s: no second wait (Luke: 6 s gap)
    for (int tick = 0;; tick++) {
        if (exists(STOP_FILE)) {
            remove(STOP_FILE);
            LOG("core: stop asked");
            break;
        }
        if (exists(RESTART_FILE)) {  // a new core file: the wrapper loads it once we return
            LOG("core: restart asked");
            if (g_active) {
                PlayerStatus ps;
                playerStatus(&ps);
                if (ps.state == PLAYER_PLAYING || ps.state == PLAYER_LOADING) {
                    writeResume();
                }
            }
            break;
        }
        if (!g_active) {
            // Handed to the app (or not started yet): start once it has closed.
            bool waited = !handed_at || armTicksToNs(armGetSystemTick() - handed_at) > 8000000000ULL;  // the app's dev server is up before it asks
            // The app's server closes before the app has finished exiting: taking the audio
            // a moment after it closed hung the whole console (17 Dec), so wait until it has
            // stayed closed for 3 s.
            static u64 closed_at;
            bool closed = waited && !appOpen();
            if (g_link_start) {  // the app links (it hasn't taken the audio): start now
                LOG("core: the app is linking: starting for it");
                closed_ok = false;
                handed_at = 0;
                if (!startActive(false)) sleepMs(1000);
                continue;
            }
            if (!closed) closed_at = 0;
            else if (!closed_at) closed_at = armGetSystemTick();
            if (closed && (closed_ok || armTicksToNs(armGetSystemTick() - closed_at) > 3000000000ULL)) {  // (always: also an app open as we start)
                closed_at = 0;
                if (handed_at && !closed_ok) LOG("core: the app closed, taking over again");
                closed_ok = false;
                bool after_app = handed_at != 0;
                handed_at = 0;
                if (!startActive(after_app)) {
                    sleepMs(5000);
                    continue;
                }
            } else {
                sleepMs(250);  // notice the app closing quickly
                continue;
            }
        }
        if (g_pause_asked) {
            g_pause_asked = false;
            sleepMs(40);  // the answer leaves first
            LOG("core: the app is starting: handing over");
            {
                PlayerStatus ps;  // the app carries on playing if we were
                playerStatus(&ps);
                if (ps.state == PLAYER_PLAYING || ps.state == PLAYER_LOADING) {
                    FILE *f = fopen(APP_DIR "/app-resume", "w");
                    if (f) fclose(f);
                }
            }
            // Hand over with a fresh core: re-starting the player in this one ran short of
            // memory and took the whole console down twice (17 Dec), so the wrapper loads the
            // core again, with a clean heap, and that one waits for the app to close.
            stopActive();
            {
                FILE *f = fopen(HANDED_FILE, "w");
                if (f) fprintf(f, "%llu", (unsigned long long)myPid()), fclose(f);
                f = fopen(RESTART_FILE, "w");
                if (f) fclose(f);
            }
            LOG("core: reloading for a clean start after the app");
            break;
        }
        if (g_switch_to) {
            long long want = g_switch_to;
            g_switch_result = tidalSwitchTo(want);  // (nothing changes unless it worked)
            if (g_switch_result > 0) {
                saveQueue();
                playerStop();
                playerResetAccount();
                tidalClearFavorites();
                loadProfile();
                loadUser();
            }
            LOG("core: switch account from the phone: %d", g_switch_result);
            g_switch_to = 0;
        }
        if (g_signout_asked) {
            saveQueue();
            playerStop();
            playerResetAccount();
            tidalSignOut();
            tidalClearFavorites();
            g_user = 0;
            LOG("core: signed out from the phone");
            g_signout_asked = false;
        }
        // The linked app serves the phone page while it is open (it has the screens).
        if (g_link_up && !g_link_page_off) {
            remoteExit();
            g_link_page_off = true;
        } else if (!g_link_up && g_link_page_off) {
            remoteSetPage((const char *)asset_remote_html, asset_remote_html_size);  // (remoteExit forgets it)
            remoteSetRoute(route);
            remoteInit();
            g_link_page_off = false;
            LOG("core: serving the phone page again");
            reloadEqSlots();  // the app may have changed them
        }
        remoteSetEnabled(g_remote_ok);
        takeCommands();
        pollLogin();
        if (g_fav_due) g_fav_due = false, tidalFavLoad();
        sleepTimerCheck();
        if (!g_link_up && tick % 20 == 0) eqFollowOutput();  // (linked: the app does it)
        if (tick % 600 == 599) saveQueue();  // once a minute, in case the console is switched off
        sleepMs(g_link_up && !g_link_page_off ? 10 : 100);
    }
    coreLinkStop();
    g_link_page_off = false;
    stopActive();
    return leave(0, true);
}
