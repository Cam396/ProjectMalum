// SPDX-License-Identifier: MIT
/* Which NVMe power state the drive waits in during sleep, and the sleep/wake state machine.
 * Sources: NVM Express Base Specification (Identify Controller: NPSS at byte 263, 32-byte power
 * state descriptors at bytes 2048..3071, MP bytes 0..1, MPS byte 3 bit 0, NOPS byte 3 bit 1,
 * ENLAT bytes 4..7, EXLAT bytes 8..11; Set/Get Features FID 02h Power Management, CDW11/DW0
 * bits 4:0 = PS). Pure logic, host-tested. */
#pragma once

#include "sleep_policy.hpp"
#include <stdint.h>

namespace malum::nvme_sleep {

inline constexpr uint32_t kDescriptors = 2048u;
inline constexpr uint32_t kDescriptorBytes = 32u;
inline constexpr uint32_t kMaxStates = 32u;
inline constexpr uint32_t kIdentifyBytes = 4096u;
inline constexpr uint32_t kMaxLatencyUs = 100000u; /* 100 ms: entry + exit together */
inline constexpr uint32_t kFeatPowerManagement = 0x02u;
inline constexpr uint32_t kPsMask = 0x1Fu;

struct State {
    uint8_t index;       /* 0: no eligible non-operational state */
    uint32_t microwatts; /* max power in this state from Identify; 0 if not stated */
    uint32_t latency_us; /* ENLAT + EXLAT in microseconds */
};

enum class CmdStatus : uint8_t {
    Ok = 0u,
    Offline = 1u,
    Refused = 2u,
    Timeout = 3u,
};

struct CmdResult {
    CmdStatus status = CmdStatus::Offline;
    uint16_t nvme_status = 0u; /* CQE status field (bits 15:1) when Refused */
    uint32_t dw0 = 0u;         /* CQE DW0 when Ok */
};

enum class Outcome : uint8_t {
    SkippedDisabled = 0u,
    SkippedOffline = 1u,
    SkippedFlushFailed = 2u,
    SkippedNoState = 3u,
    SetOk = 4u,
    SetRefused = 5u,
    SetTimeout = 6u,
    SetOffline = 7u,
};

struct SleepOutcome {
    Outcome outcome = Outcome::SkippedDisabled;
    State chosen{};
    uint16_t nvme_status = 0u;
};

struct WakeOutcome {
    Outcome outcome = Outcome::SkippedDisabled;
    uint8_t from_ps = 0u;
    uint16_t set_nvme_status = 0u;
    CmdStatus readback_status = CmdStatus::Offline;
    uint16_t readback_nvme_status = 0u;
    uint8_t readback_ps = 0u;
};

constexpr uint32_t le32(const uint8_t *p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

/* Deepest non-operational state whose entry + exit latency fits within 100 ms and within the
 * driver's own command timeout. Higher power state indices never draw more power (NVMe spec).
 * Out-of-spec NPSS (>= 32) or null Identify data returns {0, 0, 0}. */
constexpr State choose(const uint8_t *id, uint64_t cmd_timeout_us = kMaxLatencyUs) noexcept {
    if (!id || cmd_timeout_us == 0u) return {0u, 0u, 0u};
    const uint32_t npss = id[263u];
    if (npss >= kMaxStates) return {0u, 0u, 0u};
    const uint64_t limit = cmd_timeout_us < kMaxLatencyUs ? cmd_timeout_us : kMaxLatencyUs;
    for (uint32_t i = npss; i > 0u; --i) {
        const uint8_t *d = id + kDescriptors + i * kDescriptorBytes;
        if ((d[3] & 2u) == 0u) continue; /* NOPS=0: still processes I/O */
        const uint64_t latency = static_cast<uint64_t>(le32(d + 4)) + le32(d + 8);
        if (latency > limit) continue;
        const uint32_t power = static_cast<uint32_t>(d[0]) | (static_cast<uint32_t>(d[1]) << 8);
        const uint32_t microwatts = power * ((d[3] & 1u) != 0u ? 100u : 10000u);
        return {static_cast<uint8_t>(i), microwatts, static_cast<uint32_t>(latency)};
    }
    return {0u, 0u, 0u};
}

constexpr void scan_nvme_sleep_arg(const char *args, bool &enabled) noexcept {
    if (!args) return;
    while (*args) {
        while (sleep_policy::is_space(*args))
            ++args;
        if (!*args) break;
        const char *start = args;
        while (*args && !sleep_policy::is_space(*args))
            ++args;
        const auto matches = [&](const char *word) noexcept {
            const char *p = start;
            while (*word && p != args && *p == *word) {
                ++p;
                ++word;
            }
            return !*word && p == args;
        };
        if (matches("malum_nvme_sleep=0")) {
            enabled = false;
        } else if (matches("malum_nvme_sleep=1")) {
            enabled = true;
        }
    }
}

/* Active only when malum_sleep=1 is requested and malum_nvme_sleep=0 is not set.
 * Boot arguments are scanned after cmdline.txt so boot-args overrides cmdline.txt. */
constexpr bool is_enabled(const char *boot_args, const char *cmdline) noexcept {
    if (!sleep_policy::is_requested(boot_args, cmdline)) return false;
    bool enabled = true;
    scan_nvme_sleep_arg(cmdline, enabled);
    scan_nvme_sleep_arg(boot_args, enabled);
    return enabled;
}

class Session {
  public:
    uint8_t sleeping_ps() const noexcept { return sleeping_ps_; }

    template <class Ops> SleepOutcome will_sleep(Ops &ops) noexcept {
        sleeping_ps_ = 0u;
        if (!ops.is_online()) return {Outcome::SkippedOffline, {}, 0u};
        if (!ops.flush_cache()) return {Outcome::SkippedFlushFailed, {}, 0u};
        if (!ops.enabled()) return {Outcome::SkippedDisabled, {}, 0u};
        const uint8_t *id = ops.identify_controller();
        if (!id) return {Outcome::SetOffline, {}, 0u};
        const State chosen = choose(id, ops.cmd_timeout_us());
        if (chosen.index == 0u) return {Outcome::SkippedNoState, {}, 0u};
        const CmdResult res = ops.set_power_state(chosen.index);
        switch (res.status) {
        case CmdStatus::Ok:
            sleeping_ps_ = chosen.index;
            return {Outcome::SetOk, chosen, 0u};
        case CmdStatus::Refused:
            return {Outcome::SetRefused, chosen, res.nvme_status};
        case CmdStatus::Timeout:
            return {Outcome::SetTimeout, chosen, res.nvme_status};
        case CmdStatus::Offline:
            return {Outcome::SetOffline, chosen, 0u};
        }
        return {Outcome::SetOffline, chosen, 0u};
    }

    template <class Ops> WakeOutcome did_wake(Ops &ops) noexcept {
        const uint8_t prev = sleeping_ps_;
        sleeping_ps_ = 0u;
        if (prev == 0u || !ops.enabled())
            return {Outcome::SkippedDisabled, prev, 0u, CmdStatus::Offline, 0u, 0u};
        if (!ops.is_online()) return {Outcome::SetOffline, prev, 0u, CmdStatus::Offline, 0u, 0u};
        const CmdResult set_res = ops.set_power_state(0u);
        switch (set_res.status) {
        case CmdStatus::Ok: {
            const CmdResult get_res = ops.get_power_state();
            const uint8_t actual = static_cast<uint8_t>(get_res.dw0 & kPsMask);
            return {Outcome::SetOk, prev, 0u, get_res.status, get_res.nvme_status, actual};
        }
        case CmdStatus::Refused: {
            const CmdResult get_res = ops.get_power_state();
            const uint8_t actual = static_cast<uint8_t>(get_res.dw0 & kPsMask);
            return {Outcome::SetRefused, prev,  set_res.nvme_status, get_res.status,
                    get_res.nvme_status, actual};
        }
        case CmdStatus::Timeout:
            return {Outcome::SetTimeout, prev, set_res.nvme_status, CmdStatus::Offline, 0u, 0u};
        case CmdStatus::Offline:
            return {Outcome::SetOffline, prev, 0u, CmdStatus::Offline, 0u, 0u};
        }
        return {Outcome::SetOffline, prev, 0u, CmdStatus::Offline, 0u, 0u};
    }

  private:
    uint8_t sleeping_ps_ = 0u;
};

} // namespace malum::nvme_sleep
