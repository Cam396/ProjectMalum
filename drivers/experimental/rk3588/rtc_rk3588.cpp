// SPDX-License-Identifier: MIT
/* From MordorMinion/ProjectMalum (d07dd2f). See docs/clean-room/rk3588-i2c.md. */
#include "rtc_rk3588.hpp"
#include "i2c_rk3588.hpp"
#include "rtc_hym8563.hpp"
#include "vma2_kpi.hpp"

namespace malum::rtc {
namespace {

// RK3588 TRM Part 1 V1.0 pp.17-19. All three are ALIVE (PD_BUS), p.1097.
constexpr uint64_t kBusIoc = 0xfd5f8000u, kCru = 0xfd7c0000u, kI2c6 = 0xfec80000u;
constexpr uint32_t kGpio4B = 0x88, kM3 = 0x00ff0099;       // pp.1003-04: B0 SDA, B1 SCL
constexpr uint32_t kSelect38 = 0x398, kSource = 1u << 11;  // pp.72-73: zero selects 200 MHz
constexpr uint32_t kGate10 = 0x828, kGate11 = 0x82c;       // pp.119-20
constexpr uint32_t kReset10 = 0xa28, kReset11 = 0xa2c;     // pp.172-73
constexpr uint32_t kBus = 1u << 13, kController = 1u << 5; // pp.119-20,172-73

using Bus = i2c::Master<MmioRegion, kpi_IODelay>;
Bus g_bus{};
Hym8563<Bus> g_chip{g_bus};

bool connect() noexcept {
    MmioRegion ioc, cru;
    if (!ioc.map(kBusIoc, 0x1000u) || !cru.map(kCru, 0x1000u) || !g_bus.regs.map(kI2c6, 0x1000u))
        return false;
    ioc.wr32(kGpio4B, kM3);
    if ((ioc.rd32(kGpio4B) & 0xff) != (kM3 & 0xff)) return false;
    const auto clear = [&cru](uint32_t reg, uint32_t bit) {
        cru.wr32(reg, bit << 16);
        return !(cru.rd32(reg) & bit);
    };
    if (!clear(kSelect38, kSource) || !clear(kGate10, kBus) || !clear(kGate11, kController) ||
        !clear(kReset10, kBus) || !clear(kReset11, kController))
        return false;
    g_bus.init();
    return true;
}

} // namespace

ChipTime read_chip() noexcept {
    if (!connect()) {
        klog("[MALUM-RTC] cannot configure I2C6\n");
        return {};
    }
    uint32_t epoch = 0;
    using Is = Hym8563<Bus>::Is;
    auto state = g_chip.read(epoch);
    uint64_t at_us = 0;
    if (state == Is::Right) {
        state = g_chip.wait_second(now_usec, kpi_IOSleep);
        at_us = now_usec();
        if (state == Is::Right) state = g_chip.read(epoch);
    }
    switch (state) {
    case Is::Silent:
        klog("[MALUM-RTC] HYM8563 transfer failed (NAK or timeout)\n");
        return {};
    case Is::Stopped:
        klog("[MALUM-RTC] HYM8563 stopped or lost voltage\n");
        break;
    case Is::Invalid:
        klog("[MALUM-RTC] invalid HYM8563 calendar fields\n");
        break;
    case Is::Right:
        return {ChipState::Valid, epoch, at_us};
    }
    return {ChipState::Unset, 0u, 0u};
}

bool store_chip(uint32_t epoch) noexcept {
    if (!g_chip.write(epoch)) {
        klog("[MALUM-RTC] the clock chip did not take %u\n", epoch);
        return false;
    }
    if (g_chip.wait_second(now_usec, kpi_IOSleep) == Hym8563<Bus>::Is::Right) return true;
    klog("[MALUM-RTC] could not confirm a tick after setting %u\n", epoch);
    return false;
}

} // namespace malum::rtc
