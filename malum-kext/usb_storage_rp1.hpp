#pragma once
/* Clean-room USB Mass Storage (Bulk-Only Transport / SCSI-10 & SCSI-16) Block Storage
 * Driver (`RavynUSBStorage`) for Project Malum (macOS 27.2.1 on Raspberry Pi 5 RP1 xHCI).
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::usb_stor {

using BulkXferFn = bool (*)(void *ctx, bool dir_in, void *buf, uint32_t len, uint32_t *got_out) noexcept;
using RecoverFn = bool (*)(void *ctx, bool dir_in) noexcept;

struct BulkDeviceConfig {
    void *transport_ctx;
    BulkXferFn bulk_xfer;
    RecoverFn recover_stall;
    uint16_t vid;
    uint16_t pid;
    uint32_t max_xfer_bytes;
    uint8_t hc_idx;
    uint8_t slot_id;
    uint8_t proto;
    bool is_superspeed;
};

bool attach_bot_device(const BulkDeviceConfig &cfg) noexcept;
void detach_slot(uint8_t hc_idx, uint8_t slot_id) noexcept;

} // namespace ravyn::usb_stor
