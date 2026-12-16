// Host regression test for v3d71_hw.cpp timeout recovery and BO retention (Issue #4).
// Verifies:
//   - CSD and TFU timeouts trigger SMS reset and increment recoveries
//   - When SMS reset fails, destroy_bo() and release_owner() RETAIN affected BOs (do not free)
//   - quiesce_owner() retries recovery and unlocks BO release once hardware is confirmed idle

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "v3d71_hw.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace {

alignas(4096) uint8_t g_fake_hub[0x1000] = {};
alignas(4096) uint8_t g_fake_core0[0x1000] = {};
alignas(4096) uint8_t g_fake_sms[0x4000] = {};
alignas(4096) uint32_t g_fake_pt[4096] = {};
uint32_t g_bo_freed = 0u;

}  // namespace

extern "C" {
void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
void kpi_IOSleep(uint32_t) {}
void *kpi_IOMallocData(uint64_t sz) { return new uint8_t[sz](); }
void kpi_IOFreeData(void *p, uint64_t) { delete[] static_cast<uint8_t *>(p); }
ravyn::IOLock *kpi_IOLockAlloc(void) { return reinterpret_cast<ravyn::IOLock *>(new int(0)); }
void kpi_IOLockLock(ravyn::IOLock *) {}
void kpi_IOLockUnlock(ravyn::IOLock *) {}
void kpi_IOLockFree(ravyn::IOLock *l) { delete reinterpret_cast<int *>(l); }
void kpi_clock_get_uptime(uint64_t *r) { *r = 1000000ULL; }
void kpi_absolutetime_to_nanoseconds(uint64_t a, uint64_t *r) { *r = a; }
uintptr_t kpi_ml_io_map(uint64_t phys, uint64_t) {
    if (phys == 0x1002000000ULL) return reinterpret_cast<uintptr_t>(g_fake_hub);
    if (phys == 0x1002008000ULL) return reinterpret_cast<uintptr_t>(g_fake_core0);
    if (phys == 0x1002030000ULL || phys == 0x1002030800ULL) return reinterpret_cast<uintptr_t>(g_fake_sms);
    return 0;
}
ravyn::IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(uint32_t, uint64_t, uint64_t) {
    return nullptr;
}
ravyn::IOReturn kpi_IOGeneralMemoryDescriptor_prepare(ravyn::IOMemoryDescriptor *, uint32_t) { return 0; }
ravyn::IOReturn kpi_IOGeneralMemoryDescriptor_complete(ravyn::IOMemoryDescriptor *, uint32_t) { return 0; }
ravyn::OSDictionary *kpi_IOService_serviceMatching(const char *, ravyn::OSDictionary *) { return nullptr; }
ravyn::IOService *kpi_IOService_copyMatchingService(ravyn::OSDictionary *) { return nullptr; }
ravyn::IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_inTaskWithPhysicalMask(
    ravyn::task_t, uint32_t, uint64_t, uint64_t) {
    return nullptr;
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(ravyn::IOBufferMemoryDescriptor *) { return nullptr; }
uint64_t kpi_IOMemoryDescriptor_getPhysicalSegment(ravyn::IOMemoryDescriptor *, uint64_t, uint64_t *,
                                                   uint32_t) {
    return 0;
}
uint64_t kpi_IOMemoryDescriptor_getLength(const ravyn::IOMemoryDescriptor *) { return 0; }
void kpi_OSObject_retain(const ravyn::OSObject *) {}
void kpi_OSObject_release(const ravyn::OSObject *) { ++g_bo_freed; }
ravyn::IOSurface *kpi_IOSurfaceRoot_lookupSurface(ravyn::IOSurfaceRoot *, uint32_t, ravyn::task_t) { return nullptr; }
ravyn::IOMemoryDescriptor *kpi_IOSurface_getMemoryDescriptor(const ravyn::IOSurface *) { return nullptr; }
void kpi_IOSurface_release(ravyn::IOSurface *) {}
}  // extern "C"

namespace ravyn::mbox {
bool is_ready() noexcept { return false; }
bool set_power_state(uint32_t, bool) noexcept { return true; }
bool set_clock_rate(uint32_t, uint32_t, uint32_t, uint32_t *) noexcept { return true; }
bool get_clock_rate(uint32_t, uint32_t *) noexcept { return true; }
}  // namespace ravyn::mbox

namespace ravyn::mbox {
bool set_clock_state(uint32_t, uint32_t) noexcept { return true; }
uint32_t v3d_target_hz() noexcept { return 800000000u; }
void query_telemetry(Telemetry &) noexcept {}
} // namespace ravyn::mbox

#include "v3d71_hw.cpp"

int main() {
    using namespace ravyn::v3d;

    // Wire fake MMIO regions and minimal online state with one owner BO
    assert(g.hub.map(kV3dHubPhys, 0x1000u));
    assert(g.core0.map(kV3dCore0Phys, 0x1000u));
    assert(g.sms.map(kV3dSmsPhys, 0x1000u));
    g.lock = kpi_IOLockAlloc();
    g.pt = g_fake_pt;
    g.bos = new BoEntry[kMaxBos]();
    g.online = true;

    constexpr uintptr_t kOwner = 0x12345678u;
    g.bos[0].used = true;
    g.bos[0].handle = 1u;
    g.bos[0].kind = kBoKindAlloc;
    g.bos[0].owner = kOwner;
    g.bos[0].gpu_va = 16u * 4096u;
    g.bos[0].num_pages_4k = 16u;
    g.bos[0].va_alloc_pages = 16u;
    g.bos[0].size_bytes = 16u * 4096u;
    g.bos[0].mem = reinterpret_cast<ravyn::IOBufferMemoryDescriptor *>(0xDEADu);

    // 1. TFU timeout when SMS settles -> triggers SMS reset and increments recoveries
    *reinterpret_cast<volatile uint32_t *>(g_fake_sms + 0x800u + kSmsReeCs) = kSmsIdle;
    *reinterpret_cast<volatile uint32_t *>(g_fake_hub + kHubIntSts) = 0u;  // never finishes -> timeout
    *reinterpret_cast<volatile uint32_t *>(g_fake_hub + kMmuCtl) = 0u;     // mmu_flush_all succeeds
    TfuJobReqV2 tfu{};
    tfu.tfu.iia = 16u * 4096u;
    tfu.tfu.ioa = 16u * 4096u;
    uint64_t seq1 = 0;
    assert(submit_tfu_v2(tfu, kOwner, &seq1) == V2Result::kOk);
    assert(seq1 == 1u);
    PerfStats ps{};
    query_perf_stats(ps);
    assert(ps.recoveries == 1u && ps.failed_resets == 0u);
    // wait_seqno must report Failed outcome (not Succeeded!)
    QueueStatus qs{};
    assert(!wait_seqno(seq1, 0u, qs, 0u));
    assert(qs.outcome == JobOutcome::Failed);

    // 2. CSD timeout when SMS reset cannot succeed -> reset fails, g_hw_unrecovered=true, BOs retained!
    g.sms = ravyn::MmioRegion{};
    *reinterpret_cast<volatile uint32_t *>(g_fake_core0 + kCtlIntSts) = 0u;  // timeout
    CsdJobReqV2 csd{};
    csd.csd.cfg[5] = 16u * 4096u;
    uint64_t seq2 = 0;
    assert(submit_csd_v2(csd, kOwner, &seq2) == V2Result::kOk);
    assert(seq2 == 2u);
    query_perf_stats(ps);
    assert(ps.failed_resets >= 1u);
    assert(g_hw_unrecovered);

    // destroy_bo and release_owner MUST retain the BO while hardware reset is failing!
    g_bo_freed = 0u;
    assert(!destroy_bo(1u, kOwner));
    assert(g.bos[0].used && g_bo_freed == 0u);
    assert(release_owner(kOwner) == 0u);
    assert(g.bos[0].used && g.bos[0].owner == kKernelOwner && g_bo_freed == 0u);

    // 3. Once SMS is available again, quiesce_owner recovers hardware and subsequent BO destroy frees cleanly
    assert(g.sms.map(kV3dSmsPhys, 0x1000u));
    *reinterpret_cast<volatile uint32_t *>(g_fake_sms + 0x800u + kSmsReeCs) = kSmsIdle;
    quiesce_owner(kOwner);
    assert(!g_hw_unrecovered);

    // Allocate a second BO for kOwner and verify it frees cleanly after recovery
    g.bos[1].used = true;
    g.bos[1].handle = 2u;
    g.bos[1].kind = kBoKindAlloc;
    g.bos[1].owner = kOwner;
    g.bos[1].gpu_va = 48u * 4096u;
    g.bos[1].num_pages_4k = 16u;
    g.bos[1].va_alloc_pages = 16u;
    g.bos[1].size_bytes = 16u * 4096u;
    g.bos[1].mem = reinterpret_cast<ravyn::IOBufferMemoryDescriptor *>(0xBEEFu);
    assert(release_owner(kOwner) == 1u);
    assert(!g.bos[1].used && g_bo_freed == 1u);

    delete[] g.bos;
    kpi_IOLockFree(g.lock);
    return 0;
}
