// SPDX-License-Identifier: MIT
/* Kext side of light sleep on the Raspberry Pi 5 (implements sleep_pi5.hpp).
 * Ported from Pectin 2eafac81b (github.com/Cosmo/pectin, MIT, Copyright (c) 2026 pectin contributors)
 * for IOPMrootDomain priority sleep/wake interest handling.
 *
 * Off unless malum_sleep=1 is set in boot-args or cmdline.txt (with malum_sleep=0 turning it off).
 * When off, nothing is registered and no EL2 sleep hypercall is issued. */

#include "sleep_pi5.hpp"

#include "boot_device.hpp"
#include "sleep_policy.hpp"
#include "vma2_kpi.hpp"
#include "wake_on_lan_pi5.hpp"

namespace malum::sleep {

namespace {

sleep_policy::HookTable<Hook> g_hooks{};
Kind g_kind = Kind::None;
bool g_enable_called = false;
bool g_enabled = false;

struct WakeInfo {
    uint64_t reason = 0u;
    uint64_t intid = 0u;
    uint64_t count = 0u;
};

#if defined(__aarch64__)
uint64_t hvc3(uint64_t id, uint64_t a1, uint64_t a2) noexcept {
    register uint64_t x0 __asm__("x0") = id;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return x0;
}

WakeInfo hvc_wake_info() noexcept {
    register uint64_t x0 __asm__("x0") = sleep_policy::kHvcWakeInfo;
    register uint64_t x1 __asm__("x1") = 0u;
    register uint64_t x2 __asm__("x2") = 0u;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2) :: "memory");
    return {x0, x1, x2};
}
#else
uint64_t hvc3(uint64_t, uint64_t, uint64_t) noexcept {
    return static_cast<uint64_t>(-1LL);
}

WakeInfo hvc_wake_info() noexcept {
    return {};
}
#endif

IOReturn power_notice(void *, void *, uint32_t message_type, IOService *, void *, unsigned long) noexcept {
    using sleep_policy::Notice;
    switch (sleep_policy::classify_message(message_type)) {
    case Notice::WillSleep:
        g_hooks.run_will_sleep(g_kind);
        klog("[malum:sleep] asleep\n");
        break;
    case Notice::WillNotSleep:
        g_hooks.run_did_wake(g_kind, Reason::Never);
        klog("[malum:sleep] awake: never\n");
        break;
    case Notice::WillPowerOn: {
        const WakeInfo info = hvc_wake_info();
        const uint32_t raw_reason = sleep_policy::sanitize_reason(info.reason);
        const Reason reason = static_cast<Reason>(raw_reason);
        if (reason == Reason::Interrupt) {
            klog("[malum:sleep] awake: %s (irq %u, sleeps %llu)\n", sleep_policy::reason_name(raw_reason),
                 static_cast<unsigned>(info.intid), static_cast<unsigned long long>(info.count));
        } else {
            klog("[malum:sleep] awake: %s (sleeps %llu)\n", sleep_policy::reason_name(raw_reason),
                 static_cast<unsigned long long>(info.count));
        }
        g_hooks.run_did_wake(g_kind, reason);
        break;
    }
    case Notice::Ignore:
        break;
    }
    return kIOReturnSuccess;
}

} // namespace

bool requested() noexcept {
    return sleep_policy::is_requested(kpi_PE_boot_args(), bootdev::firmware_cmdline());
}

bool add_hook(const Hook &hook) noexcept {
    return g_hooks.add(hook);
}

void enable() noexcept {
    if (__atomic_exchange_n(&g_enable_called, true, __ATOMIC_ACQ_REL)) return;
    const bool want = requested();
    const auto outcome = sleep_policy::try_enable(
        want, g_hooks, Kind::Light,
        []() noexcept -> uint64_t {
            const uint64_t kind = hvc3(sleep_policy::kHvcSleepKind, 0u, 0u);
            if (kind == 1u) g_kind = Kind::Light;
            return kind;
        },
        []() noexcept -> bool {
            return kpi_registerPrioritySleepWakeInterest(power_notice, nullptr, nullptr) != nullptr;
        },
        []() noexcept -> bool { return hvc3(sleep_policy::kHvcSleepEnable, 0u, 0u) == 0u; });
    if (!want) return;
    if (outcome.enabled) {
        __atomic_store_n(&g_enabled, true, __ATOMIC_RELEASE);
        wol::on_sleep_enabled();
        klog("[malum:sleep] on (light, %u hooks)\n", g_hooks.count());
    } else {
        g_kind = Kind::None;
        klog("[malum:sleep] off (%s: %s)\n", outcome.refused_by, outcome.why);
    }
}

bool add_wake_spi(uint32_t intid) noexcept {
    if (!requested() || !sleep_policy::valid_wake_spi(intid)) return false;
    return hvc3(sleep_policy::kHvcWakeSpi, intid, 1u) == 0u;
}

void set_wake_time(uint64_t counter) noexcept {
    if (!requested()) return;
    (void)hvc3(sleep_policy::kHvcWakeAt, counter, 0u);
}

} // namespace malum::sleep
