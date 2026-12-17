/* Clean-room IOKit IOAccelerator service (`RavynV3DAccelerator`) & Sandbox-compatible
 * `IOAccelV3DUserClient` for Broadcom VideoCore VII (V3D 7.1.7) on macOS 27.2.1.
 *
 * externalMethod selectors:
 *   0: GET_INFO   -> structOut (DeviceInfo)
 *   1: SET_CLOCKS -> scalarIn[0]=armMHz, scalarIn[1]=v3dMHz -> scalarOut[0..1]=actual
 *   2: CREATE_BO  -> scalarIn[0]=sizeBytes -> scalarOut[0]=handle, [1]=gpuVa, [2]=alignedSize
 *   3: FREE_BO    -> scalarIn[0]=handle
 *   4: SUBMIT_TFU -> structIn (TfuJobReq) -> scalarOut[0]=elapsedUs
 *   5: SUBMIT_CL  -> structIn (ClJobReq)  -> scalarOut[0]=elapsedUs
 *   6: SUBMIT_CSD -> structIn (CsdJobReq) -> scalarOut[0]=elapsedUs
 *   7: CACHE_SYNC -> scalarIn[0]=handle
 * clientMemoryForType(type = boHandle): zero-copy maps BO directly into caller VM!
 */

#include "malum_v3d_service.hpp"
#include "display_bcm2712.hpp"
#include "v3d71_hw.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::v3d_svc {

namespace {

inline constexpr uint32_t kSvcInstanceSize = 0x400u;
inline constexpr uint32_t kUcInstanceSize = 0x200u;
inline constexpr uint32_t kUcTaskOffset = 0x180u;
inline constexpr uint32_t kBoMapWcFlag = 0x80000000u;
inline constexpr IOOptionBits kIOMapCopybackCache = 0x00000300u;
inline constexpr IOOptionBits kIOMapWriteCombineCache = 0x00000400u;
inline constexpr IOOptionBits kMapCopybackCache = kIOMapCopybackCache;
inline constexpr IOOptionBits kMapWriteCombineCache = kIOMapWriteCombineCache;

CustomMetaClass g_svc_meta{};
CustomMetaClass g_uc_meta{};
uint64_t *g_svc_vptr = nullptr;
uint64_t *g_uc_vptr = nullptr;
void *g_svc_instance = nullptr;
using DtorFn = void (*)(void *);
DtorFn g_uc_base_dtor = nullptr;

/* =========================================================================
 * IOAccelV3DUserClient virtual methods
 * ========================================================================= */
const OSMetaClass *uc_getMetaClass(const void *) noexcept { return g_uc_meta.as_meta(); }
OSObject *uc_alloc(const OSMetaClass *) noexcept { return nullptr; }

inline uintptr_t uc_owner(const void *self) noexcept {
    return reinterpret_cast<uintptr_t>(self);
}

void uc_release_bos(void *self, const char *why) noexcept {
    const uint32_t n = v3d::release_owner(uc_owner(self));
    if (n) klog("[RAVYN-V3D] %s: freed %u BO(s) left by client %p\n", why, n, self);
}

void uc_dtor_d1(void *self) noexcept {
    uc_release_bos(self, "dtor");
    if (g_uc_base_dtor) g_uc_base_dtor(self);
}

void uc_dtor_d0(void *self) noexcept {
    uc_dtor_d1(self);
    kpi_IOFreeData(self, kUcInstanceSize);
}

bool uc_initWithTask4(void *self, task_t task, void *security, uint32_t type,
                      OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, security, type, props)) return false;
    *reinterpret_cast<task_t *>(static_cast<uint8_t *>(self) + kUcTaskOffset) = task;
    return true;
}

IOReturn uc_clientClose(void *self) noexcept {
    uc_release_bos(self, "clientClose");
    kpi_IOService_terminate(static_cast<IOService *>(self), 0u);
    return kIOReturnSuccess;
}

/* Memory type 0xFB00 maps the live scanout framebuffer. WindowServer (uid _windowserver, not
 * root) presents through it, so it is open to any client that can open this user client;
 * on this single-user bring-up system that is a documented policy, not an oversight. */
