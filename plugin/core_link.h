// The background player's side of the app link (core_link.c, source/link.h).
#pragma once
#include <stdbool.h>

bool coreLinkStart(void);
void coreLinkStop(void);
extern volatile bool g_link_up;        // an app is linked
extern volatile bool g_link_page_off;  // the main loop has closed the phone page for it
extern volatile bool g_link_start;     // an app is linking: start playing even though it is open
void coreAccountChanged(void);
bool coreActive(void);                 // core_main.c: the player is running         // core_main.c: the app signed in someone else
