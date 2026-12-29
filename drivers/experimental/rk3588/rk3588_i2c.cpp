// SPDX-License-Identifier: MIT
/* Kernel IOLock-serialized wrapper around the RK3588 polled I2C controller. */

#include "rk3588_i2c.hpp"

namespace malum::rk3588_i2c {

namespace {

void delay_us(uint32_t us) noexcept {
    kpi_IODelay(us);
}

class LockGuard {
  public:
    explicit LockGuard(IOLock *lock) noexcept : lock_(lock) {
        if (lock_) kpi_IOLockLock(lock_);
    }
    ~LockGuard() noexcept {
        if (lock_) kpi_IOLockUnlock(lock_);
    }
    LockGuard(const LockGuard &) = delete;
    LockGuard &operator=(const LockGuard &) = delete;

  private:
    IOLock *lock_;
};

} // namespace

Status Bus::init(uint64_t phys_base, uint32_t pclk_hz, uint32_t bus_hz) noexcept {
    if (phys_base == 0ULL) return Status::kInvalidArg;
    if (!lock_) {
        lock_ = kpi_IOLockAlloc();
        if (!lock_) return Status::kNotReady;
    }

    LockGuard guard(lock_);
    if (!mmio_.valid()) {
        if (!mmio_.map(phys_base, kMmioBytes)) return Status::kNotReady;
    }
    return ctrl_.init(&mmio_, &delay_us, pclk_hz, bus_hz);
}

void Bus::quiesce() noexcept {
    if (!lock_) return;
    LockGuard guard(lock_);
    ctrl_.quiesce();
}

bool Bus::ready() const noexcept {
    return ctrl_.ready();
}
uint16_t Bus::version() const noexcept {
    return ctrl_.version();
}
uint32_t Bus::clkdiv() const noexcept {
    return ctrl_.clkdiv();
}

Status Bus::probe(uint8_t addr7) noexcept {
    if (!lock_) return Status::kNotReady;
    LockGuard guard(lock_);
    return ctrl_.probe(addr7);
}

Status Bus::write(uint8_t addr7, const uint8_t *data, uint32_t len) noexcept {
    if (!lock_) return Status::kNotReady;
    LockGuard guard(lock_);
    return ctrl_.write(addr7, data, len);
}

Status Bus::write_reg(uint8_t addr7, uint8_t reg, const uint8_t *data, uint32_t len) noexcept {
    if (!lock_) return Status::kNotReady;
    LockGuard guard(lock_);
    return ctrl_.write_reg(addr7, &reg, 1u, data, len);
}

Status Bus::read_reg(uint8_t addr7, uint8_t reg, uint8_t *out, uint32_t len) noexcept {
    if (!lock_) return Status::kNotReady;
    LockGuard guard(lock_);
    return ctrl_.read_reg(addr7, &reg, 1u, out, len);
}

Status Bus::read(uint8_t addr7, uint8_t *out, uint32_t len) noexcept {
    if (!lock_) return Status::kNotReady;
    LockGuard guard(lock_);
    return ctrl_.read(addr7, out, len);
}

} // namespace malum::rk3588_i2c
