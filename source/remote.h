// Phone remote: a small web page, served on the local network, that drives SW2Tide
// from a phone or computer on the same Wi-Fi (http://<console ip>/, or :8433 when port
// 80 can't be had). The page and its JSON API run on the remote's own threads; anything
// that changes the app (playback, the queue, likes, which screen is shown) is handed to
// the main loop as a RemoteCmd, which takes them with remoteTake each frame.
//
//   GET  /                      the page (romfs:/remote.html)
//   GET  /api/state             what's playing, position, shuffle/repeat, screen, visualiser
//   GET  /api/queue             the user's queue and what's next from the list
//   GET  /api/list?src=...      a list: tracks albums artists playlists mixes recent home0
//                               home1 album playlist mix artist top radio aradio page (with id=)
//                               or search (with q=, t= SEARCH_* bits); off= n= pages it,
//                               find= only the rows with that word (play and add take it too)
//   POST /api/radio?track= or ?artist=    plays that radio
//   POST /api/play?src=&id=&i=&shuffle=   plays that list from item i (-1: the top)
//   POST /api/add?src=&id=&i=&next=       queues item i (albums, playlists, mixes: their
//                               tracks) or with i=-1 the whole list; next=1 plays next
//   POST /api/cmd?op=...        toggle next prev seek(t) shuffle repeat like likeitem(k,id)
//                               view(v=player|lyrics|vis|close) vis(style) vislyrics(on) visshufmin(a)
//                               qjump/qremove/qnext(s,i) qmove(s,i,dir) qclear qundo
//                               volume(a) sleep(a minutes, 0 off) eq(on=0|1 or p=preset)
//   GET  /api/myplaylists       the user's own playlists (to add to)
//   POST /api/pledit?op=&pl=    the user's own playlists: remove(id,pos) insert(id,at: undoes it)
//                               move(id,pos,to) rename(name); pos and to are places among its tracks
//   POST /api/pladd?k=&id=&pl=  adds a track, or an album's, playlist's or mix's tracks, to
//                               playlist pl, or to a new one called name=
#pragma once
#include <stdbool.h>

#include "tidal.h"

#define REMOTE_PORT 80
#define REMOTE_PORT_ALT 8433  // another web server has port 80 (Luke 18 Dec)

typedef enum {
    RC_TOGGLE,
    RC_NEXT,
    RC_PREV,
    RC_SEEK,       // t
    RC_SHUFFLE,    // a: 0 off, 1 on, -1 flip
    RC_REPEAT,     // a: mode, -1 the next one
    RC_LIKE,       // the track playing
    RC_LIKE_ITEM,  // item
    RC_VIEW,       // a: RV_*
    RC_VIS_STYLE,  // a
    RC_VIS_LYRICS, // a: 0 off, 1 on, -1 flip
    RC_VIS_SHUF_MIN, // a: visualiser shuffle interval in minutes, 0 each song
    RC_Q_JUMP,     // a section, b index
    RC_Q_REMOVE,   // a section, b index
    RC_Q_MOVE,     // a section, b index, c dir
    RC_Q_NEXT,     // a section, b index, item.id
    RC_Q_CLEAR,
    RC_PLAY_LIST,  // items/count from b (-1: the top), a: 1 shuffle, 0 in order, -1 as set; s: its name
    RC_ADD,        // items/count, a: 1 play next
    RC_EQ,         // a: a preset (REMOTE_EQ_MAX names in RemoteUi), or -1: just on (b 1) or off (b 0)
} RemoteOp;

enum { RV_PLAYER, RV_LYRICS, RV_VIS, RV_CLOSE };

#define REMOTE_EQ_MAX 20

typedef struct {
    RemoteOp op;
    int a, b, c;
    double t;
    char s[200];
    Item item;
    Item *items;  // malloc'd: the taker frees it
    int count;
} RemoteCmd;

// What the main loop shows, for /api/state (set each frame).
typedef struct {
    const char *screen;  // "browse", "player", "vis", "lyrics", "queue", "eq", "login"
    int vis_style;
    bool vis_lyrics;
    int vis_shuf_min;  // visualiser shuffle: minutes, 0 each song
    bool autoqueue;
    bool headless;  // the background plugin: no screen, so no player/lyrics/visualiser views
    // The equaliser of the output in use: on, which preset its bands are (-1 none), the presets.
    bool eq_on;
    int eq_preset, eq_count;
    char eq_names[REMOTE_EQ_MAX][40];
    const char *eq_out;  // "Handheld", "Docked", "Headphones" ("" unknown); a literal
} RemoteUi;

void remoteInit(void);
void remoteExit(void);
void remoteSetVisNames(const char *const *names, int count);
void remoteSetUi(const RemoteUi *ui);
// The next command from the phone, if one is waiting (the caller frees out->items).
bool remoteTake(RemoteCmd *out);
// The address to open on the phone ("http://192.168.0.10"), or "" while offline.
const char *remoteUrl(void);
// For the background plugin (plugin/core_main.c), before remoteInit:
// the page itself (it has no romfs), and extra JSON endpoints. The route runs on the
// remote's fetch thread (it may use the network) for any /api/ path the remote does
// not know; it returns the reply, or NULL for a 404.
#include <jansson.h>
typedef json_t *(*RemoteRoute)(const char *method, const char *path, const char *query);
void remoteSetPage(const char *html, size_t len);
void remoteSetRoute(RemoteRoute fn);
// Party mode (Settings > Controls): anyone opening the page is a guest, who can look for music
// and add single songs to the queue, nothing else; the admin password gives full control back.
// Kept in party.json, which the app and the background plugin share. The server decides what a
// guest may do (guestMay in remote.c); the page only hides the rest.
//   POST /api/party/login (pw= in the body)   a cookie makes that browser an admin
//   POST /api/party/logout
bool remotePartyOn(void);
void remotePartySet(bool on);  // off signs every admin out
bool remotePartyHasPassword(void);
bool remotePartySetPassword(const char *pw);  // signs every admin out
// How many songs each guest may queue in a stretch of time (Luke, 18 Dec): which 0 is Add to
// queue, 1 Play next. Off: as many as they like. Admins set it here or from their phone.
//   GET  /api/party/mine     a guest's own songs: where they are in the queue, when they play or played
//   POST /api/party/limits   add_on, add_n, add_mins, next_on, next_n, next_mins (admins)
typedef struct {
    bool on;
    int n, mins;  // n songs every mins minutes
} PartyLimit;
#define PARTY_MINS_MAX 720  // (songs are remembered for 12 hours after they play)
PartyLimit remotePartyLimit(int which);
void remotePartySetLimit(int which, PartyLimit l);
// Who queued a track (Item.updated carries its tag): the name they gave, or "a guest". false: not a guest's.
//   POST /api/party/name   the guest's name cookie (sw2name) onto the songs they already queued
bool remoteQueuedBy(const Item *it, char *out, size_t size);
// Guests' own songs, and what admins can stop (Luke, 19 Dec):
//   POST /api/party/remove    id= (pid in /api/party/mine): takes the guest's own waiting song out
//   GET  /api/party/guests    who has queued songs, who is blocked, whether explicit songs are (admins)
//   POST /api/party/block     p= (from /guests), drop=1 takes their waiting songs out too (admins)
//   POST /api/party/unblock   id= (admins)
//   POST /api/party/explicit  block=0|1: guests can't queue explicit songs (admins)
// Blocks last until party mode is turned off.
// Seconds of music waiting after the track playing (the user's queue and the rest of the list).
int remoteQueueSeconds(void);
// Settings > Phone remote: off closes the server.
void remoteSetEnabled(bool on);
