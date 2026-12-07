#pragma once
/* Clean-room freestanding C++20 Darwin/IOKit KPI layer for macOS 27.2.1 (vma2).
 *
 * All kernel symbol addresses and vtable slot indices are auto-generated from
 * vma2_arm64.img by gen_vma2_kpi.py (zero hardcoded offsets).
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi_slots.hpp"

namespace ravyn {

using IOReturn = int32_t;
using IOOptionBits = uint32_t;
using IODirection = uint32_t;
using IOByteCount = uint64_t;
using addr64_t = uint64_t;
using task_t = void *;

/* Standard Darwin IOKit return codes */
inline constexpr IOReturn kIOReturnSuccess     = 0;
inline constexpr IOReturn kIOReturnError       = static_cast<IOReturn>(0xe00002bcU);
inline constexpr IOReturn kIOReturnNoMemory    = static_cast<IOReturn>(0xe00002bdU);
inline constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2U);
inline constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7U);
inline constexpr IOReturn kIOReturnIOError     = static_cast<IOReturn>(0xe00002caU);
inline constexpr IOReturn kIOReturnLockedWrite = static_cast<IOReturn>(0xe00002d3U);
inline constexpr IOReturn kIOReturnNotReady    = static_cast<IOReturn>(0xe00002d8U);
inline constexpr IOReturn kIOReturnOffline     = static_cast<IOReturn>(0xe00002d9U);
inline constexpr IOReturn kIOReturnNotOpen     = static_cast<IOReturn>(0xe00002cdU);
inline constexpr IOReturn kIOReturnBusy        = static_cast<IOReturn>(0xe00002d5U);
inline constexpr IOReturn kIOReturnNotFound    = static_cast<IOReturn>(0xe00002f0U);

/* IOMemoryDescriptor / IOBufferMemoryDescriptor flags (Darwin IOMemoryDescriptor.h):
 *   kIODirectionIn  = 0x1 (device -> host RAM, i.e. READ)
 *   kIODirectionOut = 0x2 (host RAM -> device, i.e. WRITE) */
inline constexpr IODirection  kIODirectionIn            = 0x1u;
inline constexpr IODirection  kIODirectionOut           = 0x2u;
inline constexpr IODirection  kIODirectionInOut         = 0x3u;
inline constexpr IOOptionBits kIOMemoryKernelUserShared = 0x00000100u;

inline constexpr size_t kHostPageSize = 16384u;  /* Apple ARM64 16 KiB pages */

/* Opaque Darwin / IOKit types */
struct IOLock;
struct OSObject;
struct OSMetaClass;
struct OSDictionary;
struct IORegistryPlane;
struct IOService;
struct IOUserClient;
struct IOMemoryDescriptor;
struct IOMemoryMap;
struct IOBufferMemoryDescriptor;
struct OSData;
struct IOSurface;
struct IOSurfaceRoot;

struct IOStorageAttributes {
    uint32_t options;
    uint32_t reserved0;
    uint64_t reserved[4];
};

using IOStorageCompletionAction = void (*)(void *target, void *parameter,
                                           IOReturn status, uint64_t actualByteCount);

struct IOStorageCompletion {
    void *target;
    IOStorageCompletionAction action;
    void *parameter;
};

/* Verified macOS 27 ARM64 IOExternalMethodArguments layout */
struct IOExternalMethodArguments {
    uint32_t version;
    uint32_t selector;
    uint32_t asyncWakePort;
    uint32_t _pad0;
    uint64_t *asyncReference;
    uint32_t asyncReferenceCount;
    uint32_t _pad1;
    const uint64_t *scalarInput;
    uint32_t scalarInputCount;
    uint32_t _pad2;
    const void *structureInput;
    uint32_t structureInputSize;
    uint32_t _pad3;
    IOMemoryDescriptor *structureInputDescriptor;
    uint64_t *scalarOutput;
    uint32_t scalarOutputCount;
    uint32_t _pad4;
    void *structureOutput;
    uint32_t structureOutputSize;
    uint32_t _pad5;
    IOMemoryDescriptor *structureOutputDescriptor;
    uint32_t structureOutputMaximumSize;
    uint32_t _pad6;
};

struct IOExternalMethodDispatch;

using IOThreadFunc = void (*)(void *arg);

}  // namespace ravyn

