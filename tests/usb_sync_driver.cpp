// Host regression test for usb_storage_rp1.cpp raw_sync_cache (Issue #3).
// Verifies that USB BOT CSW status=1 (Command Failed) is propagated as failure,
// never silently accepted as write-through.

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "boot_device.hpp"
#include "usb_storage_rp1.hpp"
#include "vma2_kpi.hpp"

namespace {

uint8_t g_csw_status = 0u;
uint32_t g_last_tag = 0u;
uint32_t g_sync_cache_calls = 0u;

bool fake_bulk_xfer(const ravyn::usb_stor::BulkDeviceConfig &, bool dir_in, void *buf, uint32_t len,
                    uint32_t *got_out) noexcept {
    auto *p = static_cast<uint8_t *>(buf);
    if (!dir_in && len == 31u) {
        std::memcpy(&g_last_tag, p + 4, 4);
        if (p[15] == 0x35u) ++g_sync_cache_calls;
        if (got_out) *got_out = 31u;
        return true;
    }
    if (dir_in && len == 13u) {
        std::memset(p, 0, 13u);
        p[0] = 'U';
        p[1] = 'S';
        p[2] = 'B';
        p[3] = 'S';
        std::memcpy(p + 4, &g_last_tag, 4);
        p[12] = g_csw_status;
        if (got_out) *got_out = 13u;
        return true;
    }
    return false;
}

bool fake_recover_stall(const ravyn::usb_stor::BulkDeviceConfig &, bool) noexcept { return true; }
bool fake_reset_recovery(const ravyn::usb_stor::BulkDeviceConfig &) noexcept { return true; }

}  // namespace

extern "C" {
extern const uint64_t kpi_vtable_IOBlockStorageDevice[400] = {};
extern const uint64_t kpi_vtable_OSMetaClass[64] = {};
uint8_t kpi_gMetaClass_IOBlockStorageDevice_storage[64] = {};
extern const ravyn::OSMetaClass kpi_gMetaClass_IOBlockStorageDevice
    __attribute__((alias("kpi_gMetaClass_IOBlockStorageDevice_storage")));

void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
void kpi_IOSleep(uint32_t) {}
void *kpi_IOMallocData(uint64_t sz) { return new uint8_t[sz](); }
void kpi_IOFreeData(void *p, uint64_t) { delete[] static_cast<uint8_t *>(p); }
ravyn::IOLock *kpi_IOLockAlloc(void) { return reinterpret_cast<ravyn::IOLock *>(new int(0)); }
void kpi_IOLockLock(ravyn::IOLock *) {}
void kpi_IOLockUnlock(ravyn::IOLock *) {}
void kpi_IOLockFree(ravyn::IOLock *l) { delete reinterpret_cast<int *>(l); }
void kpi_clock_get_uptime(uint64_t *r) { *r = 1000ULL; }
void kpi_absolutetime_to_nanoseconds(uint64_t a, uint64_t *r) { *r = a; }
void *kpi_OSMetaClass_preModLoad(const char *) { static int h; return &h; }
int kpi_OSMetaClass_postModLoad(void *) { return 0; }
void kpi_OSMetaClass_ctor(ravyn::OSMetaClass *, const char *, const ravyn::OSMetaClass *, uint32_t) {}
void kpi_OSMetaClass_instanceConstructed(const ravyn::OSMetaClass *) {}
void kpi_IOBlockStorageDevice_ctor(void *, const ravyn::OSMetaClass *) {}
bool kpi_IOBlockStorageDevice_init(void *, ravyn::OSDictionary *) { return true; }
ravyn::IOService *kpi_IOService_getResourceService(void) { return nullptr; }
bool kpi_IOService_attach(ravyn::IOService *, ravyn::IOService *) { return true; }
bool kpi_IOService_start(ravyn::IOService *, ravyn::IOService *) { return true; }
void kpi_IOService_registerService(ravyn::IOService *, uint32_t) {}
bool kpi_IOService_terminate(ravyn::IOService *, uint32_t) { return true; }
void kpi_IORegistryEntry_setName(void *, const char *, const ravyn::IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) { return true; }
bool kpi_IORegistryEntry_setPropBool(void *, const char *, bool) { return true; }
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, uint32_t) { return true; }
void kpi_OSObject_release(const ravyn::OSObject *) {}
ravyn::OSObject *kpi_OSDictionary_withCapacity(unsigned int) { return nullptr; }
ravyn::OSObject *kpi_OSString_withCString(const char *) { return nullptr; }
bool kpi_OSDictionary_setObject(ravyn::OSObject *, const char *, const ravyn::OSObject *) { return true; }
bool kpi_IORegistryEntry_setPropObj(void *, const char *, ravyn::OSObject *) { return true; }
uint64_t kpi_IOMemoryDescriptor_readBytes(ravyn::IOMemoryDescriptor *, uint64_t, void *, uint64_t) { return 0; }
uint64_t kpi_IOMemoryDescriptor_writeBytes(ravyn::IOMemoryDescriptor *, uint64_t, const void *, uint64_t) { return 0; }
void *kpi_IOCreateThread(void (*)(void *), void *) { return reinterpret_cast<void *>(1); }
}  // extern "C"

