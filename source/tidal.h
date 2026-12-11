// The parts of TIDAL's (unofficial, undocumented) API that the player needs.
// It can change without notice; every call logs what went wrong.
#pragma once
#include <stdbool.h>

typedef enum { ITEM_TRACK, ITEM_ALBUM, ITEM_PLAYLIST, ITEM_MENU, ITEM_ARTIST } ItemKind;

typedef struct {
    ItemKind kind;
    char id[64];
    char title[192];
    char subtitle[192];
    char cover[64];  // image id (a UUID), "" if none
    int duration;    // seconds, tracks only
    bool available;
    char artist[96];
    char album[128];
    long long added;    // when it was favourited / added, as YYYYMMDDhhmmss (0 = unknown)
    long long updated;  // playlists: last change, YYYYMMDDhhmmss
    int released;       // albums: YYYYMMDD
    int order;          // position as TIDAL listed it
    char album_id[24];  // tracks: their album; albums: themselves
    long long played;   // filled in by the UI from its play history (unix time, 0 = never)
    int track_no, disc; // tracks: position on the album and disc (0 = unknown)
} Item;

typedef struct {
    Item *items;
    int count;
    int total;  // as the server reports, may be more than count
    char error[256];
} ItemList;

void itemListFree(ItemList *l);

typedef struct {
    char device_code[128];
    char user_code[32];
    char url[128];  // where to type the code, e.g. link.tidal.com/ABCDE
    int interval;
    int expires_in;
    char error[256];
} TidalLogin;

typedef struct {
    char **urls;  // played one after the other (DASH: init segment then media segments)
    int url_count;
    double *seg_start;  // DASH: start time (s) of each media segment (urls[i + 1]); NULL otherwise
    char codec[32];
    char quality[32];  // LOSSLESS, HIGH, HI_RES_LOSSLESS...
    int bit_depth, sample_rate;
    // ReplayGain from TIDAL, in dB, and peak (1.0 = full scale); has_* false when missing.
    float track_gain, track_peak, album_gain, album_peak;
    bool has_track_gain, has_album_gain;
    char error[256];
} TidalStream;

void tidalStreamFree(TidalStream *s);

bool tidalInit(void);  // loads the saved session; true if signed in
bool tidalSignedIn(void);
const char *tidalUserName(void);
// Fetches the TIDAL profile's display name (also kept as tidalUserName) and its
// picture URL (empty if none). Network: call off the UI thread.
bool tidalLoadProfile(char *name, int name_size, char *pic_url, int pic_size);
void tidalSignOut(void);

// Sign-in through a browser (PKCE), kept as a fallback: a URL to open, then the
// address of the page the browser ends on ("Oops"), which carries the code.
void tidalPkceUrl(char *out, int out_size);
bool tidalPkceFinish(const char *redirect_url, char *err, int err_size);
bool tidalIsLossless(void);  // signed in with a client TIDAL gives FLAC / hi-res

bool tidalLoginStart(TidalLogin *out);
// 1 signed in, 0 still waiting, -1 failed, -2 code expired (login->error says why).
int tidalLoginPoll(TidalLogin *login);

// Lists fetch page by page; progress (if set) is called from the fetching thread
// with everything so far, in order, after each page that arrives.
typedef void (*TidalProgress)(const ItemList *sofar, void *ctx);
void tidalSetProgress(TidalProgress fn, void *ctx);

bool tidalFavoriteTracks(ItemList *out);
bool tidalFavoriteAlbums(ItemList *out);
bool tidalPlaylists(ItemList *out);
bool tidalAlbumTracks(const char *album_id, ItemList *out);
bool tidalPlaylistTracks(const char *uuid, ItemList *out);
// An artist's page: top 10 tracks, a "More top tracks" ITEM_MENU (id = artist id)
// when there are more, then albums and EPs/singles, newest first.
bool tidalArtist(const char *artist_id, ItemList *out);
// All of an artist's top tracks.
bool tidalArtistTopTracks(const char *artist_id, ItemList *out);
bool tidalSearch(const char *query, ItemList *out);
// TIDAL's own "Recently played" (from the home page), newest first.
bool tidalRecentlyPlayed(ItemList *out);

// quality: "LOSSLESS", "HIGH" or "HI_RES_LOSSLESS". Falls back to lower ones.
bool tidalStreamInfo(const char *track_id, const char *quality, TidalStream *out);

// https URL of a cover image at size x size (80, 160, 320, 640, 1280).
void tidalCoverUrl(const char *cover, int size, char *out, int out_size);

// Favourites (likes). tidalFavLoad fetches every favourite id (network); tidalIsFav
// asks the in-memory copy, which tidalSetFav (network) and tidalFavMark keep current.
bool tidalFavLoad(void);
bool tidalIsFav(ItemKind kind, const char *id);  // ITEM_TRACK, ITEM_ALBUM or ITEM_PLAYLIST
void tidalFavMark(ItemKind kind, const char *id, bool on);
bool tidalSetFav(ItemKind kind, const char *id, bool on, char *err, int err_size);
// The calling thread's list fetches don't report to the progress callback.
void tidalQuietThread(void);
// The user's own playlists (the ones they can add to), newest first.
bool tidalMyPlaylists(ItemList *out);
// Adds tracks (comma-separated ids) to a playlist, skipping ones already there.
bool tidalPlaylistAdd(const char *uuid, const char *track_ids, char *err, int err_size);
bool tidalPlaylistCreate(const char *title, char *uuid, int uuid_size, char *err, int err_size);
