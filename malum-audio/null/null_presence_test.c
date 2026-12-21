/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 *
 * Loads MalumNullAudio with a stand-in host and checks that it publishes its device exactly when the
 * given IOKit class is not registered. usage: null_presence_test <plug-in binary> <0|1 devices expected> */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int g_changes;

static OSStatus changed(AudioServerPlugInHostRef host, AudioObjectID obj, UInt32 n,
                        const AudioObjectPropertyAddress *a) {
    (void)host;
    for (UInt32 i = 0; i < n; i++)
        if (obj == kAudioObjectPlugInObject && a[i].mSelector == kAudioPlugInPropertyDeviceList) g_changes++;
    return noErr;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const UInt32 want = (UInt32)atoi(argv[2]);
    void *lib = dlopen(argv[1], RTLD_NOW);
    void *(*make)(CFAllocatorRef, CFUUIDRef) = lib ? dlsym(lib, "MalumNullAudio_Create") : NULL;
    if (!make) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    AudioServerPlugInDriverRef drv = make(NULL, kAudioServerPlugInTypeUUID);
    static AudioServerPlugInHostInterface host = {.PropertiesChanged = changed};
    if (!drv || (*drv)->Initialize(drv, &host) != noErr) return 1;
    usleep(300000);
    const AudioObjectPropertyAddress list = {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal,
                                             kAudioObjectPropertyElementMain};
    const AudioObjectPropertyAddress uid = {kAudioPlugInPropertyTranslateUIDToDevice,
                                            kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectID ids[4] = {0}, found = 99;
    UInt32 size = 0, got = 0, fsize = 0;
    CFStringRef name = CFSTR("org.projectmalum.audio.null:output");
    (*drv)->GetPropertyDataSize(drv, kAudioObjectPlugInObject, 0, &list, 0, NULL, &size);
    (*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &list, 0, NULL, sizeof ids, &got, ids);
    (*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &uid, sizeof name, &name, sizeof found, &fsize,
                            &found);
    const int ok =
        size == want * sizeof ids[0] && got == size && (found != kAudioObjectUnknown) == (want == 1);
    printf("%s devices=%u uid->%u notifications=%d\n", ok ? "PASS" : "FAIL", (unsigned)(got / sizeof ids[0]),
           (unsigned)found, g_changes);
    return ok ? 0 : 1;
}
