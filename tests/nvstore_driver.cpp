/*
 * Host test driver for malum-kext/nvstore_ean.cpp.
 *
 * Adapted from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 * One process == one boot of the Pi. The "USB disk" is a raw disk image file; KPIs are stubbed.
 */

#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "boot_device.hpp"
#include "eth_rp1_macb.hpp"
#include "nvme_bcm2712.hpp"
#include "nvstore_ean.hpp"
#include "usb_storage_rp1.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

using namespace ravyn;

namespace {

struct RegistryFixture {
    const char *type;
    RegistryFixture *parent;
};

RegistryFixture g_usb{"RavynUSBStorage", nullptr};
RegistryFixture g_driver{"IOBlockStorageDriver", &g_usb};
RegistryFixture g_whole{"IOMedia", &g_driver};
RegistryFixture g_scheme{"IOGUIDPartitionScheme", &g_whole};
RegistryFixture g_media{"IOMedia", &g_scheme};
RegistryFixture g_duplicate_media{"IOMedia", &g_scheme};
RegistryFixture g_chosen{"IORegistryEntry", nullptr};
RegistryFixture g_string{"OSString", nullptr};
RegistryFixture g_iter{"OSCollectionIterator", nullptr};
RegistryFixture g_matching{"OSDictionary", nullptr};
RegistryFixture g_uuid_matching{"OSDictionary", nullptr};
char g_queried_name[128];
unsigned g_match_index;

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int parse_uuid_str(const char *s, uint8_t out[16]) {
    if (!s || strlen(s) != 36) return -1;
    int oi = 0;
    for (int i = 0; i < 36;) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return -1;
            ++i;
            continue;
        }
        int hi = hex_nibble(s[i]);
        int lo = hex_nibble(s[i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[oi++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return oi == 16 ? 0 : -1;
}

int g_fd = -1;
int g_other_fd = -1;
int g_writes = 0;
usb_stor::AttachListener g_listener = nullptr;

uint32_t key_of(const char *s) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(s[0])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(s[2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(s[3]));
}

void do_read(const char *k) {
    uint32_t key = key_of(k);
    uint32_t sz = malum_nv_ean_get_size(nullptr, key);
    if (!sz) {
        printf("READ %s: absent\n", k);
        return;
    }
    auto *b = static_cast<uint8_t *>(malloc(sz));
    IOReturn rc = malum_nv_ean_read(nullptr, key, b, sz);
    printf("READ %s: rc=%x size=%u fill=0x%02x updates=%u\n", k, static_cast<unsigned>(rc), sz, b[sz - 1],
           malum_nv_ean_get_update_count(nullptr, key));
    free(b);
}

void do_save(int pages, int fill) {
    uint32_t len = static_cast<uint32_t>(pages) * 4096u;
    auto *b = static_cast<uint8_t *>(malloc(len));
    memset(b, fill, len);
    IOReturn r1 = malum_nv_ean_write(nullptr, key_of("xrtP"), b, len);
    IOReturn r2 = 0;
    if (malum_nv_ean_get_size(nullptr, key_of("xrtC")) == 0) {
        r2 = malum_nv_ean_write(nullptr, key_of("xrtC"), b, len);
    }
    IOReturn r3 = malum_nv_ean_swap(nullptr, key_of("xrtC"), key_of("xrtP"));
    printf("SAVE fill=0x%02x pages=%d: write P=%x write C=%x swap=%x\n", fill, pages,
           static_cast<unsigned>(r1), static_cast<unsigned>(r2), static_cast<unsigned>(r3));
    free(b);
}

}  // namespace

extern "C" {
uint8_t kpi_nv_xart_entropy[32];
extern const uint8_t kpi_nv_gMetaClass_AppleNVMeEAN[64] = {};
extern const uint64_t kpi_vtable_OSMetaClass[64] = {};
extern const uint64_t kpi_vtable_IOService[400] = {};

void ravyn_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count) {
    size_t ai = 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') {
            putchar(*p);
            continue;
        }
        ++p;
        char spec[16] = "%";
        size_t n = 1;
        while (*p && strchr("0123456789l", *p) && n < 12) spec[n++] = *p++;
        spec[n++] = *p;
        spec[n] = 0;
        uint64_t v = ai < count ? args[ai++] : 0;
        if (*p == 's') {
            printf("%s", reinterpret_cast<const char *>(v));
        } else if (*p == 'u' || *p == 'x' || *p == 'd') {
            char s2[16];
            snprintf(s2, sizeof s2, "%%%.*sll%c",
                     static_cast<int>(n - 2 - (strstr(spec, "ll") ? 2 : 0)), spec + 1, *p);
            printf(s2, static_cast<unsigned long long>(v));
        } else {
            putchar(*p);
        }
    }
}