IOReturn uc_clientMemoryForType(void *self, uint32_t type, IOOptionBits *options,
                                IOMemoryDescriptor **memory) noexcept {
    if (!memory || !v3d::is_online()) return kIOReturnBadArgument;
    const bool is_fb = (type == 0xFB00u);
    const bool want_wc = !is_fb && ((type & kBoMapWcFlag) != 0u);
    const uint32_t handle = want_wc ? (type & ~kBoMapWcFlag) : type;
    IOMemoryDescriptor *md =
        is_fb ? display::retain_fb_memory() : v3d::retain_bo_memory(handle, uc_owner(self));
    if (!md) return kIOReturnNotFound;
    *memory = md;
    /* Map write-combined BOs (either created with kBoFlagWriteCombine or mapped with kBoMapWcFlag)
     * with kIOMapWriteCombineCache (0x400, Normal Non-Cacheable) so V3D and CPU stay coherent via dsb sy
     * without per-job dc civac; keep kIOMapCopybackCache (0x300) for legacy BOs and default (0) for
     * HDMI FB (0xFB00). */
    if (options) {
        if (is_fb) {
            *options = 0u;
        } else {
            const bool is_wc = want_wc || v3d::is_bo_write_combined(handle, uc_owner(self));
            *options = is_wc ? kMapWriteCombineCache : kMapCopybackCache;
        }
    }
    return kIOReturnSuccess;
}

uint64_t g_uc_logged_mask = 0ULL;

