// SPDX-License-Identifier: MIT
#pragma once
/* Shared Rockchip RK3588 freestanding C++20 platform primitives for malum-kext.
 *
 * Register base addresses follow the Rockchip RK3588 Technical Reference Manual
 * (Part 1, Chapter 1: System Overview / Address Mapping).
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

namespace malum::platform {

using phys_addr_t = uint64_t;
using dma_addr_t = uint64_t;

/* RK3588 architectural timer rate (24 MHz crystal oscillator). */
inline constexpr uint64_t kTimebaseHz = 24000000ULL;

/* RK3588 SoC MMIO base addresses (RK3588 TRM Part 1, Chapter 1). */
inline constexpr phys_addr_t kArmIoBase = 0xFE000000ULL;
inline constexpr uint64_t kArmIoSize = 0x01000000ULL;

inline constexpr phys_addr_t kGicdBase = 0xFE600000ULL;
inline constexpr uint64_t kGicdSize = 0x00010000ULL;
inline constexpr phys_addr_t kGicItsBase = 0xFE620000ULL;
inline constexpr uint64_t kGicItsSize = 0x00020000ULL;
inline constexpr phys_addr_t kGicrBase = 0xFE680000ULL;
inline constexpr uint64_t kGicrSize = 0x00100000ULL; /* 8 x 128 KiB redistributors */

inline constexpr phys_addr_t kUart2Base = 0xFEB50000ULL; /* DW-APB-UART2 console */
inline constexpr uint64_t kUart2Size = 0x00001000ULL;

inline constexpr phys_addr_t kCruBase = 0xFD7C0000ULL;
inline constexpr phys_addr_t kPmu2IocBase = 0xFD5F4000ULL;
inline constexpr phys_addr_t kBusIocBase = 0xFD5F8000ULL;
inline constexpr phys_addr_t kSysGrfBase = 0xFD58C000ULL;

/* RK3588 DRAM bank boundaries (TRM Part 1, Chapter 1). */
inline constexpr phys_addr_t kLowDramBase = 0x00000000ULL;
inline constexpr phys_addr_t kLowDramCeiling = 0xEC000000ULL;
inline constexpr phys_addr_t kHighDramBase = 0x100000000ULL;
inline constexpr phys_addr_t kHighDramCeiling = 0x3FC000000ULL;

inline constexpr dma_addr_t phys_to_dma(phys_addr_t phys) noexcept {
    return phys;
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
inline void dsb_oshst() noexcept {
    __asm__ volatile("dsb oshst" ::: "memory");
}
inline void dmb_ld() noexcept {
    __asm__ volatile("dmb ld" ::: "memory");
}
inline void dmb_ish() noexcept {
    __asm__ volatile("dmb ish" ::: "memory");
}
inline void isb() noexcept {
    __asm__ volatile("isb" ::: "memory");
}

/* Overflow-safe integer arithmetic for trust-boundary checks. */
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

/* Bounded deadline polling helper (every hardware wait must be bounded). */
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

/* Physically contiguous, uncached DMA buffer backed by XNU ml_io_map(). */
struct UncachedDmaRegion {
    IOBufferMemoryDescriptor *desc = nullptr;
    phys_addr_t phys = 0ULL;
    uintptr_t uncached_va = 0u;
    size_t size_bytes = 0u;

    bool alloc(size_t bytes, size_t alignment = 4096u) noexcept {
        return allocate(bytes, alignment, 16u * 1024u * 1024u);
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

  private:
    bool allocate(size_t bytes, size_t alignment, size_t limit) noexcept {
        release();
        if (bytes == 0u || bytes > limit) return false;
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
        if (void *own_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf)) {
            ram_zero(own_va, aligned_sz);
            cpu_cache_clean_inv(own_va, aligned_sz);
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
};

} // namespace malum::platform
