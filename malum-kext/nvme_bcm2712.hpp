#pragma once
/* Clean-room BCM2712 PCIe1 x1 Root Complex & NVMe 1.4+ Native Block Storage Driver
 * (`RavynPi5NVMe`) for Project Malum (macOS 27.2.1 on Raspberry Pi 5).
 *
 * Uses BCM2712's hardware-verified 64 GiB inbound DMA setup (platform::configure_bcm2712_inbound_dma),
 * explicit ARM64 cache maintenance on host block buffers, uncached Admin/IO SQ/CQ rings,
 * SMART/Health telemetry, TRIM/DSM, HMB capability reporting, and CSTS.CFS reset recovery.
 */

#include <stdint.h>

namespace ravyn::nvme {

struct SmartHealth {
    bool valid;
    uint8_t critical_warning;
    uint16_t temperature_k;
    uint8_t avail_spare;
    uint8_t avail_spare_thresh;
    uint8_t pct_used;
    uint64_t data_units_read;
    uint64_t data_units_written;
    uint64_t power_cycles;
    uint64_t power_on_hours;
    uint64_t media_errors;
};

struct ControllerInfo {
    bool online;
    uint8_t pcie_gen;
    uint8_t pcie_width;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t nvme_version;
    uint32_t sector_bytes;
    uint64_t total_blocks;
    uint32_t max_transfer_bytes;
    uint32_t hmpre_pages;
    uint32_t hmmin_pages;
    bool supports_trim;
    bool supports_vwc;
    char model[41];
    char serial[21];
    char firmware[9];
    SmartHealth smart;
};

bool register_nvme() noexcept;
bool is_online() noexcept;
void query_info(ControllerInfo &out) noexcept;
bool trim_range(uint64_t start_lba, uint32_t block_count) noexcept;

} // namespace ravyn::nvme
