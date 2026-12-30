// SPDX-License-Identifier: MIT
#pragma once
/* IEEE 802.3 clause 22 PHY power-down state machine for light sleep.
 * Pure logic so host tests run the exact code the kext uses. */

#include <stdint.h>

namespace malum::eth_sleep {

inline constexpr uint32_t kRegBmcr = 0u;
inline constexpr uint32_t kRegAnar = 4u;
inline constexpr uint32_t kRegGbcr = 9u;
inline constexpr uint16_t kBmcrPowerDown = 0x0800u;      /* BMCR bit 11: power down */
inline constexpr uint16_t kBmcrAutoNeg = 0x1000u;        /* bit 12: auto-negotiation on */
inline constexpr uint16_t kBmcrRestart = 0x0200u;        /* bit 9: start it again, clears itself */
inline constexpr uint16_t kBmcrReset = 0x8000u;          /* bit 15, clears itself */

enum class Outcome : uint8_t {
    Skipped = 0u,
    PoweredDown = 1u,
    Woke = 2u,
    Failed = 3u,
};

class PhySession {
  public:
    bool powered_down() const noexcept { return powered_down_; }

    template <class Ops> Outcome will_sleep(Ops &ops) noexcept {
        if (powered_down_) return Outcome::Skipped;
        if (!ops.online() || ops.raw_active() || ops.wake_for_network()) return Outcome::Skipped;
        const int bmcr = ops.phy_read(kRegBmcr);
        if (bmcr < 0 || bmcr == 0xFFFF) return Outcome::Failed;
        if (bmcr & kBmcrPowerDown) return Outcome::Skipped; /* somebody else's */
        const int anar = ops.phy_read(kRegAnar);
        const int gbcr = ops.phy_read(kRegGbcr);
        if (anar < 0 || anar == 0xFFFF || gbcr < 0 || gbcr == 0xFFFF) return Outcome::Failed;
        saved_bmcr_ = static_cast<uint16_t>(bmcr & ~(kBmcrReset | kBmcrRestart));
        if (!ops.phy_write(kRegBmcr, saved_bmcr_ | kBmcrPowerDown)) return Outcome::Failed;
        saved_anar_ = static_cast<uint16_t>(anar);
        saved_gbcr_ = static_cast<uint16_t>(gbcr);
        powered_down_ = true;
        return Outcome::PoweredDown;
    }

    template <class Ops> Outcome did_wake(Ops &ops) noexcept {
        if (!powered_down_) return Outcome::Skipped;
        powered_down_ = false;
        if (!ops.online() || ops.raw_active()) return Outcome::Skipped;
        const bool ok4 = ops.phy_write(kRegAnar, saved_anar_);
        const bool ok9 = ops.phy_write(kRegGbcr, saved_gbcr_);
        /* A speed set by hand (auto-negotiation off) comes back as it was. */
        const bool ok0 = ops.phy_write(
            kRegBmcr, saved_bmcr_ & kBmcrAutoNeg ? saved_bmcr_ | kBmcrRestart : saved_bmcr_);
        return (ok4 && ok9 && ok0) ? Outcome::Woke : Outcome::Failed;
    }

  private:
    bool powered_down_ = false;
    uint16_t saved_bmcr_ = 0u;
    uint16_t saved_anar_ = 0u;
    uint16_t saved_gbcr_ = 0u;
};

} // namespace malum::eth_sleep
