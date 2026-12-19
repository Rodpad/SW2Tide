// The parts of TIDAL's (unofficial, undocumented) API that the player needs.
// It can change without notice; every call logs what went wrong.
#pragma once
#include <stddef.h>
#include <stdbool.h>

// ITEM_MIX: a TIDAL mix or radio (its tracks come from tidalMixTracks). ITEM_HEADER: a row title on Home.
typedef enum { ITEM_TRACK, ITEM_ALBUM, ITEM_PLAYLIST, ITEM_MENU, ITEM_ARTIST, ITEM_MIX, ITEM_HEADER } ItemKind;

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
    bool explicit_lyrics;  // tracks (sits in what was padding, so saved queues still fit)
    long long added;    // when it was favourited / added, as YYYYMMDDhhmmss (0 = unknown)
    long long updated;  // playlists: last change, YYYYMMDDhhmmss
    int released;       // albums: YYYYMMDD
    int order;          // position as TIDAL listed it
    char album_id[24];  // tracks: their album; albums: themselves
    char artist_id[24]; // tracks and albums: the main artist
    long long played;   // filled in by the UI from its play history (unix time, 0 = never)
    int track_no;       // tracks: position on the album (0 = unknown)
    short disc;         // tracks: disc (0 = unknown)
    short popularity;   // TIDAL's popularity, 0-100 (0 = unknown); shares disc's old int, so Item keeps its size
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
bool tidalReload(void);  // loads it again (another process signed in)
bool tidalSignedIn(void);
long long tidalUserId(void);
void tidalClearFavorites(void);
const char *tidalUserName(void);
const char *tidalUserPicture(void);
typedef struct {
    long long id;
    char name[96];
    char pic[320];
} TidalAccount;
int tidalAccounts(TidalAccount *out, int max);  // remembered accounts but the current one
int tidalSwitchTo(long long id);  // a remembered account, checked: 1 ok, -1 signed out by TIDAL, 0 failed  // from the last tidalLoadProfile ("" if none)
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
void tidalAlbumRows(const char *album_id, ItemList *out);  // TIDAL's rows under an album: more by them, related
bool tidalPlaylistTracks(const char *uuid, ItemList *out);
// An artist's page in rows (ITEM_HEADER ids "top", "albums", "singles"): top 10 tracks and a "More top tracks" ITEM_MENU (id = artist id)
// when there are more, then albums and EPs/singles, newest first.
bool tidalArtist(const char *artist_id, ItemList *out);
// Every artist of a track or album (an Item only holds the first one's id): how many, 0 if it
// failed. Asks TIDAL once for each, then remembers. Blocks.
#define ARTISTS_MAX 8
typedef struct { char id[24], name[96], cover[64]; } ArtistRef;
int tidalArtistsOf(ItemKind kind, const char *id, ArtistRef out[ARTISTS_MAX]);
// All of an artist's top tracks.
bool tidalArtistTopTracks(const char *artist_id, ItemList *out);
// Tracks like this one (TIDAL's track radio).
bool tidalTrackRadio(const char *track_id, ItemList *out);
// The artist's radio (v1 radio, else their ARTIST_MIX).
bool tidalArtistRadio(const char *artist_id, ItemList *out);
// A track's lyrics: plain text and synced "[mm:ss.xx] line" rows (either may be NULL; free them).
bool tidalLyrics(const char *track_id, char **plain, char **synced, char *err, size_t err_size);
// types: SEARCH_* bits, the kinds of result wanted (0 = all).
enum { SEARCH_ARTISTS = 1, SEARCH_ALBUMS = 2, SEARCH_TRACKS = 4, SEARCH_PLAYLISTS = 8, SEARCH_ALL = 15 };
bool tidalSearch(const char *query, int types, ItemList *out);
// Text pages (malloc'd; NULL on failure, with err saying why). Network: off the UI thread.
// The bio is paragraphs. Credits are lines: \x01 starts a heading, else "Role\tNames".
char *tidalArtistBio(const char *artist_id, char *err, int err_size);
char *tidalAlbumCredits(const char *album_id, char *err, int err_size);
int tidalAlbumYear(const char *album_id);  // the album's release year, 0 if unknown (blocking)
// TIDAL's own "Recently played" (from the home page), newest first.
bool tidalRecentlyPlayed(ItemList *out);

// Favourite artists, newest first.
bool tidalFavoriteArtists(ItemList *out);
// The user's mixes and radio stations (My Mixes, then the home feed's suggested ones).
bool tidalMyMixes(ItemList *out);
bool tidalMixTracks(const char *mix_id, ItemList *out);
// Home: tab 0 "For you" (the personal feed), 1 "Explore" (editorial). Rows are an
// ITEM_HEADER (the row's title) followed by its items.
bool tidalHome(int tab, ItemList *out);
bool tidalPage(const char *path, ItemList *out);        // a v1 page (pages/genre_...) in rows
bool tidalPageLinks(const char *which, ItemList *out);  // Explore's "Genres" / "Moods" links as ITEM_MENU (id = page path)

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
// Home's "New from artists you like" row: a header (id "nr-mine") and its albums, if known yet.
// It is fetched in the background from tidalHome(0); the version goes up when it changes.
bool tidalNewForYouRow(ItemList *out);
unsigned tidalNewForYouVersion(void);
void tidalNewForYouStop(void);  // before exit: waits for the background fetch to stop
// The calling thread's list fetches don't report to the progress callback.
void tidalQuietThread(void);
// The user's own playlists (the ones they can add to), newest first.
bool tidalMyPlaylists(ItemList *out);
// Adds tracks (comma-separated ids) to a playlist, skipping ones already there.
bool tidalPlaylistAdd(const char *uuid, const char *track_ids, char *err, int err_size);
bool tidalPlaylistCreate(const char *title, char *uuid, int uuid_size, char *err, int err_size);
// Edits to the user's own playlists. pos is the track's place among the playlist's tracks
// (tidalPlaylistTracks order) and track_id is checked against it; dir -1 moves it up, 1 down.
// raw (may be NULL): the track's place in TIDAL's own list, for tidalPlaylistInsert to undo it.
bool tidalPlaylistRemove(const char *uuid, int pos, const char *track_id, int *raw, char *err, int err_size);
bool tidalPlaylistInsert(const char *uuid, const char *track_id, int at, char *err, int err_size);
bool tidalPlaylistMove(const char *uuid, int pos, const char *track_id, int dir, char *err, int err_size);
// description NULL keeps the playlist's own.
bool tidalPlaylistRename(const char *uuid, const char *title, const char *description, char *err, int err_size);
bool tidalPlaylistDelete(const char *uuid, char *err, int err_size);
