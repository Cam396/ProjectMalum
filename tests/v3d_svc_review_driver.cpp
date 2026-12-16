// Host regression test for malum_v3d_service.cpp (Issues #6 and #7).
// Verifies:
//   - register_service() refuses to publish if preModLoad returns nullptr or postModLoad != 0
//   - Actual PECTIN_WAIT_SEQNO externalMethod selector translates every JobOutcome to IOReturn

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "display_bcm2712.hpp"
#include "malum_v3d_service.hpp"
#include "v3d71_hw.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace {

bool g_fail_premodload = false;
int g_postmodload_rc = 0;
uint32_t g_registered = 0u;
ravyn::v3d::JobOutcome g_mock_outcome = ravyn::v3d::JobOutcome::Succeeded;
ravyn::IOService *g_published_svc = nullptr;

}  // namespace

extern "C" {
extern const uint64_t kpi_vtable_OSMetaClass[64] = {};
extern const uint64_t kpi_vtable_IOUserClient[400] = {};
extern const uint64_t kpi_vtable_IOAccelerator[400] = {};
extern const uint64_t kpi_vtable_IOGPU[400] = {};
uint8_t kpi_gMetaClass_IOUserClient_s[64] = {1};
uint8_t kpi_gMetaClass_IOAccelerator_s[64] = {1};
uint8_t kpi_gMetaClass_IOGPU_s[64] = {0};
extern const ravyn::OSMetaClass kpi_gMetaClass_IOUserClient
    __attribute__((alias("kpi_gMetaClass_IOUserClient_s")));
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAccelerator
    __attribute__((alias("kpi_gMetaClass_IOAccelerator_s")));
extern const ravyn::OSMetaClass kpi_gMetaClass_IOGPU
    __attribute__((alias("kpi_gMetaClass_IOGPU_s")));

void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
void *kpi_IOMallocData(uint64_t sz) { return new uint8_t[sz](); }
void kpi_IOFreeData(void *p, uint64_t) { delete[] static_cast<uint8_t *>(p); }
int kpi_OSKextLoadKextWithIdentifier(const char *) { return -1; }
void *kpi_OSMetaClass_preModLoad(const char *) {
    if (g_fail_premodload) return nullptr;
    static int h;
    return &h;
}
int kpi_OSMetaClass_postModLoad(void *) { return g_postmodload_rc; }
void kpi_OSMetaClass_ctor(ravyn::OSMetaClass *, const char *, const ravyn::OSMetaClass *, uint32_t) {}
void kpi_OSMetaClass_instanceConstructed(const ravyn::OSMetaClass *) {}
void kpi_IOUserClient_ctor(void *, const ravyn::OSMetaClass *) {}
bool kpi_IOUserClient_initWithTask4(void *, ravyn::task_t, void *, uint32_t, ravyn::OSDictionary *) {
    return true;
}
void kpi_IOAccelerator_ctor(void *, const ravyn::OSMetaClass *) {}
void kpi_IOGPU_ctor(void *, const ravyn::OSMetaClass *) {}
bool kpi_IOService_init(ravyn::IOService *, ravyn::OSDictionary *) { return true; }
ravyn::IOService *kpi_IOService_getResourceService(void) {
    static uint64_t res[8];
    return reinterpret_cast<ravyn::IOService *>(res);
}
bool kpi_IOService_attach(ravyn::IOService *, ravyn::IOService *) { return true; }
bool kpi_IOService_start(ravyn::IOService *, ravyn::IOService *) { return true; }
void kpi_IOService_registerService(ravyn::IOService *svc, uint32_t) {
    ++g_registered;
    g_published_svc = svc;
}
bool kpi_IOService_terminate(ravyn::IOService *, uint32_t) { return true; }
void kpi_IORegistryEntry_setName(void *, const char *, const ravyn::IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) { return true; }
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, uint32_t) { return true; }
void kpi_OSObject_release(const ravyn::OSObject *) {}
}  // extern "C"

namespace ravyn::display {
const FramebufferDesc &active_fb() noexcept {
    static FramebufferDesc fb{};
    return fb;
}
IOMemoryDescriptor *retain_fb_memory() noexcept { return nullptr; }
}  // namespace ravyn::display

