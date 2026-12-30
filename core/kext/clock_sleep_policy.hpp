// SPDX-License-Identifier: MIT
/* Monotonic clock conversion for sleep accounting: converts the ARM generic timer counter to
 * microseconds and seconds without overflowing after years of uptime.
 * Following Pectin 4c22c4006 (github.com/Cosmo/pectin, MIT, Copyright (c) 2026 pectin contributors). */
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace malum::clock_policy {

inline constexpr uint64_t kUsecPerSec = 1000000ULL;
inline constexpr size_t kSysctlReqOldlenOffset = 24u;

/* Convert counter ticks to microseconds without (ticks * 1e6) overflow after years of uptime. */
constexpr uint64_t ticks_to_usecs(uint64_t ticks, uint64_t frequency) noexcept {
    if (frequency == 0u) return 0u;
    const uint64_t secs = ticks / frequency;
    const uint64_t rem = ticks % frequency;
    return secs * kUsecPerSec + (rem * kUsecPerSec) / frequency;
}

/* Convert counter ticks to whole seconds. */
constexpr uint64_t ticks_to_seconds(uint64_t ticks, uint64_t frequency) noexcept {
    if (frequency == 0u) return 0u;
    return ticks / frequency;
}

/* ApplePL031RTC writes 16 bytes {usecs, mach_absolute_time} when req->oldlen >= 9, else 8 bytes. */
constexpr size_t usecs_reply_bytes(size_t oldlen) noexcept {
    return oldlen > sizeof(uint64_t) ? 2u * sizeof(uint64_t) : sizeof(uint64_t);
}

/* Prefix of XNU's LP64 struct sysctl_req up to oldlen at byte offset 24. */
struct SysctlReqView {
    void *proc;
    int32_t lock;
    uint32_t pad;
    uint64_t oldptr;
    size_t oldlen;
};
static_assert(offsetof(SysctlReqView, oldlen) == kSysctlReqOldlenOffset);

} // namespace malum::clock_policy