IOReturn uc_externalMethod(void *self, uint32_t selector, IOExternalMethodArguments *args,
                           IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    if (selector < 64u && !(g_uc_logged_mask & (1ULL << selector))) {
        g_uc_logged_mask |= (1ULL << selector);
        klog("[RAVYN-V3D] uc_externalMethod sel=%u sIn=%u sOut=%u stIn=0x%x stOut=0x%x\n",
             selector, args->scalarInputCount, args->scalarOutputCount,
             args->structureInputSize, args->structureOutputSize);
    }

    switch (selector) {
        case 0u: {  /* GET_INFO */
            if (!args->structureOutput || args->structureOutputSize < sizeof(v3d::DeviceInfo)) {
                return kIOReturnBadArgument;
            }
            v3d::DeviceInfo info{};
            v3d::query_info(info);
            mem_copy(args->structureOutput, &info, sizeof(info));
            args->structureOutputSize = sizeof(info);
            return kIOReturnSuccess;
        }
        case 1u: {  /* SET_CLOCKS */
            if (args->scalarInputCount < 2u || !args->scalarInput) return kIOReturnBadArgument;
            uint32_t actual_arm = 0, actual_v3d = 0;
            mbox::set_target_clocks(static_cast<uint32_t>(args->scalarInput[0]),
                                    static_cast<uint32_t>(args->scalarInput[1]),
                                    &actual_arm, &actual_v3d);
            if (args->scalarOutput && args->scalarOutputCount >= 2u) {
                args->scalarOutput[0] = actual_arm;
                args->scalarOutput[1] = actual_v3d;
                args->scalarOutputCount = 2u;
            }
            return kIOReturnSuccess;
        }
        case 2u: {  /* CREATE_BO */
            if (args->scalarInputCount < 1u || !args->scalarInput ||
                args->scalarOutputCount < 3u || !args->scalarOutput) {
                return kIOReturnBadArgument;
            }
            uint32_t flags = 0u;
            if (args->scalarInputCount >= 2u) {
                if (args->scalarInput[1] > 0xffffffffULL) return kIOReturnBadArgument;
                flags = static_cast<uint32_t>(args->scalarInput[1]);
                if ((flags & ~v3d::kBoFlagsValidMask) != 0u) return kIOReturnBadArgument;
            }
            v3d::BoCreateResult res{};
            if (!v3d::create_bo(static_cast<size_t>(args->scalarInput[0]), uc_owner(self), res, flags)) {
                return kIOReturnNoMemory;
            }
            args->scalarOutput[0] = res.handle;
            args->scalarOutput[1] = res.gpu_va;
            args->scalarOutput[2] = res.aligned_size;
            if (args->scalarOutputCount >= 4u) {
                args->scalarOutput[3] = res.flags;
                args->scalarOutputCount = 4u;
            } else {
                args->scalarOutputCount = 3u;
            }
            return kIOReturnSuccess;
        }
        case 3u: {  /* FREE_BO */
            if (args->scalarInputCount < 1u || !args->scalarInput) return kIOReturnBadArgument;
            return v3d::destroy_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self))
                       ? kIOReturnSuccess
                       : kIOReturnNotFound;
        }
        case 4u: {  /* SUBMIT_TFU */
            if (!args->structureInput || args->structureInputSize < sizeof(v3d::TfuJobReq)) {
                return kIOReturnBadArgument;
            }
            v3d::TfuJobReq req{};
            mem_copy(&req, args->structureInput, sizeof(req));
            uint64_t dt = 0;
            if (!v3d::submit_tfu(req, uc_owner(self), &dt)) return kIOReturnIOError;
            if (args->scalarOutput && args->scalarOutputCount >= 1u) {
                args->scalarOutput[0] = dt;
                args->scalarOutputCount = 1u;
            }
            return kIOReturnSuccess;
        }
        case 5u: {  /* SUBMIT_CL */
            if (!args->structureInput || args->structureInputSize < sizeof(v3d::ClJobReq)) {
                return kIOReturnBadArgument;
            }
            v3d::ClJobReq req{};
            mem_copy(&req, args->structureInput, sizeof(req));
            uint64_t dt = 0;
            if (!v3d::submit_cl(req, uc_owner(self), &dt)) return kIOReturnIOError;
            if (args->scalarOutput && args->scalarOutputCount >= 1u) {
                args->scalarOutput[0] = dt;
                args->scalarOutputCount = 1u;
            }
            return kIOReturnSuccess;
        }
        case 6u: {  /* SUBMIT_CSD */
            if (!args->structureInput || args->structureInputSize < sizeof(v3d::CsdJobReq)) {
                return kIOReturnBadArgument;
            }
            v3d::CsdJobReq req{};
            mem_copy(&req, args->structureInput, sizeof(req));
            uint64_t dt = 0;
            if (!v3d::submit_csd(req, uc_owner(self), &dt)) return kIOReturnIOError;
            if (args->scalarOutput && args->scalarOutputCount >= 1u) {
                args->scalarOutput[0] = dt;
                args->scalarOutputCount = 1u;
            }
            return kIOReturnSuccess;
        }
        case 7u: {  /* CACHE_SYNC */
            if (args->scalarInputCount < 1u || !args->scalarInput) return kIOReturnBadArgument;
            return v3d::cache_sync_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self))
                       ? kIOReturnSuccess
                       : kIOReturnNotFound;
        }
        case 8u: {  /* IMPORT_IOSURFACE -> scalarOut[0]=handle, [1]=gpuVa, [2]=size */
            if (args->scalarInputCount < 1u || !args->scalarInput ||
                args->scalarOutputCount < 3u || !args->scalarOutput) {
                return kIOReturnBadArgument;
            }
            const task_t task = *reinterpret_cast<task_t *>(static_cast<uint8_t *>(self) + kUcTaskOffset);
            v3d::BoCreateResult res{};
            if (!v3d::import_iosurface(static_cast<uint32_t>(args->scalarInput[0]), task, uc_owner(self),
                                       res)) {
                return kIOReturnNotFound;
            }
            args->scalarOutput[0] = res.handle;
            args->scalarOutput[1] = res.gpu_va;
            args->scalarOutput[2] = res.aligned_size;
            args->scalarOutputCount = 3u;
            return kIOReturnSuccess;
        }
        case 9u: {  /* GET_FB_INFO */
            if (!args->scalarOutput || args->scalarOutputCount < 5u) return kIOReturnBadArgument;
            const auto &fb = display::active_fb();
            args->scalarOutput[0] = 0ULL; /* Do not expose raw physical RAM address to userspace */
            args->scalarOutput[1] = fb.width;
            args->scalarOutput[2] = fb.height;
            args->scalarOutput[3] = fb.stride;
            args->scalarOutput[4] = fb.size;
            args->scalarOutputCount = 5u;
            return kIOReturnSuccess;
        }
        case 10u: {  /* GET_FB_GPU_VA -> scalarOut[0]=handle, [1]=gpuVa, [2]=size */
            if (!args->scalarOutput || args->scalarOutputCount < 3u) return kIOReturnBadArgument;
            const auto &fb = display::active_fb();
            v3d::BoCreateResult res{};
            if (!v3d::get_or_map_fb_gpu_va(fb.phys_addr, fb.size, res)) {
                return kIOReturnNotFound;
            }
            args->scalarOutput[0] = res.handle;
            args->scalarOutput[1] = res.gpu_va;
            args->scalarOutput[2] = res.aligned_size;
            args->scalarOutputCount = 3u;
            return kIOReturnSuccess;
        }
        case 11u: {  /* SUBMIT_CL_BATCH (pre-sync + BCL/RCL + post-sync in 1 syscall) */
            if (!args->structureInput || args->structureInputSize < sizeof(v3d::ClBatchReq)) {
                return kIOReturnBadArgument;
            }
            v3d::ClBatchReq req{};
            mem_copy(&req, args->structureInput, sizeof(req));
            uint64_t dt = 0;
            if (!v3d::submit_cl_batch(req, uc_owner(self), &dt)) return kIOReturnIOError;
            if (args->scalarOutput && args->scalarOutputCount >= 1u) {
                args->scalarOutput[0] = dt;
                args->scalarOutputCount = 1u;
            }
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
    }
}

