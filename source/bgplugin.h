// The background player (a kaiHEN plugin, see plugin/): plays and serves the phone
// remote while the app is closed. The app carries the plugin in its romfs and keeps
// the installed one up to date; while the app is open the plugin hands over to it.
#pragma once
#include <stdbool.h>

bool bgInstalled(void);  // /kaihen/plugins/sw2tide.nso is there
// At start, before audio and the remote: asks a running plugin to save the queue and
// let go of audio and the phone port, and waits (up to 4 s) until it has.
bool bgHandOver(void);  // true when the background player handed its music to us
// At start: if installed and the installed core differs from this app's, puts this
// app's in place and asks the plugin to reload it (it does so live). A new wrapper
// only runs after a console restart. Returns 1 updated, 0 nothing to do, -1 failed.
int bgSync(const char *version);
// Settings: install (a console restart starts it) or remove. false with err set on failure.
bool bgInstall(const char *version, char *err, int err_size);
bool bgUninstall(char *err, int err_size);
