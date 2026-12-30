// SPDX-License-Identifier: MIT
#pragma once
/* Pure sleep policy, argument parsing, hook table, and enable decision logic.
 * Kept free of kernel KPI calls so host tests run the exact code the kext uses. */

#include <stdint.h>

namespace malum::sleep_policy {

/* EL2 sleep hypercall IDs (hvc #0, x0 = id). */
inline constexpr uint64_t kHvcSleepEnable = 0x77770030ULL;
inline constexpr uint64_t kHvcWakeSpi = 0x77770031ULL;
inline constexpr uint64_t kHvcWakeAt = 0x77770032ULL;
inline constexpr uint64_t kHvcWakeInfo = 0x77770033ULL;
inline constexpr uint64_t kHvcSleepKind = 0x77770034ULL;
inline constexpr uint64_t kHvcWakeNet = 0x77770035ULL;

constexpr uint64_t pack_wake_net_cfg(uint32_t ring_len, uint32_t rbof) noexcept {
    return static_cast<uint64_t>(ring_len & 0xffffu) | (static_cast<uint64_t>(rbof & 3u) << 16);
}

constexpr uint64_t pack_wake_net_mac(const uint8_t mac[6]) noexcept {
    return static_cast<uint64_t>(mac[0]) | (static_cast<uint64_t>(mac[1]) << 8) |
           (static_cast<uint64_t>(mac[2]) << 16) | (static_cast<uint64_t>(mac[3]) << 24) |
           (static_cast<uint64_t>(mac[4]) << 32) | (static_cast<uint64_t>(mac[5]) << 40);
}

/* GIC shared peripheral interrupt range accepted by WAKE_SPI. */
inline constexpr uint32_t kMinWakeSpi = 32u;
inline constexpr uint32_t kMaxWakeSpi = 511u;

/* IOPMrootDomain priority sleep/wake interest message types (IOKit/IOMessage.h). */
inline constexpr uint32_t kMsgWillSleep = 0xe0000280u;
inline constexpr uint32_t kMsgWillNotSleep = 0xe0000290u;
inline constexpr uint32_t kMsgWillPowerOn = 0xe0000320u;

inline constexpr uint32_t kMaxHooks = 16u;

enum class Notice : uint8_t { Ignore = 0u, WillSleep = 1u, WillNotSleep = 2u, WillPowerOn = 3u };

constexpr bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Scan whitespace-separated words in `args`, updating `enabled` on exact `malum_sleep=1` or `malum_sleep=0`. */
constexpr void scan_sleep_arg(const char *args, bool &enabled) noexcept {
    if (!args) return;
    while (*args) {
        while (is_space(*args))
            ++args;
        if (!*args) break;
        const char *start = args;
        while (*args && !is_space(*args))
            ++args;
        const auto matches = [&](const char *word) noexcept {
            const char *p = start;
            while (*word && p != args && *p == *word) {
                ++p;
                ++word;
            }
            return !*word && p == args;
        };
        if (matches("malum_sleep=1")) {
            enabled = true;
        } else if (matches("malum_sleep=0")) {
            enabled = false;
        }
    }
}

/* True if malum_sleep=1 is requested in cmdline.txt or boot arguments.
 * Boot arguments are scanned after cmdline.txt so an explicit malum_sleep=0 overrides it. */
constexpr bool is_requested(const char *boot_args, const char *cmdline) noexcept {
    bool enabled = false;
    scan_sleep_arg(cmdline, enabled);
    scan_sleep_arg(boot_args, enabled);
    return enabled;
}

constexpr bool valid_wake_spi(uint32_t intid) noexcept {
    return intid >= kMinWakeSpi && intid <= kMaxWakeSpi;
}

constexpr Notice classify_message(uint32_t message_type) noexcept {
    switch (message_type) {
    case kMsgWillSleep:
        return Notice::WillSleep;
    case kMsgWillNotSleep:
        return Notice::WillNotSleep;
    case kMsgWillPowerOn:
        return Notice::WillPowerOn;
    default:
        return Notice::Ignore;
    }
}

constexpr uint32_t sanitize_reason(uint64_t raw) noexcept {
    return raw <= 4u ? static_cast<uint32_t>(raw) : 0u;
}

constexpr const char *reason_name(uint32_t reason) noexcept {
    switch (reason) {
    case 1u:
        return "button";
    case 2u:
        return "interrupt";
    case 3u:
        return "time";
    case 4u:
        return "network";
    default:
        return "never";
    }
}

template <class Hook, uint32_t Capacity = kMaxHooks> class HookTable {
  public:
    bool add(const Hook &hook) noexcept {
        if (locked_ || count_ >= Capacity || !hook.name || !hook.name[0]) return false;
        hooks_[count_++] = hook;
        return true;
    }

    void lock() noexcept { locked_ = true; }
    bool locked() const noexcept { return locked_; }
    uint32_t count() const noexcept { return count_; }
    const Hook &at(uint32_t index) const noexcept { return hooks_[index]; }

    template <class Kind> const char *first_unready(Kind kind) const noexcept {
        for (uint32_t i = 0u; i < count_; ++i) {
            if (hooks_[i].ready && !hooks_[i].ready(kind)) return hooks_[i].name;
        }
        return nullptr;
    }

    template <class Kind> void run_will_sleep(Kind kind) const noexcept {
        for (uint32_t i = 0u; i < count_; ++i) {
            if (hooks_[i].will_sleep) hooks_[i].will_sleep(kind);
        }
    }

    template <class Kind, class Reason> void run_did_wake(Kind kind, Reason reason) const noexcept {
        for (uint32_t i = count_; i > 0u; --i) {
            if (hooks_[i - 1u].did_wake) hooks_[i - 1u].did_wake(kind, reason);
        }
    }

  private:
    Hook hooks_[Capacity]{};
    uint32_t count_ = 0u;
    bool locked_ = false;
};

struct EnableOutcome {
    bool enabled = false;
    const char *refused_by = nullptr;
    const char *why = nullptr;
};

/* Run the enable sequence in strict order:
 *   1. Lock the hook table so later add_hook() calls return false.
 *   2. If not requested, stop immediately without touching EL2, hooks, or XNU.
 *   3. Require EL2 SLEEP_KIND == 1 (Light).
 *   4. Require every registered hook's ready(Light) to return true.
 *   5. Register XNU priority sleep/wake interest.
 *   6. Only then call EL2 SLEEP_ENABLE. */
template <class Hook, class Kind, uint32_t Capacity, class QueryKind, class RegisterInterest, class EnableEl2>
EnableOutcome try_enable(bool requested, HookTable<Hook, Capacity> &table, Kind light_kind,
                         QueryKind &&query_kind, RegisterInterest &&register_interest,
                         EnableEl2 &&enable_el2) noexcept {
    table.lock();
    if (!requested) return {};
    if (query_kind() != 1u) return {false, "el2", "unsupported sleep kind"};
    if (const char *bad = table.first_unready(light_kind)) return {false, bad, "not ready"};
    if (!register_interest()) return {false, "xnu", "registerPrioritySleepWakeInterest failed"};
    if (!enable_el2()) return {false, "el2", "SLEEP_ENABLE refused"};
    return {true, nullptr, nullptr};
}

} // namespace malum::sleep_policy
