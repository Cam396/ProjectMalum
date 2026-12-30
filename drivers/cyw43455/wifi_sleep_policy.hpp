// SPDX-License-Identifier: MIT
#pragma once
/* CYW43455 Wi-Fi power-save state machine for light sleep (WLC_SET_PM when connected,
 * mpc=1 when idle). Pure logic so host tests run the exact code the kext uses. */

#include <stdint.h>

namespace malum::wifi_sleep {

inline constexpr uint64_t kSleepWaitTimeoutUs = 500000u; /* half a second max sleep/wake delay */
inline constexpr uint32_t kPmMax = 1u;

enum class Mode : uint8_t {
    None = 0u,
    PowerSave = 1u,
    Mpc = 2u,
};

enum class Outcome : uint8_t {
    Skipped = 0u,
    EnteredPowerSave = 1u,
    EnteredMpc = 2u,
    RestoredPowerSave = 3u,
    RestoredMpc = 4u,
    Failed = 5u,
};

struct Result {
    Outcome outcome = Outcome::Skipped;
    uint32_t previous = 0u;
};

class Session {
  public:
    Mode active() const noexcept { return active_; }
    uint32_t saved_value() const noexcept { return saved_value_; }

    void reset() noexcept {
        active_ = Mode::None;
        saved_value_ = 0u;
    }

    template <class Ops> Result will_sleep(Ops &ops) noexcept {
        if (active_ != Mode::None || !ops.ready()) return {Outcome::Skipped, 0u};
        if (ops.connected()) {
            uint32_t prev = 0u;
            if (!ops.get_power_save(prev)) return {Outcome::Failed, 0u};
            if (prev == kPmMax) return {Outcome::Skipped, prev};
            if (!ops.set_power_save(kPmMax)) return {Outcome::Failed, prev};
            active_ = Mode::PowerSave;
            saved_value_ = prev;
            return {Outcome::EnteredPowerSave, prev};
        }
        uint32_t prev = 0u;
        if (!ops.get_mpc(prev)) return {Outcome::Failed, 0u};
        if (prev == 1u) return {Outcome::Skipped, prev};
        if (!ops.set_mpc(1u)) return {Outcome::Failed, prev};
        active_ = Mode::Mpc;
        saved_value_ = prev;
        return {Outcome::EnteredMpc, prev};
    }

    template <class Ops> Result did_wake(Ops &ops) noexcept {
        const Mode mode = active_;
        const uint32_t prev = saved_value_;
        reset();
        if (mode == Mode::None || !ops.ready()) return {Outcome::Skipped, prev};
        if (mode == Mode::PowerSave) {
            return {ops.set_power_save(prev) ? Outcome::RestoredPowerSave : Outcome::Failed, prev};
        }
        return {ops.set_mpc(prev) ? Outcome::RestoredMpc : Outcome::Failed, prev};
    }

  private:
    Mode active_ = Mode::None;
    uint32_t saved_value_ = 0u;
};

} // namespace malum::wifi_sleep
