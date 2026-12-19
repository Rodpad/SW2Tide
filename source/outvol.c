#include "outvol.h"

#include <switch.h>

#include "harness.h"

static Mutex g_lock;
static int g_ok = -1;  // audctl opened (kept for the process's life, as the equaliser's is)

// The output in use, if its volume is ours to set; the range in *mn..*mx.
static bool target(AudioTarget *t, s32 *mn, s32 *mx)
{
    if (g_ok < 0) {
        g_ok = R_SUCCEEDED(audctlInitialize());
        if (!g_ok) LOG("volume: audctl not available");
    }
    if (!g_ok) return false;
    *t = AudioTarget_Invalid;
    if (R_FAILED(audctlGetActiveOutputTarget(t))) return false;
    if (*t != AudioTarget_Speaker && *t != AudioTarget_Headphone && *t != AudioTarget_UsbOutputDevice && *t != AudioTarget_Bluetooth)
        return false;  // the TV, or something unknown
    *mn = 0, *mx = 15;
    if (R_FAILED(audctlGetTargetVolumeMin(mn)) || R_FAILED(audctlGetTargetVolumeMax(mx))) *mn = 0, *mx = 15;
    return *mx > *mn;
}

bool outvolGet(int *vol, int *max)
{
    AudioTarget t;
    s32 mn, mx, v = 0;
    mutexLock(&g_lock);
    bool ok = target(&t, &mn, &mx) && R_SUCCEEDED(audctlGetTargetVolume(&v, t));
    mutexUnlock(&g_lock);
    if (!ok) return false;
    *vol = v < mn ? 0 : v > mx ? mx - mn : v - mn;
    *max = mx - mn;
    return true;
}

bool outvolSet(int vol)
{
    AudioTarget t;
    s32 mn, mx;
    mutexLock(&g_lock);
    bool ok = target(&t, &mn, &mx);
    if (ok) {
        s32 v = mn + (vol < 0 ? 0 : vol > mx - mn ? mx - mn : vol);
        Result rc = audctlSetTargetVolume(t, v);
        ok = R_SUCCEEDED(rc);
        LOG("volume: target %d to %d of %d..%d: %08x", (int)t, (int)v, (int)mn, (int)mx, rc);
    }
    mutexUnlock(&g_lock);
    return ok;
}
