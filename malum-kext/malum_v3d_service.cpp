/* Clean-room IOKit IOAccelerator service (`RavynV3DAccelerator`) & Sandbox-compatible
 * `IOAccelV3DUserClient` for Broadcom VideoCore VII (V3D 7.1.7) on macOS 27.2.1.
 *
 * ServiceClass/Publication and uAPI v2 queue selectors adapted from Pectin by Cosmo
 * (github.com/Cosmo/pectin), used with permission.
 *
 * externalMethod selectors:
 *   0: GET_INFO        -> structOut (DeviceInfo)
 *   1: SET_CLOCKS      -> scalarIn[0]=armMHz, scalarIn[1]=v3dMHz -> scalarOut[0..1]=actual
 *   2: CREATE_BO       -> scalarIn[0]=sizeBytes -> scalarOut[0]=handle, [1]=gpuVa, [2]=alignedSize
 *   3: FREE_BO         -> scalarIn[0]=handle
 *   4: SUBMIT_TFU      -> structIn (TfuJobReq) -> scalarOut[0]=elapsedUs
 *   5: SUBMIT_CL       -> structIn (ClJobReq)  -> scalarOut[0]=elapsedUs
 *   6: SUBMIT_CSD      -> structIn (CsdJobReq) -> scalarOut[0]=elapsedUs
 *   7: CACHE_SYNC      -> scalarIn[0]=handle
 *   8: IMPORT_SURFACE  -> scalarIn[0]=surfaceId -> scalarOut[0..2]
 *   9: GET_FB_INFO     -> scalarOut[0..4]
 *  10: GET_FB_GPU_VA   -> scalarOut[0..2]
 *  11: SUBMIT_CL_BATCH -> structIn (ClBatchReq) -> scalarOut[0]=elapsedUs
 *  12: SUBMIT_CL2      -> structIn (ClJobReqV2) -> scalarOut[0]=seqno
 *  13: SUBMIT_TFU2     -> structIn (TfuJobReqV2) -> scalarOut[0]=seqno
 *  14: WAIT_SEQNO      -> scalarIn[0]=seqno, [1]=timeoutUs[, [2]=flags] -> scalarOut[0..5]
 *  15: QUERY_QUEUE     -> scalarOut[0..5]
 *  22: SUBMIT_CSD2     -> structIn (CsdJobReqV2) -> scalarOut[0]=seqno
 * clientMemoryForType(type = boHandle): zero-copy maps BO directly into caller VM!
 */

#include "malum_v3d_service.hpp"
#include "display_bcm2712.hpp"
#include "gpu/service_class.hpp"
#include "gpu/submission.hpp"
#include "v3d71_hw.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::v3d_svc {

namespace {

inline constexpr uint32_t kSvcInstanceSize = 0x400u;
inline constexpr uint32_t kUcInstanceSize = 0x200u;
inline constexpr uint32_t kUcTaskOffset = 0x180u;

ServiceClass<kSvcInstanceSize> accelerator{};
ServiceClass<kUcInstanceSize> clients{};
Publication live{};

static_assert(kUcTaskOffset + sizeof(task_t) <= kUcInstanceSize);
inline task_t &client_task(void *self) noexcept {
    return *reinterpret_cast<task_t *>(static_cast<uint8_t *>(self) + kUcTaskOffset);
}

using DtorFn = void (*)(void *);
DtorFn g_uc_base_dtor = nullptr;

/* =========================================================================
 * IOAccelV3DUserClient virtual methods
 * ========================================================================= */
const OSMetaClass *uc_getMetaClass(const void *) noexcept {
    return clients.type.as_meta();
}
OSObject *uc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}

inline uintptr_t uc_owner(const void *self) noexcept {
    return reinterpret_cast<uintptr_t>(self);
}

