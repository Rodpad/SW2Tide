#pragma once
#include <stdbool.h>

#include "tidal.h"

typedef enum { PLAYER_STOPPED, PLAYER_LOADING, PLAYER_PLAYING, PLAYER_PAUSED, PLAYER_ERROR } PlayerState;

typedef struct {
    PlayerState state;
    Item track;  // the one playing (or loading)
    double position, duration;
    char codec[16];    // "FLAC", "AAC"
    char format[64];   // "24-bit / 96 kHz" or "320 kbps / 44.1 kHz"
    char quality[32];  // TIDAL's label: LOSSLESS, HI_RES_LOSSLESS, HIGH
    char error[256];
    int index, count;  // place in the queue
    int buffered_pct;  // how much of the track has been downloaded
    bool seeking;
    bool shuffle;
    int repeat;  // REPEAT_OFF, REPEAT_ALL, REPEAT_ONE
    bool from_queue;    // the track playing came from the user's queue ("Next in queue")
    int queue_count;    // tracks waiting in the user's queue
    char context[128];  // what the list being played is called ("Playing from")
    bool ended;         // the queue ran out on its own (not stopped by the user)
    int sleep_min;      // the sleep timer as it was set, in minutes (0 = off)
    int sleep_left;     // seconds until it ends
    int sleep_fired;    // goes up when it ends (the music has faded out and paused)
    int sleep_failed;   // goes up when the background player could not put the console to sleep (the app does it)
} PlayerStatus;

enum { REPEAT_OFF, REPEAT_ALL, REPEAT_ONE };
enum { NORM_OFF, NORM_TRACK, NORM_ALBUM };

bool playerInit(void);
void playerExit(void);

// Plays tracks (ITEM_TRACK only; others are skipped) from start; start -1 begins the
// play order (with shuffle on, a random track).
void playerPlayList(const Item *items, int count, int start);
// Names the list just given to playerPlayList (shown as "Next from: name").
void playerSetContextName(const char *name);

// The play queue, as TIDAL has it: the list being played (the context) and the user's
// queue. Tracks in the user's queue play before the context goes on, from where it was.
// Shuffle and repeat apply to the context only.
enum { QUEUE_USER, QUEUE_CONTEXT };
// next: in front of the user's queue ("Play next"), else at its end ("Add to queue").
// Only available tracks are taken; returns how many were added.
int playerQueueAdd(const Item *items, int count, bool next);
// Copies up to max items of a section from offset (QUEUE_CONTEXT: only those still to
// come, in play order); returns how many the section has.
int playerQueueItems(int section, int offset, Item *out, int max);
void playerQueueJump(int section, int index);  // plays it (user queue: drops those before it)
void playerQueueRemove(int section, int index);
// Takes the track with this tag (Item.updated, a party guest's song) out of the user's queue, wherever
// it has got to by now. false: it isn't waiting any more. Leaves the undo of the last remove alone.
bool playerQueueRemoveTag(long long tag);
void playerQueueMove(int section, int index, int dir);  // -1 up, 1 down
void playerQueueClear(void);
// Puts the queue back as it was before the last playerQueueRemove or playerQueueClear, if the
// same track is still playing. false: nothing to undo, or too late.
bool playerQueueUndo(void);
void playerUndoDrop(void);
// What plays after this track (the user's queue first), without moving to it.
bool playerPeekNext(Item *out);  // empties the user's queue and the rest of the list; the track playing goes on
// The queue, the track playing and its place, kept between runs. playerRestore shows the
// track paused there (it opens when Play is pressed); false if there was nothing to restore.
void playerSave(const char *path);
bool playerRestore(const char *path);
// Shuffle keeps the current track playing and shuffles the rest around it.
void playerSetShuffle(bool on);
void playerSetRepeat(int mode);
// Gapless: the next track is opened before this one ends, so nothing is lost between them.
void playerSetGapless(bool on);
// Crossfade: seconds the end of a track overlaps the next (0 = off); not between consecutive
// tracks of one album, which play gapless.
void playerSetCrossfade(int seconds);
// Volume levelling from TIDAL's ReplayGain: NORM_OFF, NORM_TRACK or NORM_ALBUM.
void playerSetNormalise(int mode);
// Autoqueue: when the list ends, the radio of its last track's artist carries on.
void playerSetAutoqueue(bool on);
// Sleep timer, from now (0 = off): the music fades out over the last 5 minutes, then pauses.
void playerSetSleep(int seconds);
void playerSleepFailed(void);  // the background player, when it can't put the console to sleep
void playerToggle(void);
void playerNext(void);
void playerPrev(void);
void playerStop(void);
void playerResetAccount(void);
bool playerQueueNext(int section, int index, const char *id);
void playerSeek(double seconds);
void playerSetQuality(const char *quality);  // LOSSLESS (default), HIGH, HI_RES_LOSSLESS
void playerStatus(PlayerStatus *out);
void playerProbeAudio(void);  // logs what the audio services offer

// The n most recent mono samples (-1..1) at the point that is being heard now.
// Returns the output sample rate.
int playerSamples(float *out, int n);
unsigned playerQueueHash(void);  // changes whenever the queue does
