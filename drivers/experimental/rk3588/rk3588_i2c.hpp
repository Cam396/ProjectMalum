// SPDX-License-Identifier: MIT
#pragma once
/* Kernel wrapper around the RK3588 polled I2C master controller.
 *
 * Bus base addresses follow Linux's rk3588-base.dtsi ("GPL-2.0+ or MIT",
 * used under MIT). Each Bus instance serializes transfers with its own IOLock. */

#include "rk3588_i2c_proto.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_i2c {

/* RK3588 I2C controller MMIO addresses (rk3588-base.dtsi, MIT). */
inline constexpr uint64_t kI2c6Phys = 0xFEC80000ULL;
inline constexpr size_t kMmioBytes = 0x1000u;

class Bus {
  public:
    using DelayFn = void (*)(uint32_t) noexcept;

    constexpr Bus() noexcept = default;

    /* Map and initialize an RK3588 I2C controller. Passing bus_hz = 0 preserves
     * firmware's I2C_CLKDIV when non-zero, falling back to 100 kHz otherwise. */
    Status init(uint64_t phys_base, uint32_t pclk_hz = kDefaultPclkHz, uint32_t bus_hz = 0u) noexcept;

    /* Disable controller and reject further transfers. */
    void quiesce() noexcept;

    bool ready() const noexcept;
    uint16_t version() const noexcept;
    uint32_t clkdiv() const noexcept;

    Status probe(uint8_t addr7) noexcept;
    Status write(uint8_t addr7, const uint8_t *data, uint32_t len) noexcept;
    Status write_reg(uint8_t addr7, uint8_t reg, const uint8_t *data, uint32_t len) noexcept;
    Status read_reg(uint8_t addr7, uint8_t reg, uint8_t *out, uint32_t len) noexcept;
    Status read(uint8_t addr7, uint8_t *out, uint32_t len) noexcept;

  private:
    MmioRegion mmio_{};
    Controller<MmioRegion, DelayFn> ctrl_{};
    IOLock *lock_ = nullptr;
};

} // namespace malum::rk3588_i2c
