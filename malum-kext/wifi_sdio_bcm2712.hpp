#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_sdio_protocol.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::wifi_native::sdio {

// The dedicated non-removable WLAN host, polled. One thread at a time: boot, then the radio worker.
// The pin registers are shared with Bluetooth and the power button, see radio_pins.hpp.
class Bcm2712Host {
  public:
    bool initialize(bool is_d0) noexcept;
    // Powers WLAN off and gives the pins back. initialize() may be called again afterwards.
    void shutdown() noexcept;
    ~Bcm2712Host() { shutdown(); }

    bool read(unsigned function, uint32_t address, uint8_t &value) noexcept;
    bool write(unsigned function, uint32_t address, uint8_t value) noexcept;
    bool transfer(Direction direction, unsigned function, uint32_t address, AddressMode address_mode,
                  TransferMode transfer_mode, unsigned block_size, uint8_t *data, size_t size) noexcept;
    bool enable_function(unsigned function) noexcept;
    void begin_firmware_probe() noexcept;
    void enable_dat1(bool enabled) noexcept;
    bool dat1_asserted() const noexcept;
    uint16_t wlan_device_id() const noexcept { return wlan_device_id_; }

  private:
    bool reset(unsigned mask) noexcept;
    bool clock(uint32_t hz) noexcept;
    bool command(unsigned index, uint32_t argument, unsigned flags, uint32_t &response,
                 uint16_t transfer_flags = 0) noexcept;
    bool wait_irq(uint32_t completion, uint64_t timeout_us) noexcept;
    void reset_lines() noexcept;
    bool cis(unsigned function, CisInfo &info) noexcept;
    bool block_size(unsigned function, unsigned size) noexcept;

    MmioRegion host_;
    MmioRegion pins_;
    MmioRegion gpio_;
    uint64_t deadline_us_ = 0;
    uint32_t base_clock_hz_ = 0;
    uint32_t last_irq_ = 0;
    uint32_t original_wl_oden_ = 0;
    uint32_t original_wl_dir_ = 0;
    uint32_t original_wl_data_ = 0;
    uint32_t original_mux_[2]{};
    uint32_t original_pull_[2]{};
    uint32_t original_card_detect_ = 0;
    uint32_t original_pin_select_ = 0;
    uint32_t original_cq_capability_ = 0;
    uint16_t wlan_device_id_ = 0;
    bool pins_configured_ = false;
    bool host_configured_ = false;
    bool is_d0_ = false;
    bool firmware_probe_ = false;
};

} // namespace ravyn::wifi_native::sdio