/* =========================================================================
 * RavynV3DAccelerator IOService virtual methods
 * ========================================================================= */
const OSMetaClass *svc_getMetaClass(const void *) noexcept { return g_svc_meta.as_meta(); }
OSObject *svc_alloc(const OSMetaClass *) noexcept { return nullptr; }
void svc_dtor_noop(void *) noexcept {}

IOReturn svc_newUserClient5(void *self, task_t owning_task, void *security_id, uint32_t type,
                            OSDictionary *properties, IOUserClient **handler) noexcept {
    if (!handler) return kIOReturnBadArgument;
    klog("[RAVYN-V3D] newUserClient(type=%u) opening!\n", type);
    void *mem = kpi_IOMallocData(kUcInstanceSize);
    if (!mem) return kIOReturnNoMemory;
    mem_zero(mem, kUcInstanceSize);

    kpi_IOUserClient_ctor(mem, g_uc_meta.as_meta());
    install_vptr(mem, g_uc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_uc_meta.as_meta());

    auto *uc_svc = static_cast<IOService *>(mem);
    if (!uc_initWithTask4(mem, owning_task, security_id, type, properties) ||
        !kpi_IOService_attach(uc_svc, static_cast<IOService *>(self)) ||
        !kpi_IOService_start(uc_svc, static_cast<IOService *>(self))) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mem));
        return kIOReturnError;
    }
    *handler = static_cast<IOUserClient *>(mem);
    return kIOReturnSuccess;
}

IOReturn svc_newUserClient4(void *self, task_t owning_task, void *security_id, uint32_t type,
                            IOUserClient **handler) noexcept {
    return svc_newUserClient5(self, owning_task, security_id, type, nullptr, handler);
}

}  // namespace

