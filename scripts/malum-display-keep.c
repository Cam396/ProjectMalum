/* malum-display-keep: has WindowServer save the Underscan slider of System Settings > Displays again after it saved 100 %.
 *
 * macOS applies the saved value to the display at boot. At login, and whenever it goes back to a saved arrangement, it
 * saves the whole configuration, and there the display counts as "Off": the picture is right, but the next start has lost
 * it. launchd runs this at boot and when the file changes (scripts/malum-display-keep.sh). The first run of a boot sets
 * the value in use once more, before the login if it can: that puts it into WindowServer's configuration, and the login
 * saves it instead of "Off". Later runs compare the value in use with the saved one and set it again if they differ.
 * It keeps no value of its own. See docs/OVERSCAN.md.
 *
 * Build on macOS: scripts/malum-display-keep.sh --build
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 0.75 is the slider's smallest picture; at 1 there is nothing that could get lost. */
static bool in_use(double factor) {
    return factor >= 0.749 && factor < 0.999;
}
/* saved: negative if the file has none for this display. first: the first run since the start */
static bool to_save_again(double live, double saved, bool first) {
    if (!in_use(live)) return false;
    const double off = saved - live;
    return first || saved < 0 || off >= 0.001 || off <= -0.001;
}
/* The first run: WindowServer has the display, but has not given it its saved value yet. */
static bool too_early(double live, double saved) {
    return in_use(saved) && !in_use(live);
}

#ifndef DISPLAY_KEEP_TEST
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define MARK "/var/run/malum-display-keep" /* holds the boot session whose first run is over */
#define TRIES 400                          /* of 0.3 s: WindowServer may start late */

static CFDictionaryRef saved_factors(void) {
    CFDictionaryRef sets =
        CFPreferencesCopyValue(CFSTR("DisplayAnyUserSets"), CFSTR("com.apple.windowserver.displays"),
                               kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    if (!sets || CFGetTypeID(sets) != CFDictionaryGetTypeID()) return NULL;
    CFDictionaryRef factors = CFDictionaryGetValue(sets, CFSTR("Underscan"));
    return factors && CFGetTypeID(factors) == CFDictionaryGetTypeID() ? factors : NULL;
}
static double number(CFTypeRef n) {
    double v = -1;
    if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberDoubleType, &v);
    return v;
}
static void look(const void *key, const void *value, void *any) {
    (void)key;
    if (in_use(number(value))) *(bool *)any = true;
}
static bool first_run(char *session, size_t size) {
    char had[64] = "";
    if (sysctlbyname("kern.bootsessionuuid", session, &size, NULL, 0)) return false;
    FILE *f = fopen(MARK, "r");
    if (f) {
        if (!fgets(had, sizeof(had), f)) had[0] = 0;
        fclose(f);
    }
    return strcmp(had, session) != 0;
}
static void first_run_over(const char *session) {
    FILE *f = fopen(MARK, "w");
    if (!f) return;
    fputs(session, f);
    fclose(f);
}

int main(int argc, char **argv) {
    char session[64] = "";
    const bool first = first_run(session, sizeof(session));
    const int tries = argc > 1 ? atoi(argv[1]) : 0;
    CFDictionaryRef saved = saved_factors();
    bool any = false;
    if (saved) CFDictionaryApplyFunction(saved, look, &any);
    if (first && !any && !tries) { /* the slider is at "Off": the start has nothing to lose */
        first_run_over(session);
        return 0;
    }
    alarm(60); /* a WindowServer that never answers: the next change of the file starts another run */
    void *sky = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW);
    int (*get)(CGDirectDisplayID, float *) = sky ? dlsym(sky, "SLSDisplayGetUnderscan") : NULL;
    int (*set)(CGDirectDisplayID, float) = sky ? dlsym(sky, "SLSDisplaySetUnderscan") : NULL;
    if (!get || !set) return 1;
    CGDirectDisplayID ids[8];
    uint32_t count = 0;
    int again = 0;
    bool early = CGGetOnlineDisplayList(8, ids, &count) || !count;
    float live[8];
    double kept[8];
    for (uint32_t i = 0; !early && i < count; i++) {
        live[i] = 1, kept[i] = -1;
        if (get(ids[i], &live[i])) {
            early = true;
            break;
        }
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(ids[i]);
        CFStringRef name = uuid ? CFUUIDCreateString(NULL, uuid) : NULL;
        if (name && saved) kept[i] = number(CFDictionaryGetValue(saved, name));
        early = too_early(live[i], kept[i]);
    }
    if (first && early &&
        tries < TRIES) { /* from the beginning: a connection that failed stays so in this process */
        char n[16];
        snprintf(n, sizeof(n), "%d", tries + 1);
        usleep(300000);
        execv(argv[0], (char *[]){argv[0], n, NULL});
        return 1;
    }
    for (uint32_t i = 0; !early && i < count; i++)
        if (to_save_again(live[i], kept[i], first)) again += set(ids[i], live[i]) == 0;
    if (first) first_run_over(session);
    printf("%u display(s), saved again: %d%s\n", count, again, first ? ", first run" : "");
    return 0;
}
#endif