namespace ravyn::mbox {
void set_target_clocks(uint32_t, uint32_t, uint32_t *, uint32_t *) noexcept {}
}  // namespace ravyn::mbox

namespace ravyn::v3d {
bool is_online() noexcept { return true; }
void query_info(DeviceInfo &) noexcept {}
bool create_bo(size_t, uintptr_t, BoCreateResult &) noexcept { return false; }
bool import_iosurface(uint32_t, task_t, uintptr_t, BoCreateResult &) noexcept { return false; }
bool get_or_map_fb_gpu_va(uint64_t, size_t, BoCreateResult &) noexcept { return false; }
bool destroy_bo(uint32_t, uintptr_t) noexcept { return false; }
uint32_t release_owner(uintptr_t) noexcept { return 0u; }
IOMemoryDescriptor *retain_bo_memory(uint32_t, uintptr_t) noexcept { return nullptr; }
bool cache_sync_bo(uint32_t, uintptr_t) noexcept { return false; }
bool submit_tfu(const TfuJobReq &, uintptr_t, uint64_t *) noexcept { return false; }
bool submit_cl(const ClJobReq &, uintptr_t, uint64_t *) noexcept { return false; }
bool submit_cl_batch(const ClBatchReq &, uintptr_t, uint64_t *) noexcept { return false; }
bool submit_csd(const CsdJobReq &, uintptr_t, uint64_t *) noexcept { return false; }
V2Result submit_cl_v2(const ClJobReqV2 &, uintptr_t, uint64_t *) noexcept { return V2Result::kOffline; }
V2Result submit_csd_v2(const CsdJobReqV2 &, uintptr_t, uint64_t *) noexcept { return V2Result::kOffline; }
V2Result submit_tfu_v2(const TfuJobReqV2 &, uintptr_t, uint64_t *) noexcept { return V2Result::kOffline; }
bool wait_seqno(uint64_t seqno, uint64_t, QueueStatus &st, uintptr_t) noexcept {
    st = {};
    st.submitted = seqno;
    st.completed = (g_mock_outcome == JobOutcome::Pending) ? 0u : seqno;
    st.outcome = g_mock_outcome;
    return st.outcome == JobOutcome::Succeeded;
}
void query_queue(QueueStatus &st) noexcept { st = {}; }
void quiesce_owner(uintptr_t) noexcept {}
}  // namespace ravyn::v3d

#include "malum_v3d_service.cpp"

int main() {
    using namespace ravyn;
    using namespace ravyn::v3d_svc;

    // 1. Issue #6: preModLoad failure prevents publication
    g_fail_premodload = true;
    assert(!register_service());
    assert(g_registered == 0u);

    // Reset Publication for next test
    live = Publication{};
    g_fail_premodload = false;
    g_postmodload_rc = -1;
    assert(!register_service());
    assert(g_registered == 0u);

    // 2. Happy path registers service
    live = Publication{};
    g_postmodload_rc = 0;
    assert(register_service());
    assert(g_registered == 1u && g_published_svc != nullptr);

    // 3. Issue #7: Exercise the actual PECTIN_WAIT_SEQNO externalMethod selector for every JobOutcome
    struct Case {
        v3d::JobOutcome outcome;
        IOReturn expected;
    };
    const Case cases[] = {
        {v3d::JobOutcome::Succeeded, kIOReturnSuccess},
        {v3d::JobOutcome::Pending, static_cast<IOReturn>(0xe00002d6U)},
        {v3d::JobOutcome::Failed, kIOReturnIOError},
        {v3d::JobOutcome::Cancelled, kIOReturnAborted},
        {v3d::JobOutcome::Expired, kIOReturnNotFound},
    };
    uint64_t dummy_uc[64] = {};
    for (const auto &c : cases) {
        g_mock_outcome = c.outcome;
        uint64_t sin[2] = {42u, 1000u};
        uint64_t sout[6] = {};
        IOExternalMethodArguments args{};
        args.scalarInput = sin;
        args.scalarInputCount = 2u;
        args.scalarOutput = sout;
        args.scalarOutputCount = 6u;
        const IOReturn rc =
            uc_externalMethod(dummy_uc, PECTIN_WAIT_SEQNO, &args, nullptr, nullptr, nullptr);
        assert(rc == c.expected);
    }

    return 0;
}
