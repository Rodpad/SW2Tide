// The background plugin's stand-in for harness.c: no dev server, no screen.
// LOG() appends to sdmc:/switch/sw2tide/plugin-log.txt. The file is opened and
// closed for each line, so nothing is left open when the core unmounts the SD
// card (an open FILE at exit halts the Switch 2 in a plugin process: see
// SW2Transfer's plugin_main.cpp).
#include "../source/harness.h"
#include <switch.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define LOG_FILE APP_DIR "/plugin-log.txt"
static Mutex g_log_lock;
static bool g_log_on;

void coreLogOpen(void)
{
    mutexInit(&g_log_lock);
    remove(APP_DIR "/plugin-log-previous.txt");
    rename(LOG_FILE, APP_DIR "/plugin-log-previous.txt");
    g_log_on = true;
}

void coreLogClose(void)
{
    mutexLock(&g_log_lock);
    g_log_on = false;
    mutexUnlock(&g_log_lock);
}

void harnessLog(const char *fmt, ...)
{
    char line[1024];
    u64 ms = armTicksToNs(armGetSystemTick()) / 1000000;
    int n = snprintf(line, sizeof line, "[%llu.%03llu] ", (unsigned long long)(ms / 1000), (unsigned long long)(ms % 1000));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);
    mutexLock(&g_log_lock);
    if (g_log_on) {
        FILE *f = fopen(LOG_FILE, "a");
        if (f) fprintf(f, "%s\n", line), fclose(f);
    }
    mutexUnlock(&g_log_lock);
}

void harnessInit(const char *version) { (void)version; }
void harnessExit(void) {}
uint64_t harnessHeldButtons(void) { return 0; }
void harnessFrame(const uint32_t *rgba, int width, int height, int stride_px) { (void)rgba, (void)width, (void)height, (void)stride_px; }
bool harnessQuitRequested(void) { return false; }
void harnessApplyNextLoad(void) {}
bool harnessTakeText(char *out, size_t size) { (void)out, (void)size; return false; }
void harnessRoute(const char *path, HarnessRoute fn) { (void)path, (void)fn; }
bool harnessFormValue(const char *form, const char *name, char *out, size_t size) { (void)form, (void)name, (void)out, (void)size; return false; }
const char *harnessAddress(void) { return ""; }
