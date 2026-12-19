// The link between the app and the background player (plugin/), Luke 17 Dec: when the
// plugin is installed it is the only player. The app's player.c calls are sent to it over
// a socket on the console itself, and it sends back what is playing, the queue and the
// sound (for the visualisers), so opening or closing the app never stops the music.
//
// Frames both ways: LinkHead, then len bytes.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "player.h"

#define LINK_PORT 28310
#define LINK_PROTO 4

typedef struct {
    uint32_t op, len;
} LinkHead;

enum {
    // app -> plugin
    LK_HELLO = 1,  // LinkHello
    LK_CALL,       // LinkCall, then Item[nitems]
    // plugin -> app
    LK_WELCOME,    // LinkHello (the plugin's): the link is up
    LK_RET,        // LinkRet: a call has been done (status and queue frames sent before it)
    LK_STATUS,     // PlayerStatus
    LK_QUEUE,      // uint32 nu, nc, then Item[nu + nc] (the user's queue, then what's next)
    LK_SAMPLES,    // int32 rate, n, then int16[n] (mono, the newest last)
};

typedef struct {
    uint32_t proto, item_size, status_size;
    char version[32];
} LinkHello;

enum {
    LF_PLAYLIST = 1, LF_TOGGLE, LF_NEXT, LF_PREV, LF_STOP, LF_RESET, LF_SEEK, LF_QUALITY, LF_SHUFFLE,
    LF_GAPLESS, LF_XFADE, LF_REPEAT, LF_NORM, LF_CONTEXT, LF_QADD, LF_QJUMP, LF_UNDODROP, LF_QUNDO,
    LF_PEEK, LF_QREMOVE, LF_QNEXT, LF_QMOVE, LF_QCLEAR, LF_SAVE, LF_RESTORE, LF_EQ,
    LF_SAMPLES,  // a: how many samples the app wants (no answer)
    LF_AUTOQ, LF_SLEEP,
    LF_QREMOVETAG,  // t: the tag
};

typedef struct {
    uint32_t fn, seq;
    int32_t a, b, c;
    double t;
    float f[16];
    char s[256];
    uint32_t nitems;
} LinkCall;

typedef struct {
    uint32_t seq;
    int32_t ret;
    Item item;
} LinkRet;

#ifndef SW2_PLUGIN
// The app's side (link.c).
bool linkConnect(void);  // true: the plugin plays from now on
bool linkOn(void);
void linkClose(void);    // the app is closing: the plugin carries on as it is
void linkTick(void);     // each frame, once linked: links again if sleep broke it
int linkCall(const LinkCall *c, const Item *items, Item *ret_item);
void linkStatus(PlayerStatus *out);
unsigned linkQueueSeq(void);  // changes each time the plugin sends the queue
int linkQueueItems(int section, int offset, Item *out, int max);
int linkSamples(float *out, int n);
#endif