/* Kernel KPI symbols provided by vma2_kpi_addrs.ld */
extern "C" {

void kpi_IOLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void kpi_IODelay(unsigned int microseconds);
void kpi_IOSleep(unsigned int milliseconds);
uintptr_t kpi_ml_io_map(uint64_t phys_addr, uint64_t size);
void *kpi_IOMallocData(size_t size);
void kpi_IOFreeData(void *address, size_t size);
ravyn::IOLock *kpi_IOLockAlloc(void);
void kpi_IOLockLock(ravyn::IOLock *lock);
void kpi_IOLockUnlock(ravyn::IOLock *lock);
int kpi_PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);
void kpi_clock_get_uptime(uint64_t *result);
void kpi_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
void *kpi_IOCreateThread(ravyn::IOThreadFunc fn, void *arg);
int kpi_IOFindBSDRoot(char *rootName, unsigned int rootNameSize, uint32_t *rootDev, uint32_t *flags);
int kpi_OSKextLoadKextWithIdentifier(const char *kext_id);

/* OSMetaClass / OSObject */
void *kpi_OSMetaClass_preModLoad(const char *kmodName);
int kpi_OSMetaClass_postModLoad(void *loadHandle);
void kpi_OSMetaClass_ctor(ravyn::OSMetaClass *self, const char *className,
                          const ravyn::OSMetaClass *superClass, unsigned int classSize);
void kpi_OSMetaClass_instanceConstructed(const ravyn::OSMetaClass *self);
void kpi_OSObject_retain(const ravyn::OSObject *self);
void kpi_OSObject_release(const ravyn::OSObject *self);
ravyn::OSData *kpi_OSData_withBytes(const void *bytes, unsigned int numBytes);

/* IORegistryEntry / IOService / Display */
struct PE_Video {
    unsigned long v_baseAddr;
    unsigned long v_rowBytes;
    unsigned long v_width;
    unsigned long v_height;
    unsigned long v_depth;
    unsigned long v_display;
    char v_pixelFormat[64];
    unsigned long v_offset;
    unsigned long v_length;
    unsigned char v_rotate;
    unsigned char v_scale;
    char reserved1[2];
    long reserved2;
};

ravyn::IOService *kpi_IOService_getResourceService(void);
ravyn::IOService *kpi_IOService_getPlatform(void);
ravyn::OSDictionary *kpi_IOService_serviceMatching(const char *name, ravyn::OSDictionary *table);
ravyn::IOService *kpi_IOService_copyMatchingService(ravyn::OSDictionary *matching);
ravyn::IOReturn kpi_IOPlatformExpert_getConsoleInfo(ravyn::IOService *platform, PE_Video *displayInfo);
ravyn::IOReturn kpi_IOPlatformExpert_setConsoleInfo(ravyn::IOService *platform, PE_Video *displayInfo,
                                                    unsigned int op);
ravyn::IOService *kpi_IOBootFramebuffer_alloc(const ravyn::OSMetaClass *mc);
ravyn::IOService *kpi_IOBootFramebuffer_probe(ravyn::IOService *self, ravyn::IOService *provider, int32_t *score);
void kpi_IOService_ctor(ravyn::IOService *self, const ravyn::OSMetaClass *mc);
bool kpi_IOService_init(ravyn::IOService *self, ravyn::OSDictionary *props);
bool kpi_IOService_attach(ravyn::IOService *self, ravyn::IOService *provider);
bool kpi_IOService_start(ravyn::IOService *self, ravyn::IOService *provider);
void kpi_IOService_registerService(ravyn::IOService *self, ravyn::IOOptionBits options);
bool kpi_IOService_terminate(ravyn::IOService *self, ravyn::IOOptionBits options);
void kpi_IORegistryEntry_setName(void *self, const char *name, const ravyn::IORegistryPlane *plane);
bool kpi_IORegistryEntry_setPropStr(void *self, const char *key, const char *val);
bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t val, unsigned int bits);
bool kpi_IORegistryEntry_setPropBool(void *self, const char *key, bool val);
bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, ravyn::OSObject *val);
uint64_t kpi_IORegistryEntry_getRegistryEntryID(void *self);

/* IOBlockStorageDevice */
void kpi_IOBlockStorageDevice_ctor(void *self, const ravyn::OSMetaClass *mc);
bool kpi_IOBlockStorageDevice_init(void *self, ravyn::OSDictionary *props);

/* IOUserClient, IOAccelerator, IOGPU, IOMobileFramebuffer, IOEthernetInterface */
void kpi_IOUserClient_ctor(void *self, const ravyn::OSMetaClass *mc);
bool kpi_IOUserClient_initWithTask4(void *self, ravyn::task_t task, void *securityID,
                                    uint32_t type, ravyn::OSDictionary *properties);
void kpi_IOAccelerator_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOGPU_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOMobileFramebuffer_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOMobileFramebufferLegacy_ctor(void *self, const ravyn::OSMetaClass *mc);
void kpi_IOEthernetInterface_ctor(void *self, const ravyn::OSMetaClass *mc);

