// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B driver bring-up. drivers/experimental/rk3588/rk3588_entry.cpp calls this. */

#include "rk3588_board.hpp"
#include "rk3588_i2c.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588 {

namespace {

/* Onboard HYM8563 RTC wired to i2c6 @ 0x51 (rk3588-rock-5b.dts, MIT). */
constexpr uint8_t kHym8563Addr = 0x51u;
constexpr uint8_t kHym8563RegSeconds = 0x02u;

constinit rk3588_i2c::Bus g_i2c6{};

} // namespace

void start_drivers() noexcept {
    const auto st = g_i2c6.init(rk3588_i2c::kI2c6Phys);
    if (st != rk3588_i2c::Status::kOk) {
        kpi_IOLog("[MALUM-RK3588] i2c6 @ 0x%llx init failed: %s\n",
                  static_cast<unsigned long long>(rk3588_i2c::kI2c6Phys), rk3588_i2c::status_name(st));
        return;
    }

    kpi_IOLog("[MALUM-RK3588] i2c6 @ 0x%llx online (ver=0x%x clkdiv=0x%08x)\n",
              static_cast<unsigned long long>(rk3588_i2c::kI2c6Phys), static_cast<unsigned>(g_i2c6.version()),
              static_cast<unsigned>(g_i2c6.clkdiv()));

    uint8_t regs[7]{};
    const auto rd = g_i2c6.read_reg(kHym8563Addr, kHym8563RegSeconds, regs, sizeof(regs));
    if (rd == rk3588_i2c::Status::kOk) {
        kpi_IOLog("[MALUM-RK3588] i2c6: device 0x%02x responded (regs 0x02..0x08: %02x %02x %02x %02x %02x "
                  "%02x %02x)\n",
                  static_cast<unsigned>(kHym8563Addr), regs[0], regs[1], regs[2], regs[3], regs[4], regs[5],
                  regs[6]);
    } else {
        kpi_IOLog("[MALUM-RK3588] i2c6: device 0x%02x read failed: %s\n", static_cast<unsigned>(kHym8563Addr),
                  rk3588_i2c::status_name(rd));
    }
}

void stop_drivers() noexcept {
    g_i2c6.quiesce();
}

} // namespace malum::rk3588
