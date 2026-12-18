// Phone remote: a small web page, served on the local network, that drives SW2Tide
// from a phone or computer on the same Wi-Fi (http://<console ip>/, or :8080 when port
// 80 can't be had). The page and its JSON API run on the remote's own threads; anything
// that changes the app (playback, the queue, likes, which screen is shown) is handed to
// the main loop as a RemoteCmd, which takes them with remoteTake each frame.
//
//   GET  /                      the page (romfs:/remote.html)
//   GET  /api/state             what's playing, position, shuffle/repeat, screen, visualiser
//   GET  /api/queue             the user's queue and what's next from the list
//   GET  /api/list?src=...      a list: tracks albums artists playlists mixes recent home0
//                               home1 album playlist mix artist top radio aradio page (with id=)
//                               or search (with q=, t= SEARCH_* bits); off= n= pages it
//   POST /api/radio?track= or ?artist=    plays that radio
//   POST /api/play?src=&id=&i=&shuffle=   plays that list from item i (-1: the top)
//   POST /api/add?src=&id=&i=&next=       queues item i (albums, playlists, mixes: their
//                               tracks) or with i=-1 the whole list; next=1 plays next
//   POST /api/cmd?op=...        toggle next prev seek(t) shuffle repeat like likeitem(k,id)
//                               view(v=player|lyrics|vis|close) vis(style) vislyrics(on) visshufmin(a)
//                               qjump/qremove/qnext(s,i) qmove(s,i,dir) qclear
#pragma once
#include <stdbool.h>

#include "tidal.h"

#define REMOTE_PORT 80
#define REMOTE_PORT_ALT 8080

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
} RemoteOp;

enum { RV_PLAYER, RV_LYRICS, RV_VIS, RV_CLOSE };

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
// Settings > Phone remote: off closes the server.
void remoteSetEnabled(bool on);