/* IOSurface */
ravyn::IOSurface *kpi_IOSurfaceRoot_lookupSurface(ravyn::IOSurfaceRoot *root, uint32_t surfaceID, ravyn::task_t task);
ravyn::IOMemoryDescriptor *kpi_IOSurface_getMemoryDescriptor(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getWidth(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getHeight(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getBytesPerRow(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getBytesPerElement(const ravyn::IOSurface *surf);
uint32_t kpi_IOSurface_getPixelFormat(const ravyn::IOSurface *surf);

/* IOMemoryDescriptor / IOBufferMemoryDescriptor / IOMemoryMap */
ravyn::IOMemoryDescriptor *kpi_IOMemoryDescriptor_withPhysicalAddress(
    ravyn::addr64_t address, ravyn::IOByteCount withLength, ravyn::IODirection withDirection);
ravyn::IOMemoryMap *kpi_IOMemoryDescriptor_map(ravyn::IOMemoryDescriptor *self, ravyn::IOOptionBits options);
uintptr_t kpi_IOMemoryMap_getVirtualAddress(ravyn::IOMemoryMap *self);
ravyn::IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(
    ravyn::IOOptionBits options, size_t capacity, size_t alignment);
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(ravyn::IOBufferMemoryDescriptor *self);
ravyn::IODirection kpi_IOMemoryDescriptor_getDirection(const ravyn::IOMemoryDescriptor *self);
ravyn::IOByteCount kpi_IOMemoryDescriptor_getLength(const ravyn::IOMemoryDescriptor *self);
ravyn::IOByteCount kpi_IOMemoryDescriptor_readBytes(ravyn::IOMemoryDescriptor *self,
                                                    ravyn::IOByteCount offset, void *bytes,
                                                    ravyn::IOByteCount withLength);
ravyn::IOByteCount kpi_IOMemoryDescriptor_writeBytes(ravyn::IOMemoryDescriptor *self,
                                                     ravyn::IOByteCount offset, const void *bytes,
                                                     ravyn::IOByteCount withLength);
ravyn::IOReturn kpi_IOGeneralMemoryDescriptor_prepare(ravyn::IOMemoryDescriptor *self,
                                                      ravyn::IODirection forDirection);
ravyn::IOReturn kpi_IOGeneralMemoryDescriptor_complete(ravyn::IOMemoryDescriptor *self,
                                                       ravyn::IODirection forDirection);
ravyn::addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(ravyn::IOMemoryDescriptor *self,
                                                                 ravyn::IOByteCount offset,
                                                                 ravyn::IOByteCount *length,
                                                                 ravyn::IOOptionBits options);

/* Base vtable symbols & gMetaClass singletons */
extern const uint64_t kpi_vtable_OSMetaClass[];
extern const uint64_t kpi_vtable_IOService[];
extern const uint64_t kpi_vtable_IOBlockStorageDevice[];
extern const uint64_t kpi_vtable_IOUserClient[];
extern const uint64_t kpi_vtable_IOAccelerator[];
extern const uint64_t kpi_vtable_IOGPU[];
extern const uint64_t kpi_vtable_IOMobileFramebuffer[];
extern const uint64_t kpi_vtable_IOMobileFramebufferLegacy[];
extern const uint64_t kpi_vtable_IOEthernetInterface[];
extern const ravyn::OSMetaClass kpi_gMetaClass_IOService;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOBlockStorageDevice;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOUserClient;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOAccelerator;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOGPU;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOBootFramebuffer;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOMobileFramebuffer;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOMobileFramebufferLegacy;
extern const ravyn::OSMetaClass kpi_gMetaClass_IOEthernetInterface;

}  // extern "C"

namespace ravyn {

/* Minimal freestanding memory helpers (avoids compiler calls to libc memcpy/memset) */
extern "C" void ravyn_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count);

template <typename T>
inline uint64_t to_darwin_vararg(T v) noexcept {
    if constexpr (__is_pointer(T)) {
        return reinterpret_cast<uint64_t>(v);
    } else {
        return static_cast<uint64_t>(v);
    }
}

/* Darwin ARM64 PCS passes variadic arguments on the stack (unlike ELF AAPCS64 x1..x7).
 * klog() marshals all arguments cleanly onto [sp + 0..] before calling XNU's _IOLog. */
template <typename... Args>
inline void klog(const char *fmt, Args... args) noexcept {
    if constexpr (sizeof...(Args) == 0) {
        ravyn_darwin_iolog_tramp(fmt, nullptr, 0u);
    } else {
        const uint64_t packed[sizeof...(Args)] = {to_darwin_vararg(args)...};
        ravyn_darwin_iolog_tramp(fmt, packed, sizeof...(Args));
    }
}

inline void mem_zero(void *dst, size_t len) noexcept {
    auto *p = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

inline void mem_copy(void *dst, const void *src, size_t len) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
}

inline uint64_t now_usec() noexcept {
    uint64_t abstime = 0;
    uint64_t ns = 0;
    kpi_clock_get_uptime(&abstime);
    kpi_absolutetime_to_nanoseconds(abstime, &ns);
    return ns / 1000ULL;
}

/* Sub-millisecond hardware timer spin via ARM Generic Timer (CNTVCT_EL0 / CNTFRQ_EL0).
 * Deterministic across all cores without triggering a sleeping timer callout. */
inline void udelay(uint32_t us) noexcept {
    if (us == 0u) return;
    uint64_t freq = 0;
    uint64_t start = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq == 0u) freq = 54000000ULL;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(start));
    const uint64_t ticks = (static_cast<uint64_t>(us) * freq + 999999ULL) / 1000000ULL;
    for (;;) {
        uint64_t cur = 0;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cur));
        if ((cur - start) >= ticks) break;
    }
}

