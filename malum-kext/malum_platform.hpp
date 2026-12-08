#pragma once
/* Shared BCM2712 + RP1 freestanding C++20 platform primitives for malum-kext.
 *
 * Consolidates demonstrated cross-driver infrastructure used by SDHCI, RP1 Ethernet,
 * RP1 USB 3.0 xHCI, VideoCore VII V3D, Display, and BCM2712 PCIe/NVMe:
 *   - Typed physical/DMA/GPU address aliases and RP1 inbound DMA window mapping
 *   - Explicit ARM64 memory barriers and bounded register polling
 *   - RAII ScopedIoLock and coherent uncached DMA ring allocator
 *   - Overflow-safe integer arithmetic for userspace trust-boundary checks
 *   - BCM2712 PCIe1 (x1 FFC NVMe) & PCIe2 (RP1) root-complex register map
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

namespace ravyn::platform {

using phys_addr_t = uint64_t;
using dma_addr_t = uint64_t;
using gpu_va_t = uint32_t;

/* BCM2712 PCIe2 -> RP1 hole-free 64 GiB inbound DMA window (RC_BAR4 @ 0x10_0000_0000 -> Host 0x0). */
inline constexpr dma_addr_t kRp1DmaWindowBase = 0x1000000000ULL;
inline constexpr uint64_t kRp1DmaWindowLimit = 0x1000000000ULL; /* 64 GiB contiguous */

/* BCM2712 PCIe Root Complex MMIO bases (Pi 5 DTB):
 *   - PCIe1 (x1 FFC NVMe connector): 0x1000110000
 *   - PCIe2 (RP1 southbridge):       0x1000120000
 */
inline constexpr phys_addr_t kPcie1RcBase = 0x1000110000ULL;
inline constexpr phys_addr_t kPcie2RcBase = 0x1000120000ULL;
inline constexpr phys_addr_t kPcie1MemBase = 0x1B00000000ULL; /* 32/64-bit outbound BAR window */
inline constexpr phys_addr_t kRp1Bar1Base = 0x1C00000000ULL;

/* Broadcom STB / BCM2712 PCIe RC register offsets */
inline constexpr uint32_t kPcieMiscCtrl = 0x4008u;
inline constexpr uint32_t kPcieMiscCpu2PcieMemWin0Lo = 0x400Cu;
inline constexpr uint32_t kPcieMiscCpu2PcieMemWin0Hi = 0x4010u;
inline constexpr uint32_t kPcieMiscRcBar1CfgLo = 0x402Cu;
inline constexpr uint32_t kPcieMiscRcBar1CfgHi = 0x4030u;
inline constexpr uint32_t kPcieMiscRcBar2CfgLo = 0x4034u;
inline constexpr uint32_t kPcieMiscRcBar2CfgHi = 0x4038u;
inline constexpr uint32_t kPcieMiscRcBar3CfgLo = 0x403Cu;
inline constexpr uint32_t kPcieMiscRcBar3CfgHi = 0x4040u;
inline constexpr uint32_t kPcieMiscRcBar4CfgLo = 0x40D4u;
inline constexpr uint32_t kPcieMiscRcBar4CfgHi = 0x40D8u;
inline constexpr uint32_t kPcieMiscPcieStatus = 0x4068u;
inline constexpr uint32_t kPcieMiscHardPcieHardDebug = 0x4204u;
inline constexpr uint32_t kPcieExtCfgIndex = 0x9000u;
inline constexpr uint32_t kPcieExtCfgData = 0x8000u;
inline constexpr uint32_t kPcieRgr1SwInit1 = 0x9210u;

inline constexpr dma_addr_t phys_to_rp1_dma(phys_addr_t phys) noexcept {
    return phys | kRp1DmaWindowBase;
}

inline constexpr phys_addr_t rp1_dma_to_phys(dma_addr_t dma) noexcept {
    return dma & ~kRp1DmaWindowBase;
}