void uc_release_bos(void *self, const char *why) noexcept {
    v3d::quiesce_owner(uc_owner(self));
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

bool uc_initWithTask4(void *self, task_t task, void *security, uint32_t type, OSDictionary *props) noexcept {
    if (!kpi_IOUserClient_initWithTask4(self, task, security, type, props)) return false;
    client_task(self) = task;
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
    IOMemoryDescriptor *md = (type == PECTIN_FB_PRIMARY) ? display::retain_fb_memory()
                                                         : v3d::retain_bo_memory(type, uc_owner(self));
    if (!md) return kIOReturnNotFound;
    *memory = md;
    /* kIOMapCopybackCache (0x300) maps V3D BOs as Normal Cacheable WB RAM (SIMD memcpy-safe + fast CPU writes,
     * flushed via dc civac in SUBMIT_CL_BATCH / CACHE_SYNC); keep default for HDMI FB (0xFB00). */
    if (options) *options = (type == PECTIN_FB_PRIMARY) ? 0u : 0x00000300u;
    return kIOReturnSuccess;
}

uint64_t g_uc_logged_mask = 0ULL;

void write_queue_reply(IOExternalMethodArguments &args, const v3d::QueueStatus &st) noexcept {
    if (!args.scalarOutput) return;
    if (args.scalarOutputCount >= 5u) {
        args.scalarOutput[0] = st.submitted;
        args.scalarOutput[1] = st.completed;
        args.scalarOutput[2] = st.last_failed;
        args.scalarOutput[3] = st.failed_jobs;
        args.scalarOutput[4] = st.queued;
        if (args.scalarOutputCount >= PECTIN_QUEUE_WORDS) {
            args.scalarOutput[PECTIN_QUEUE_PAIRED] = st.paired;
            args.scalarOutputCount = PECTIN_QUEUE_WORDS;
        } else {
            args.scalarOutputCount = 5u;
        }
    }
}

IOReturn uc_externalMethod(void *self, uint32_t selector, IOExternalMethodArguments *args,
                           IOExternalMethodDispatch *, OSObject *, void *) noexcept {
    if (!args) return kIOReturnBadArgument;
    if (selector < 64u && !(g_uc_logged_mask & (1ULL << selector))) {
        g_uc_logged_mask |= (1ULL << selector);
        klog("[RAVYN-V3D] uc_externalMethod sel=%u sIn=%u sOut=%u stIn=0x%x stOut=0x%x\n", selector,
             args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
             args->structureOutputSize);
    }

    switch (selector) {
    case PECTIN_GPU_INFO: { /* GET_INFO */
        if (!args->structureOutput || args->structureOutputSize < sizeof(v3d::DeviceInfo)) {
            return kIOReturnBadArgument;
        }
        v3d::DeviceInfo info{};
        v3d::query_info(info);
        mem_copy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        return kIOReturnSuccess;
    }
    case PECTIN_SET_CLOCKS: { /* SET_CLOCKS */
        if (args->scalarInputCount < 2u || !args->scalarInput) return kIOReturnBadArgument;
        uint32_t actual_arm = 0, actual_v3d = 0;
        mbox::set_target_clocks(static_cast<uint32_t>(args->scalarInput[0]),
                                static_cast<uint32_t>(args->scalarInput[1]), &actual_arm, &actual_v3d);
        if (args->scalarOutput && args->scalarOutputCount >= 2u) {
            args->scalarOutput[0] = actual_arm;
            args->scalarOutput[1] = actual_v3d;
            args->scalarOutputCount = 2u;
        }
        return kIOReturnSuccess;
    }
    case PECTIN_CREATE_BUFFER: /* CREATE_BO */
        if (!args->scalarInput || !args->scalarInputCount) return kIOReturnBadArgument;
        return publish_buffer(*args, kIOReturnNoMemory, [&](auto &buffer) {
            return v3d::create_bo(static_cast<size_t>(args->scalarInput[0]), uc_owner(self), buffer);
        });
    case PECTIN_RELEASE_BUFFER: { /* FREE_BO */
        if (args->scalarInputCount < 1u || !args->scalarInput) return kIOReturnBadArgument;
        return v3d::destroy_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self))
                   ? kIOReturnSuccess
                   : kIOReturnNotFound;
    }
    case PECTIN_SUBMIT_TFU:
        return submit(*args, uc_owner(self), v3d::submit_tfu);
    case PECTIN_SUBMIT_CL:
        return submit(*args, uc_owner(self), v3d::submit_cl);
    case PECTIN_SUBMIT_CSD:
        return submit(*args, uc_owner(self), v3d::submit_csd);
    case PECTIN_SUBMIT_BATCH:
        return submit(*args, uc_owner(self), v3d::submit_cl_batch);
    case PECTIN_SUBMIT_CL2:
        return submit(*args, uc_owner(self), v3d::submit_cl_v2);
    case PECTIN_SUBMIT_CSD2:
        return submit(*args, uc_owner(self), v3d::submit_csd_v2);
    case PECTIN_SUBMIT_TFU2:
        return submit(*args, uc_owner(self), v3d::submit_tfu_v2);
    case PECTIN_SYNC_BUFFER: { /* CACHE_SYNC */
        if (args->scalarInputCount < 1u || !args->scalarInput) return kIOReturnBadArgument;
        return v3d::cache_sync_bo(static_cast<uint32_t>(args->scalarInput[0]), uc_owner(self))
                   ? kIOReturnSuccess
                   : kIOReturnNotFound;
    }
    case PECTIN_IMPORT_SURFACE: /* IMPORT_IOSURFACE */
        if (!args->scalarInput || !args->scalarInputCount) return kIOReturnBadArgument;
        return publish_buffer(*args, kIOReturnNotFound, [&](auto &buffer) {
            return v3d::import_iosurface(static_cast<uint32_t>(args->scalarInput[0]), client_task(self),
                                         uc_owner(self), buffer);
        });
    case PECTIN_FRAMEBUFFER_INFO: { /* GET_FB_INFO */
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
    case PECTIN_FRAMEBUFFER_VA: /* GET_FB_GPU_VA */
        return publish_buffer(*args, kIOReturnNotFound, [](auto &buffer) {
            const auto &fb = display::active_fb();
            return v3d::get_or_map_fb_gpu_va(fb.phys_addr, fb.size, buffer);
        });
    case PECTIN_WAIT_SEQNO: { /* WAIT_SEQNO */
        if (!args->scalarInput || args->scalarInputCount < 2u || !args->scalarOutput ||
            args->scalarOutputCount < 5u) {
            return kIOReturnBadArgument;
        }
        const uintptr_t release_owner =
            (args->scalarInputCount >= 3u && (args->scalarInput[2] & PECTIN_WAIT_RELEASE)) ? uc_owner(self)
                                                                                           : 0u;
        v3d::QueueStatus st{};
        (void)v3d::wait_seqno(args->scalarInput[0], args->scalarInput[1], st, release_owner);
        write_queue_reply(*args, st);
        return completion(st.outcome);
    }
    case PECTIN_QUERY_QUEUE: { /* QUERY_QUEUE */
        if (!args->scalarOutput || args->scalarOutputCount < 5u) return kIOReturnBadArgument;
        v3d::QueueStatus st{};
        v3d::query_queue(st);
        write_queue_reply(*args, st);
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

/* =========================================================================
 * RavynV3DAccelerator IOService virtual methods
 * ========================================================================= */
const OSMetaClass *svc_getMetaClass(const void *) noexcept {
    return accelerator.type.as_meta();
}
OSObject *svc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void svc_dtor_noop(void *) noexcept {}

IOReturn svc_newUserClient5(void *self, task_t owning_task, void *security_id, uint32_t type,
                            OSDictionary *properties, IOUserClient **handler) noexcept {
    klog("[RAVYN-V3D] newUserClient(type=%u) opening!\n", type);
    return clients.open(static_cast<IOService *>(self), handler, [&](IOService *uc) {
        return uc_initWithTask4(uc, owning_task, security_id, type, properties);
    });
}

IOReturn svc_newUserClient4(void *self, task_t owning_task, void *security_id, uint32_t type,
                            IOUserClient **handler) noexcept {
    return svc_newUserClient5(self, owning_task, security_id, type, nullptr, handler);
}

} // namespace

bool register_service() noexcept {
    if (!v3d::is_online()) return false;
    return live.install([]() -> IOService * {
        const int kext_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
        const bool has_iogpu =
            (kext_rc == 0) && (*reinterpret_cast<const volatile uint64_t *>(&kpi_gMetaClass_IOGPU) != 0ULL);
        klog("[RAVYN-V3D] OSKextLoadKextWithIdentifier(IOGPUFamily) rc=0x%x has_iogpu=%u\n", kext_rc,
             has_iogpu ? 1u : 0u);

        const OSMetaClass *base_meta = has_iogpu ? &kpi_gMetaClass_IOGPU : &kpi_gMetaClass_IOAccelerator;
        const uint64_t *base_vtable = has_iogpu ? kpi_vtable_IOGPU : kpi_vtable_IOAccelerator;
        const uint32_t base_vslots = has_iogpu ? kpi::kVtableSlotsIOGPU : kpi::kVtableSlotsIOAccelerator;

        void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
        if (!mod) {
            klog("[RAVYN-V3D] OSMetaClass::preModLoad failed\n");
            return nullptr;
        }
        const bool meta_ok =
            clients.type.init("IOAccelV3DUserClient", &kpi_gMetaClass_IOUserClient, kUcInstanceSize,
                              uc_alloc) &&
            accelerator.type.init("RavynV3DAccelerator", base_meta, kSvcInstanceSize, svc_alloc);
        const int post_rc = kpi_OSMetaClass_postModLoad(mod);
        if (!meta_ok || post_rc != 0) {
            klog("[RAVYN-V3D] failed to register OSMetaClass (init=%d post_rc=0x%x)\n", meta_ok ? 1 : 0,
                 post_rc);
            return nullptr;
        }

        if (!clients.prepare(kpi_vtable_IOUserClient, kpi::kVtableSlotsIOUserClient, [](uint64_t *vt) {
                g_uc_base_dtor = reinterpret_cast<DtorFn>(vt[kpi::kSlotDtorD1]);
                set_vslot(vt, kpi::kSlotDtorD1, uc_dtor_d1);
                set_vslot(vt, kpi::kSlotDtorD0, uc_dtor_d0);
                set_vslot(vt, kpi::kSlotGetMetaClass, uc_getMetaClass);
                set_vslot(vt, kpi::kSlotUCInitWithTask4, uc_initWithTask4);
                set_vslot(vt, kpi::kSlotUCClientClose, uc_clientClose);
                set_vslot(vt, kpi::kSlotUCClientMemoryForType, uc_clientMemoryForType);
                set_vslot(vt, kpi::kSlotUCExternalMethod, uc_externalMethod);
            })) {
            return nullptr;
        }

        if (!accelerator.prepare(base_vtable, base_vslots, [](uint64_t *vt) {
                set_vslot(vt, kpi::kSlotDtorD1, svc_dtor_noop);
                set_vslot(vt, kpi::kSlotDtorD0, svc_dtor_noop);
                set_vslot(vt, kpi::kSlotGetMetaClass, svc_getMetaClass);
                set_vslot(vt, kpi::kSlotNewUserClient5, svc_newUserClient5);
                set_vslot(vt, kpi::kSlotNewUserClient4, svc_newUserClient4);
            })) {
            return nullptr;
        }

        IOService *svc = accelerator.create(has_iogpu ? kpi_IOGPU_ctor : kpi_IOAccelerator_ctor);
        if (!svc || !kpi_IOService_init(svc, nullptr)) return nullptr;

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
        if (!resources || !kpi_IOService_attach(svc, resources)) return nullptr;
        kpi_IOService_start(svc, resources);
        kpi_IOService_registerService(svc, 0u);
        klog("[RAVYN-V3D] Registered RavynV3DAccelerator (%s) + IOAccelV3DUserClient!\n",
             has_iogpu ? "IOGPU" : "IOAccelerator");
        return svc;
    });
}

} // namespace ravyn::v3d_svc
