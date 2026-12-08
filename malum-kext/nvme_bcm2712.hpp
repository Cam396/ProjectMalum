#pragma once
/* Clean-room BCM2712 PCIe1 x1 Root Complex & NVMe 1.4+ Native Block Storage Driver
 * (`RavynPi5NVMe`) for Project Malum (macOS 27.2.1 on Raspberry Pi 5).
 *
 * Features:
 *   - BCM2712 PCIe1 RC link probe (Gen 1/2/3 x1), ECAM enumeration, 64-bit BAR0,
 *     and hole-free 64 GiB inbound DMA window (RC_BAR4 @ 0x10_0000_0000 -> Host 0x0).
 *   - Uncached coherent Admin SQ/CQ + I/O SQ/CQ rings via malum_platform.hpp.
 *   - NVMe Identify Controller/Namespace, SMART/Health log page (LID 0x02),
 *     Dataset Management (TRIM), Flush, Read/Write with PRP1/PRP2/PRP-List DMA,
 *     and Host Memory Buffer (HMB) probing.
 *   - Exposes native macOS IOBlockStorageDevice for direct APFS boot and data I/O.
 *   - Cleanly exits in <1 ms when no PCIe NVMe SSD is physically connected.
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
