// Dev harness: lets a computer on the LAN drive the app without anyone touching
// the console. It runs a tiny HTTP server (port 28300) and a UDP beacon (28301).
//
// DEVELOPER BUILDS ONLY (`make DEV=1`, which defines SW2_DEV). A release build has none of
// it: no server the network can reach, no beacon, no routes, and the dev-* files on the SD
// card are ignored. All a release keeps is the log file and a listener on 127.0.0.1:28300
// that answers nothing: the background player connects to it to see that the app is open.
//
//   GET  /ping              -> "sw2tide <version> <build>"
//   GET  /log?from=N        -> log text from byte N (header X-Log-End: total)
//   GET  /shot              -> the last frame drawn, as a 24-bit BMP
//   POST /reload            -> body is a new .nro: saved to the SD card, then the
//                              app exits straight into it (no hbmenu, no Netloader)
//   POST /input?keys=A+DOWN&ms=120   -> holds those buttons for ms
//   POST /text?s=...        -> answers the next text prompt (instead of the keyboard)
//   POST /exit              -> exits to hbmenu
//
// Everything printed with LOG() goes to the console log ring, the SD card log
// (sdmc:/switch/sw2tide/log.txt) and the /log endpoint.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define HARNESS_HTTP_PORT 28300
#define HARNESS_BEACON_PORT 28301
#define APP_DIR "sdmc:/switch/sw2tide"
#ifdef SW2_DEV
#define DEV_BUILD 1
#else
#define DEV_BUILD 0  // release: the dev-* test files on the card and remote-dev.html do nothing
#endif

void harnessInit(const char *version);
void harnessExit(void);

void harnessLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) harnessLog(__VA_ARGS__)

// Buttons held by remote input this frame (HidNpadButton bits).
uint64_t harnessHeldButtons(void);
bool harnessTouch(int *x, int *y);  // a scripted touch from /touch, in screen pixels

// Called by the renderer after a frame: keeps a copy for /shot.
void harnessFrame(const uint32_t *rgba, int width, int height, int stride_px);

// True once a reload or exit was requested; the main loop should end.
bool harnessQuitRequested(void);
// Called last thing before returning from main: sets the next NRO if a reload came in.
void harnessApplyNextLoad(void);

// Remote text for the next prompt; returns true and fills out if one is waiting.
bool harnessTakeText(char *out, size_t size);

// App pages on the same server (e.g. "/signin"). The handler runs on the
// harness thread; it writes the response body (HTML or text) into out.
typedef void (*HarnessRoute)(const char *method, const char *query, const char *body, char *out, size_t out_size);
void harnessRoute(const char *path, HarnessRoute fn);
// Finds name=value in a query or form body and URL-decodes it.
bool harnessFormValue(const char *form, const char *name, char *out, size_t size);

// The console's IP as text (for the screen), or "" if not online.
const char *harnessAddress(void);