inline void cpu_cache_clean_inv(void *vaddr, size_t len) noexcept {
    uintptr_t p = reinterpret_cast<uintptr_t>(vaddr) & ~63ULL;
    const uintptr_t end = reinterpret_cast<uintptr_t>(vaddr) + len;
    for (; p < end; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void complete_storage(IOStorageCompletion *completion, IOReturn status,
                             uint64_t actualBytes) noexcept {
    if (completion && completion->action) {
        completion->action(completion->target, completion->parameter, status, actualBytes);
    }
}

/* Device-nGnRnE MMIO region backed by XNU ml_io_map() */
class MmioRegion {
public:
    bool map(uint64_t phys, size_t size) noexcept {
        const uint64_t page_base = phys & ~(static_cast<uint64_t>(kHostPageSize) - 1ULL);
        const uint64_t offset = phys - page_base;
        const size_t map_len = (offset + size + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
        const uintptr_t va = kpi_ml_io_map(page_base, map_len);
        if (va == 0) return false;
        base_ = reinterpret_cast<volatile uint8_t *>(va + offset);
        size_ = size;
        return true;
    }

    bool valid() const noexcept { return base_ != nullptr; }
    volatile uint8_t *raw() const noexcept { return base_; }

    uint32_t rd32(uint32_t off) const noexcept {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base_ + off);
        __asm__ volatile("dmb ld" ::: "memory");
        return v;
    }

    void wr32(uint32_t off, uint32_t val) const noexcept {
        __asm__ volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base_ + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }

private:
    volatile uint8_t *base_ = nullptr;
    size_t size_ = 0;
};

/* Clone a kernel C++ vtable into IOMallocData() storage and return its vptr (&table[2]). */
inline uint64_t *clone_vtable(const uint64_t *src_ztv, uint32_t num_slots) noexcept {
    const size_t words = static_cast<size_t>(num_slots) + 2u;
    auto *copy = static_cast<uint64_t *>(kpi_IOMallocData(words * sizeof(uint64_t)));
    if (!copy) return nullptr;
    for (size_t i = 0; i < words; ++i) copy[i] = src_ztv[i];
    return copy + 2;
}

template <typename Fn>
inline void set_vslot(uint64_t *vptr, uint32_t slot, Fn fn) noexcept {
    vptr[slot] = reinterpret_cast<uint64_t>(fn);
}

inline void install_vptr(void *obj, const uint64_t *vptr) noexcept {
    *reinterpret_cast<const uint64_t **>(obj) = vptr;
}

/* Custom runtime OSMetaClass storage (sizeof(OSMetaClass) == 40B; we reserve 64B). */
struct alignas(8) CustomMetaClass {
    uint8_t storage[64];
    uint64_t *vptr;

    OSMetaClass *as_meta() noexcept { return reinterpret_cast<OSMetaClass *>(storage); }
    const OSMetaClass *as_meta() const noexcept {
        return reinterpret_cast<const OSMetaClass *>(storage);
    }

    bool init(const char *name, const OSMetaClass *super_mc, uint32_t instance_size,
              OSObject *(*alloc_fn)(const OSMetaClass *)) noexcept {
        mem_zero(storage, sizeof(storage));
        vptr = clone_vtable(kpi_vtable_OSMetaClass, kpi::kVtableSlotsOSMetaClass);
        if (!vptr) return false;
        kpi_OSMetaClass_ctor(as_meta(), name, super_mc, instance_size);
        set_vslot(vptr, kpi::kSlotMetaClassAlloc, alloc_fn);
        install_vptr(storage, vptr);
        return true;
    }
};

}  // namespace ravyn