inline void dsb_sy() noexcept {
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void dsb_st() noexcept {
    __asm__ volatile("dsb st" ::: "memory");
}

inline void dsb_ld() noexcept {
    __asm__ volatile("dsb ld" ::: "memory");
}

inline void dmb_ish() noexcept {
    __asm__ volatile("dmb ish" ::: "memory");
}

inline void isb() noexcept {
    __asm__ volatile("isb" ::: "memory");
}

/* Overflow-safe integer arithmetic for userspace trust-boundary checks (AGENTS.md §3). */
inline constexpr bool checked_add_u64(uint64_t a, uint64_t b, uint64_t &out) noexcept {
    if (a > (~0ULL - b)) return false;
    out = a + b;
    return true;
}

inline constexpr bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t &out) noexcept {
    if (a != 0ULL && b > (~0ULL / a)) return false;
    out = a * b;
    return true;
}

/* Bounded deadline polling helper (AGENTS.md §3: bound every hardware wait). */
template <typename Pred>
inline bool wait_us_until(uint64_t timeout_us, uint32_t step_us, Pred &&pred) noexcept {
    const uint64_t start = now_usec();
    while (true) {
        if (pred()) return true;
        if ((now_usec() - start) >= timeout_us) return false;
        if (step_us > 0u) {
            kpi_IODelay(step_us);
        } else {
            __asm__ volatile("yield" ::: "memory");
        }
    }
}

/* Freestanding RAII IOLock guard so early error returns never leak locks. */
class ScopedIoLock {
  public:
    explicit ScopedIoLock(IOLock *lock) noexcept : lock_(lock) {
        if (lock_) kpi_IOLockLock(lock_);
    }
    ~ScopedIoLock() noexcept {
        if (lock_) kpi_IOLockUnlock(lock_);
    }
    ScopedIoLock(const ScopedIoLock &) = delete;
    ScopedIoLock &operator=(const ScopedIoLock &) = delete;

  private:
    IOLock *lock_;
};

/* Physically contiguous, cache-inhibited DMA buffer backed by XNU ml_io_map().
 * Eliminates ARM64 64-byte cache-line false sharing on shared CPU/device rings
 * (xHCI TRB rings, GEM TX/RX descriptor rings, NVMe SQ/CQ rings).
 */
struct UncachedDmaRegion {
    IOBufferMemoryDescriptor *desc = nullptr;
    phys_addr_t phys = 0ULL;
    uintptr_t uncached_va = 0u;
    size_t size_bytes = 0u;

    bool alloc(size_t bytes, size_t alignment = 4096u) noexcept {
        release();
        if (bytes == 0u || bytes > (16u * 1024u * 1024u)) return false;
        const size_t aligned_sz = (bytes + 4095u) & ~static_cast<size_t>(4095u);
        auto *buf = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */, aligned_sz, alignment);
        if (!buf) return false;

        auto *md = reinterpret_cast<IOMemoryDescriptor *>(buf);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        uint64_t seg_len = 0ULL;
        const phys_addr_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0ULL, &seg_len, 0u);
        if (pa == 0ULL || seg_len < aligned_sz) {
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        /* Clean any stale cacheable lines before switching to Device/uncached view */
        if (void *cached_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf)) {
            mem_zero(cached_va, aligned_sz);
            cpu_cache_clean_inv(cached_va, aligned_sz);
        }
        const uintptr_t mapped = kpi_ml_io_map(pa, aligned_sz);
        if (mapped == 0u) {
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(buf));
            return false;
        }
        desc = buf;
        phys = pa;
        uncached_va = mapped;
        size_bytes = aligned_sz;
        dsb_sy();
        return true;
    }

    void release() noexcept {
        if (desc) {
            auto *md = reinterpret_cast<IOMemoryDescriptor *>(desc);
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(desc));
            desc = nullptr;
        }
        phys = 0ULL;
        uncached_va = 0u;
        size_bytes = 0u;
    }

    bool valid() const noexcept { return desc != nullptr && phys != 0ULL && uncached_va != 0u; }

    template <typename T> T *as() const noexcept { return reinterpret_cast<T *>(uncached_va); }
};

} // namespace ravyn::platform
