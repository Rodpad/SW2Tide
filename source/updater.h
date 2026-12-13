// SW2Tide updates itself from its GitHub releases (Rodpad/SW2Tide), the same way the SW2 front ends
// (SW2SNES's sw2ui/updater) do: a check and a download run on a thread; the app polls updStatus()
// and asks the player at each step. Settings > Updates has the manual check and the check at start.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { UPD_IDLE, UPD_CHECKING, UPD_CHECKED, UPD_DOWNLOADING, UPD_DOWNLOADED, UPD_FAILED } UpdPhase;

typedef struct {
    UpdPhase phase;
    char message[160];        // FAILED: what went wrong, for the player
    char latest[32];          // CHECKED: the newest release, as "0.8" (tag "v0.8")
    int compare;              // CHECKED: newest against the running version: >0 newer, 0 the same, <0 older
    bool has_asset;           // CHECKED: the release has sw2tide.nro
    uint64_t size, got;       // DOWNLOADING: bytes
} UpdStatus;

// repo "Rodpad/SW2Tide", asset "sw2tide.nro", version APP_VERSION, self_path the running NRO (argv[0]).
void updConfigure(const char *repo, const char *asset, const char *version, const char *self_path);
bool updCheck(void);         // starts a check (false if one is running)
bool updDownload(void);      // starts downloading the checked release to self_path + ".update"
UpdStatus updStatus(void);   // a copy, safe to read every frame
void updReset(void);         // back to IDLE (after the player answered)
void updAbort(void);         // cancels a check or download (its partial file is removed) and resets
// Swaps the download in for the running NRO (the caller closes romfs first: it holds the file open).
// The old one is kept as self_path + ".old" until updCleanup(). false: nothing changed.
bool updInstall(char *err, int err_size);
void updCleanup(void);       // at start: a previous update's leftovers
void updStop(void);          // at exit: cancels and waits for the thread
const char *updSelfPath(void);
int updCompareVersions(const char *a, const char *b);
void updFriendly(const char *v, char *out, int size);  // "0.8", "0.8.0 Preview 2"