namespace ravyn::bootdev {
bool matches_recorded_root(const uint8_t[16]) noexcept { return false; }
bool publish_before_root(Transport, const char *, bool, bool) noexcept { return true; }
}  // namespace ravyn::bootdev

extern "C" uint32_t kpi_IOMemoryDescriptor_getDirection(const ravyn::IOMemoryDescriptor *) { return 0u; }

namespace ravyn::bootdev {
bool entry_is_recorded_root(const uint8_t *) noexcept { return false; }
bool publish_before_root(Transport, bool, bool, const char *) noexcept { return true; }
} // namespace ravyn::bootdev

#include "usb_storage_rp1.cpp"

int main() {
    using namespace ravyn::usb_stor;
    UsbDiskCtx &d = g_disks[0];
    d.lock = kpi_IOLockAlloc();
    const auto ticket = Attachment::ticket(1u, 0u, 1u);
    assert(d.attachment.claim(ticket));
    assert(d.attachment.begin(ticket, false));
    assert(d.attachment.publish(ticket));
    d.attach_gen = ticket.generation();
    static uint8_t bounce_buf[4096] = {};
    d.bounce = bounce_buf;
    d.max_chunk_bytes = sizeof(bounce_buf);
    d.block_size = 512u;
    d.total_blocks = 8192u;
    d.builtin = true;
    d.cfg.owner = &d.attachment;
    d.cfg.ticket = ticket;
    d.cfg.bulk_xfer = fake_bulk_xfer;
    d.cfg.recover_stall = fake_recover_stall;
    d.cfg.reset_recovery = fake_reset_recovery;
    d.cfg.vid = 0x0781u;
    d.cfg.pid = 0x55e8u;

    RawDiskRef ref{0u, d.attach_gen, 512u, 8192u, 0x0781u, 0x55e8u};

    // 1. CSW status=1 (Command Failed) MUST propagate as false (never treated as write-through)
    g_csw_status = 1u;
    g_sync_cache_calls = 0u;
    assert(!raw_sync_cache(ref));
    assert(g_sync_cache_calls >= 1u);  // SCSI SYNCHRONIZE CACHE(10)
    assert(d.last.failure == bot::Failure::device && d.last.status == 1u);

    // 2. CSW status=2 (Phase Error) also propagates as false
    g_csw_status = 2u;
    assert(!raw_sync_cache(ref));

    // 3. CSW status=0 (Command Passed) succeeds
    g_csw_status = 0u;
    assert(raw_sync_cache(ref));
    assert(d.last.ok());

    kpi_IOLockFree(d.lock);
    return 0;
}
