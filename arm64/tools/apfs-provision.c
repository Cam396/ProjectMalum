/* Provision real APFS volumes/groups through the installed Apple framework.
 * This diagnostic tool changes only the explicitly named container.
 * Runtime signatures are checked against Big Sur 20G165's framework.
 */
#include <stddef.h>
#include <stdint.h>
extern int printf(const char *, ...);
extern void setbuf(void *, char *);
extern void *__stdoutp;
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern const char *dlerror(void);
extern long strtol(const char *, char **, int);
extern int strcmp(const char *, const char *);

static void *cf, *apfs;
static void *symbol(void *h, const char *name) {
    void *p = dlsym(h, name);
    if (!p) printf("RVN_APFS_MISSING_SYMBOL %s: %s\n", name, dlerror());
    return p;
}
int main(int argc, char **argv) {
    setbuf(__stdoutp, NULL);
    if (argc != 5 || (strcmp(argv[1], "create") && strcmp(argv[1], "group"))) {
        printf("usage: apfs-provision create container name role-number\n"
               "       apfs-provision group container system-index data-index\n");
        return 2;
    }
    cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", 2);
    apfs = dlopen("/System/Library/PrivateFrameworks/APFS.framework/Versions/A/APFS", 2);
    if (!cf || !apfs) { printf("RVN_APFS_DLOPEN %s\n", dlerror()); return 2; }
    void (*release)(const void *) = symbol(cf, "CFRelease");
    void *(*number)(void *, int, const void *) = symbol(cf, "CFNumberCreate");
    void (*show)(const void *) = symbol(cf, "CFShow");
    if (!release || !number || !show) return 2;
    char *end;
    long n = strtol(argv[4], &end, 0);
    if (*end || n <= 0 || n > 65535) return 2;
    if (!strcmp(argv[1], "create")) {
        void *(*dict)(void *, long, const void *, const void *) = symbol(cf, "CFDictionaryCreateMutable");
        void (*put)(void *, const void *, const void *) = symbol(cf, "CFDictionarySetValue");
        void *(*string)(void *, const char *, unsigned) = symbol(cf, "CFStringCreateWithCString");
        int (*create)(const char *, void *) = symbol(apfs, "APFSVolumeCreate");
        const void **nameKey = symbol(apfs, "kAPFSVolumeNameKey");
        const void **roleKey = symbol(apfs, "kAPFSVolumeRoleKey");
        const void *keys = symbol(cf, "kCFTypeDictionaryKeyCallBacks");
        const void *values = symbol(cf, "kCFTypeDictionaryValueCallBacks");
        if (!dict || !put || !string || !create || !nameKey || !roleKey || !keys || !values) return 2;
        void *d = dict(NULL, 0, keys, values);
        void *name = string(NULL, argv[3], 0x08000100);
        int32_t role = (int32_t)n;
        void *r = number(NULL, 3, &role); /* kCFNumberSInt32Type */
        if (!d || !name || !r) return 2;
        put(d, *nameKey, name); put(d, *roleKey, r);
        int result = create(argv[2], d);
        printf("RVN_APFS_CREATE container=%s name=%s role=%ld result=%d hex=0x%x\n",
               argv[2], argv[3], n, result, (unsigned)result);
        show(d);
        release(r); release(name); release(d);
        return result ? 1 : 0;
    }
    long system = strtol(argv[3], &end, 0);
    if (*end || system < 1 || system > 100 || n > 100 || system == n) return 2;
    void *(*array)(void *, const void **, long, const void *) = symbol(cf, "CFArrayCreate");
    int (*group)(const char *, const void *, unsigned char *) = symbol(apfs, "APFSContainerVolumeGroupAdd");
    const void *callbacks = symbol(cf, "kCFTypeArrayCallBacks");
    if (!array || !group || !callbacks) return 2;
    int32_t indices[2] = {(int32_t)system, (int32_t)n};
    const void *members[2] = {number(NULL, 3, &indices[0]), number(NULL, 3, &indices[1])};
    if (!members[0] || !members[1]) return 2;
    void *a = array(NULL, members, 2, callbacks);
    if (!a) return 2;
    unsigned char uuid[16] = {0};
    int result = group(argv[2], a, uuid);
    printf("RVN_APFS_GROUP result=%d hex=0x%x uuid=", result, (unsigned)result);
    for (unsigned i=0;i<16;i++) printf("%02x", uuid[i]);
    printf("\n");
    release(a); release(members[0]); release(members[1]);
    return result ? 1 : 0;
}
