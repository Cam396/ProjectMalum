// SPDX-License-Identifier: MIT
/* Sleep-aware kern.monotonicclock_usecs and kern.monotonicclock hooks for Raspberry Pi 5.
 * Following Pectin 4c22c4006 (github.com/Cosmo/pectin, MIT, Copyright (c) 2026 pectin contributors).
 *
 * Without malum_sleep=1, both hooks tail-branch straight into ApplePL031RTC's original handlers
 * (after their bti c prologue) with the exact arguments they were called with. When malum_sleep=1
 * is active, they answer from CNTVCT_EL0 / CNTFRQ_EL0, which keeps ticking through light sleep so
 * XNU's clock_wakeup_calendar_legacy advances the wall clock and mach_continuous_time on wake. */

#include "clock_sleep_policy.hpp"
#include "sleep_pi5.hpp"
#include "vma2_kpi.hpp"

#if defined(__clang__)
#define MALUM_MUSTTAIL [[clang::musttail]]
#else
#define MALUM_MUSTTAIL
#endif

namespace {

#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)
uint64_t read_cntvct() noexcept {
    uint64_t ticks = 0u;
    __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

uint64_t read_cntfrq() noexcept {
    uint64_t freq = 0u;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
}
#else
extern "C" uint64_t malum_test_read_cntvct(void) noexcept;
extern "C" uint64_t malum_test_read_cntfrq(void) noexcept;

uint64_t read_cntvct() noexcept {
    return malum_test_read_cntvct();
}

uint64_t read_cntfrq() noexcept {
    return malum_test_read_cntfrq();
}
#endif

} // namespace

extern "C" int malum_monotonicclock_usecs_hook(void *oid, void *arg1, int arg2, void *req) {
    if (!malum::sleep::requested()) {
        MALUM_MUSTTAIL return kpi_pl031_monotonicclock_usecs_body(oid, arg1, arg2, req);
    }
    const uint64_t abs_time = kpi_mach_absolute_time();
    const uint64_t ticks = read_cntvct();
    const uint64_t usecs = malum::clock_policy::ticks_to_usecs(ticks, read_cntfrq());
    uint64_t sample[2] = {usecs, abs_time};
    const size_t oldlen =
        req ? reinterpret_cast<const malum::clock_policy::SysctlReqView *>(req)->oldlen : 0u;
    const size_t out_bytes = malum::clock_policy::usecs_reply_bytes(oldlen);
    return kpi_sysctl_handle_opaque(oid, sample, static_cast<int>(out_bytes), req);
}

extern "C" int malum_monotonicclock_hook(void *oid, void *arg1, int arg2, void *req) {
    if (!malum::sleep::requested()) {
        MALUM_MUSTTAIL return kpi_pl031_monotonicclock_body(oid, arg1, arg2, req);
    }
    uint64_t secs = malum::clock_policy::ticks_to_seconds(read_cntvct(), read_cntfrq());
    return kpi_sysctl_handle_opaque(oid, &secs, static_cast<int>(sizeof(secs)), req);
}