void kpi_IOSleep(uint32_t ms) { usleep(ms * 1000u); }
void *kpi_IOMallocData(uint64_t size) { return calloc(1, static_cast<size_t>(size)); }
void kpi_IOFreeData(void *a, uint64_t) { free(a); }
IOLock *kpi_IOLockAlloc(void) {
    if (getenv("FAIL_LOCK_ALLOC")) return nullptr;
    auto *m = static_cast<pthread_mutex_t *>(malloc(sizeof(pthread_mutex_t)));
    pthread_mutex_init(m, nullptr);
    return reinterpret_cast<IOLock *>(m);
}
void kpi_IOLockLock(IOLock *l) { pthread_mutex_lock(reinterpret_cast<pthread_mutex_t *>(l)); }
void kpi_IOLockUnlock(IOLock *l) { pthread_mutex_unlock(reinterpret_cast<pthread_mutex_t *>(l)); }
void kpi_IOLockFree(IOLock *l) { free(l); }

int kpi_PE_parse_boot_argn(const char *name, void *out, int max_len) {
    char env[64];
    snprintf(env, sizeof env, "BA_%s", name);
    const char *v = getenv(env);
    if (!strcmp(name, "rd")) {
        if (!v) v = "disk37s7";
        if (!v[0]) return 0;
        strncpy(static_cast<char *>(out), v, static_cast<size_t>(max_len));
        return 1;
    }
    if (!v) return 0;
    *static_cast<int *>(out) = atoi(v);
    return 1;
}

void kpi_clock_get_uptime(uint64_t *r) {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    *r = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
void kpi_absolutetime_to_nanoseconds(uint64_t a, uint64_t *r) { *r = a; }
void *kpi_IOCreateThread(void (*fn)(void *), void *arg) {
    fn(arg);
    return reinterpret_cast<void *>(1);
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, uint32_t) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void *kpi_OSMetaClass_preModLoad(const char *) {
    if (getenv("FAIL_PREMODLOAD")) return nullptr;
    static int h;
    return &h;
}
int kpi_OSMetaClass_postModLoad(void *) { return getenv("FAIL_POSTMODLOAD") ? -1 : 0; }
IOService *kpi_IOService_getResourceService(void) {
    static uint64_t r[8];
    return reinterpret_cast<IOService *>(r);
}
void kpi_IOService_ctor(IOService *, const OSMetaClass *) {}
bool kpi_IOService_init(IOService *, OSDictionary *) { return true; }
bool kpi_IOService_attach(IOService *, IOService *) { return true; }
bool kpi_IOService_start(IOService *, IOService *) { return true; }
void kpi_IOService_registerService(IOService *, uint32_t) { printf("[harness] EAN service registered\n"); }
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *k, const char *v) {
    printf("[harness] prop %s=%s\n", k, v);
    return true;
}
void kpi_OSObject_retain(const OSObject *) {}
void kpi_OSObject_release(const OSObject *) {}
extern const IORegistryPlane *const kpi_gIOServicePlane = reinterpret_cast<const IORegistryPlane *>(&g_chosen);
IORegistryEntry *kpi_IOBSDRegistryEntryForDeviceTree(const char *path) {
    return strcmp(path, "/chosen") ? nullptr : reinterpret_cast<IORegistryEntry *>(&g_chosen);
}
OSDictionary *kpi_IOBSDNameMatching(const char *name, OSDictionary *) {
    snprintf(g_queried_name, sizeof(g_queried_name), "%s", name);
    return reinterpret_cast<OSDictionary *>(&g_matching);
}
void *kpi_IOService_getMatchingServices(OSDictionary *matching) {
    if (matching == reinterpret_cast<OSDictionary *>(&g_uuid_matching)) {
        const char *media = getenv("MEDIA_UUID");
        if (!media) media = "01234567-89AB-CDEF-0123-456789ABCDEF";
        const char *root_pu = getenv("ROOT_PARTUUID");
        if (!root_pu || strcasecmp(root_pu, media)) return nullptr;
        g_match_index = 0;
        return &g_iter;
    }
    const char *name = getenv("MATCH_BSD");
    if (!name) name = "disk37s7";
    if (strcmp(g_queried_name, name)) return nullptr;
    g_match_index = 0;
    return &g_iter;
}
OSObject *kpi_OSCollectionIterator_getNextObject(void *) {
    if (g_match_index++ == 0) return reinterpret_cast<OSObject *>(&g_media);
    return g_match_index == 2 && getenv("DUPLICATE_MEDIA")
               ? reinterpret_cast<OSObject *>(&g_duplicate_media)
               : nullptr;
}
const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *self, const char *name) {
    if (reinterpret_cast<const void *>(self) == &g_scheme && getenv("BAD_PROVIDER_CHAIN")) return nullptr;
    const auto *node = reinterpret_cast<const RegistryFixture *>(self);
    return strcmp(node->type, name) ? nullptr : self;
}
IORegistryEntry *kpi_IORegistryEntry_copyParentEntry(const void *self, const IORegistryPlane *) {
    return reinterpret_cast<IORegistryEntry *>(
        reinterpret_cast<const RegistryFixture *>(self)->parent);
}
bool kpi_IORegistryEntry_isParent(const void *self, IORegistryEntry *parent,
                                  const IORegistryPlane *, bool only_parent) {
    const auto *node = reinterpret_cast<const RegistryFixture *>(self);
    return parent == reinterpret_cast<IORegistryEntry *>(node->parent) &&
           !(only_parent && node == &g_media && getenv("AMBIGUOUS_PARENT"));
}
OSObject *kpi_IORegistryEntry_copyProperty(const void *self, const char *key) {
    const auto *node = reinterpret_cast<const RegistryFixture *>(self);
    const bool present =
        (node == &g_media && !strcmp(key, "UUID")) ||
        (node == &g_chosen && ((!strcmp(key, "root-matching") && getenv("DT_ROOT_MATCHING")) ||
                               (!strcmp(key, "boot-uuid") && getenv("DT_BOOT_UUID"))));
    return present ? reinterpret_cast<OSObject *>(&g_string) : nullptr;
}
const char *kpi_OSString_getCStringNoCopy(const OSObject *) {
    const char *value = getenv("MEDIA_UUID");
    return value ? value : "01234567-89AB-CDEF-0123-456789ABCDEF";
}
int kpi_uuid_parse(const char *input, uint8_t out[16]) { return parse_uuid_str(input, out); }
uint64_t kpi_IORegistryEntry_getRegistryEntryID(void *self) {
    const void *p = reinterpret_cast<const void *>(self);
    return p == &g_media ? 0x100000123ull : p == &g_duplicate_media ? 0x100000456ull : 0u;
}
uint64_t kpi_IOMemoryDescriptor_getLength(const IOMemoryDescriptor *) { return 0; }
uint64_t kpi_IOMemoryDescriptor_readBytes(IOMemoryDescriptor *, uint64_t, void *, uint64_t) { return 0; }
uint64_t kpi_IOMemoryDescriptor_writeBytes(IOMemoryDescriptor *, uint64_t, const void *, uint64_t) { return 0; }
}  // extern "C"