bool register_service() noexcept {
    if (!v3d::is_online()) return false;
    if (g_svc_instance) return true;

    const int kext_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    const bool has_iogpu = (kext_rc == 0) &&
                           (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOGPU) != 0ULL);
    klog("[RAVYN-V3D] OSKextLoadKextWithIdentifier(IOGPUFamily) rc=0x%x has_iogpu=%u\n",
         kext_rc, has_iogpu ? 1u : 0u);

    const OSMetaClass *base_meta = has_iogpu ? &kpi_gMetaClass_IOGPU : &kpi_gMetaClass_IOAccelerator;
    const uint64_t *base_vtable  = has_iogpu ? kpi_vtable_IOGPU : kpi_vtable_IOAccelerator;
    const uint32_t base_vslots   = has_iogpu ? kpi::kVtableSlotsIOGPU : kpi::kVtableSlotsIOAccelerator;

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!g_uc_meta.init("IOAccelV3DUserClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize, uc_alloc) ||
        !g_svc_meta.init("RavynV3DAccelerator", base_meta, kSvcInstanceSize, svc_alloc)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        klog("[RAVYN-V3D] failed to init OSMetaClass\n");
        return false;
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);

    g_uc_vptr = clone_vtable(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient);
    g_svc_vptr = clone_vtable(base_vtable, base_vslots);
    g_svc_instance = kpi_IOMallocData(kSvcInstanceSize);
    if (!g_uc_vptr || !g_svc_vptr || !g_svc_instance) return false;

    g_uc_base_dtor = reinterpret_cast<DtorFn>(g_uc_vptr[kpi::kSlotDtorD1]);
    set_vslot(g_uc_vptr, kpi::kSlotDtorD1, uc_dtor_d1);
    set_vslot(g_uc_vptr, kpi::kSlotDtorD0, uc_dtor_d0);
    set_vslot(g_uc_vptr, kpi::kSlotGetMetaClass, uc_getMetaClass);
    set_vslot(g_uc_vptr, kpi::kSlotUCInitWithTask4, uc_initWithTask4);
    set_vslot(g_uc_vptr, kpi::kSlotUCClientClose, uc_clientClose);
    set_vslot(g_uc_vptr, kpi::kSlotUCClientMemoryForType, uc_clientMemoryForType);
    set_vslot(g_uc_vptr, kpi::kSlotUCExternalMethod, uc_externalMethod);

    mem_zero(g_svc_instance, kSvcInstanceSize);
    set_vslot(g_svc_vptr, kpi::kSlotDtorD1, svc_dtor_noop);
    set_vslot(g_svc_vptr, kpi::kSlotDtorD0, svc_dtor_noop);
    set_vslot(g_svc_vptr, kpi::kSlotGetMetaClass, svc_getMetaClass);
    set_vslot(g_svc_vptr, kpi::kSlotNewUserClient5, svc_newUserClient5);
    set_vslot(g_svc_vptr, kpi::kSlotNewUserClient4, svc_newUserClient4);

    auto *svc = static_cast<IOService *>(g_svc_instance);
    if (has_iogpu) {
        kpi_IOGPU_ctor(svc, g_svc_meta.as_meta());
    } else {
        kpi_IOAccelerator_ctor(svc, g_svc_meta.as_meta());
    }
    install_vptr(svc, g_svc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_svc_meta.as_meta());

    if (!kpi_IOService_init(svc, nullptr)) return false;
    kpi_IORegistryEntry_setName(svc, "RavynV3DAccelerator", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "RavynV3DAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOMatchCategory", "IOAccelerator");
    kpi_IORegistryEntry_setPropStr(svc, "IOUserClientClass", "IOAccelV3DUserClient");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginName", "RavynV3DMetal");
    kpi_IORegistryEntry_setPropStr(svc, "MetalPluginClassName", "RavynV3DMTLDevice");
    kpi_IORegistryEntry_setPropStr(svc, "IOGLBundleName", "AppleMetalOpenGLRenderer");
    kpi_IORegistryEntry_setPropStr(svc, "IOGLESBundleName", "AppleMetalGLRenderer");
    kpi_IORegistryEntry_setPropStr(svc, "model", "Broadcom VideoCore VII (V3D 7.1.7)");
    kpi_IORegistryEntry_setPropU64(svc, "IOAccelRevision", 2ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "IOAcceleratorTypes", 1ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "GPUCoreCount", 16ULL, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "V3DMaxClockHz", 1000000000ULL, 32u);

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources)) return false;
    kpi_IOService_start(svc, resources);
    kpi_IOService_registerService(svc, 0u);
    klog("[RAVYN-V3D] Registered RavynV3DAccelerator (%s) + IOAccelV3DUserClient!\n",
         has_iogpu ? "IOGPU" : "IOAccelerator");
    return true;
}

}  // namespace ravyn::v3d_svc