namespace ravyn::bootdev {
OSDictionary *copy_root_media_matching(char *label, size_t len) noexcept {
    const char *id = getenv("ROOT_PARTUUID");
    if (!id) return nullptr;
    snprintf(label, len, "PARTUUID=%s", id);
    return reinterpret_cast<OSDictionary *>(&g_uuid_matching);
}
}  // namespace ravyn::bootdev

namespace ravyn::mbox {
bool is_ready() noexcept { return true; }
bool get_board_mac(uint8_t out[6]) noexcept {
    const char *m = getenv("MAC");
    unsigned v[6] = {0x2c, 0xcf, 0x67, 0x6e, 0x16, 0xc1};
    if (m) sscanf(m, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
    for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(v[i]);
    return true;
}
void query_telemetry(Telemetry &t) noexcept { t.board_rev = 0xd04170; }
}  // namespace ravyn::mbox

namespace ravyn::usb_stor {
void set_attach_listener(AttachListener fn) noexcept { g_listener = fn; }
bool raw_disk_for_provider(const IORegistryEntry *provider, RawDiskRef &ref) noexcept {
    if (reinterpret_cast<const RegistryFixture *>(provider) != &g_usb || getenv("DETACHED_PROVIDER") ||
        getenv("LATE_PROVIDER")) {
        return false;
    }
    ref = {1, 21, 512, static_cast<uint64_t>(lseek(g_fd, 0, SEEK_END)) / 512u, 0x0781, 0x55e8};
    return true;
}
static int attached_fd(const RawDiskRef &ref) noexcept {
    if (ref.index == 2 && ref.attach_gen == 20) return g_other_fd;
    return ref.index == 1 && ref.attach_gen == 21 ? g_fd : -1;
}
bool raw_read(const RawDiskRef &ref, uint64_t lba, uint32_t n, void *buf) noexcept {
    if (getenv("FAIL_ALL_READS")) return false;
    return pread(attached_fd(ref), buf, n * 512ull, static_cast<off_t>(lba * 512ull)) ==
           static_cast<ssize_t>(n * 512ull);
}
bool raw_write(const RawDiskRef &ref, uint64_t lba, uint32_t n, const void *buf) noexcept {
    const int fd = attached_fd(ref);
    ++g_writes;
    const char *crash = getenv("CRASH_AT_WRITE");
    if (crash && atoi(crash) == g_writes) {
        pwrite(fd, buf, (n / 2) * 512ull, static_cast<off_t>(lba * 512ull));
        fsync(fd);
        printf("[harness] *** POWER LOSS during write #%d (lba %llu, %u blocks) ***\n", g_writes,
               static_cast<unsigned long long>(lba), n);
        _exit(3);
    }
    const char *fail = getenv("FAIL_AT_WRITE");
    if (fail && atoi(fail) == g_writes) {
        printf("[harness] write #%d fails (I/O error)\n", g_writes);
        return false;
    }
    return pwrite(fd, buf, n * 512ull, static_cast<off_t>(lba * 512ull)) ==
           static_cast<ssize_t>(n * 512ull);
}
bool raw_sync_cache(const RawDiskRef &ref) noexcept { return fsync(attached_fd(ref)) == 0; }
}  // namespace ravyn::usb_stor

namespace ravyn::nvme {
bool raw_disk_for_provider(const IORegistryEntry *, usb_stor::RawDiskRef &) noexcept { return false; }
bool raw_read(const usb_stor::RawDiskRef &, uint64_t, uint32_t, void *) noexcept { return false; }
bool raw_write(const usb_stor::RawDiskRef &, uint64_t, uint32_t, const void *) noexcept { return false; }
bool raw_sync_cache(const usb_stor::RawDiskRef &) noexcept { return false; }
}  // namespace ravyn::nvme

namespace ravyn::eth {
void get_mac_address(uint8_t out[6]) noexcept { memset(out, 0, 6); }
}  // namespace ravyn::eth

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    g_fd = open(argv[1], O_RDWR);
    if (g_fd < 0) {
        perror("open");
        return 2;
    }
    if (const char *other = getenv("OTHER_DISK")) {
        g_other_fd = open(other, O_RDWR);
        if (g_other_fd < 0) {
            perror("open other disk");
            return 2;
        }
    }
    memset(kpi_nv_xart_entropy, 0xff, 32);
    nvstore::init();
    auto do_verify_root = []() {
        if (getenv("NO_ROOT_VERIFY")) return;
        if (const char *root = getenv("ROOT_RESOLVED")) {
            char name[32] = {};
            unsigned long long id = 0;
            sscanf(root, "%31[^:]:%llx", name, &id);
            nvstore::verify_root(id, name);
        } else {
            nvstore::verify_root(0x100000123ull, "disk37s7");
        }
    };
    if (getenv("ROOT_VERIFY_EARLY")) do_verify_root();
    if (g_listener && !getenv("NO_DISK")) {
        usb_stor::RawDiskRef ref{};
        ref.index = 1;
        ref.attach_gen = 21;
        ref.block_size = 512;
        ref.total_blocks = static_cast<uint64_t>(lseek(g_fd, 0, SEEK_END)) / 512u;
        ref.vid = 0x0781;
        ref.pid = 0x55e8;
        usb_stor::RawDiskRef other = ref;
        other.index = 2;
        other.attach_gen = 20;
        if (g_other_fd >= 0 && getenv("OTHER_FIRST")) g_listener(other);
        g_listener(ref);
        if (g_other_fd >= 0 && !getenv("OTHER_FIRST")) g_listener(other);
    }
    malum_nv_xart_initialize_key(nullptr);
    if (!getenv("ROOT_VERIFY_EARLY")) do_verify_root();
    printf("entropy[0..3]=%02x%02x%02x%02x\n", kpi_nv_xart_entropy[0], kpi_nv_xart_entropy[1],
           kpi_nv_xart_entropy[2], kpi_nv_xart_entropy[3]);
    for (int i = 2; i < argc; ++i) {
        int a = 0, b = 0;
        if (sscanf(argv[i], "save:%d:%x", &a, &b) == 2) {
            do_save(a, b);
        } else if (!strncmp(argv[i], "read:", 5)) {
            do_read(argv[i] + 5);
        }
    }
    return 0;
}
