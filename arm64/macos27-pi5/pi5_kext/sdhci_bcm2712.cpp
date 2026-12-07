/* Clean-room BCM2712 SDHCI v3.0 (0x1000fff000) driver & IOBlockStorageDevice service.
 *
 * Exposes the Raspberry Pi 5 microSD card to macOS 27.2.1 IOStorageFamily ->
 * IOGUIDPartitionScheme -> IOMediaBSDClient -> APFS as disk0 / disk0s*.
 */

#include "sdhci_bcm2712.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::sdhci {

namespace {

inline constexpr uint64_t kSdhciPhys       = 0x1000fff000ULL;
inline constexpr uint64_t kBlockSize       = 512ULL;
inline constexpr uint32_t kMaxChunkSectors = 128u;  /* 64 KiB PIO bounce chunks */

/* SDHCI v3.0 register offsets */
inline constexpr uint32_t kRegBlkSizeCnt = 0x04u;
inline constexpr uint32_t kRegArg        = 0x08u;
inline constexpr uint32_t kRegXferCmd    = 0x0Cu;
inline constexpr uint32_t kRegResp0      = 0x10u;
inline constexpr uint32_t kRegDataPort   = 0x20u;
inline constexpr uint32_t kRegPresent    = 0x24u;
inline constexpr uint32_t kRegHostCtl1   = 0x28u;
inline constexpr uint32_t kRegClockCtl   = 0x2Cu;
inline constexpr uint32_t kRegIntStatus  = 0x30u;
inline constexpr uint32_t kRegIntStsEn   = 0x34u;
inline constexpr uint32_t kRegIntSigEn   = 0x38u;
inline constexpr uint32_t kRegHostCtl2   = 0x3Cu;
inline constexpr uint32_t kRegCap0       = 0x40u;
inline constexpr uint32_t kRegCap1       = 0x44u;

/* SDHCI command response flags (placed in upper 16 bits of kRegXferCmd) */
inline constexpr uint32_t kRespNone    = 0x00u;
inline constexpr uint32_t kResp136     = 0x01u | 0x08u;          /* R2 */
inline constexpr uint32_t kResp48      = 0x02u | 0x08u | 0x10u;  /* R1/R6/R7 */
inline constexpr uint32_t kResp48NoCrc = 0x02u;                  /* R3 (ACMD41) */
inline constexpr uint32_t kResp48Busy  = 0x03u | 0x08u | 0x10u;  /* R1b */

/* Object layout: 0x200 bytes total (base IOBlockStorageDevice <= 0x100 bytes). */
inline constexpr uint32_t kInstanceSize = 0x200u;

struct Controller {
    MmioRegion mmio;
    IOLock *lock;
    uint8_t *bounce;
    uint64_t block_count;
    uint64_t capacity_bytes;
    uint32_t base_clock_hz;
    uint32_t rca;
    bool sdhc;
    bool read_only;
    bool online;
};

Controller g_ctl{};
CustomMetaClass g_meta{};
uint64_t *g_vptr = nullptr;
void *g_instance = nullptr;

bool reset_lines(uint32_t mask) noexcept {
    const uint32_t reg = g_ctl.mmio.rd32(kRegClockCtl);
    g_ctl.mmio.wr32(kRegClockCtl, (reg & 0x00FFFFFFu) | ((mask & 0x07u) << 24));
    for (uint32_t i = 0; i < 100000u; ++i) {
        if (((g_ctl.mmio.rd32(kRegClockCtl) >> 24) & mask) == 0u) return true;
        udelay(2u);
    }
    return false;
}

bool set_clock(uint32_t target_hz) noexcept {
    g_ctl.mmio.wr32(kRegClockCtl, (0x0Eu << 16));
    udelay(50u);

    uint32_t div = 1u;
    if (target_hz > 0u && g_ctl.base_clock_hz > target_hz) {
        div = (g_ctl.base_clock_hz + (2u * target_hz) - 1u) / (2u * target_hz);
        if (div == 0u) div = 1u;
        if (div > 1023u) div = 1023u;
    } else if (g_ctl.base_clock_hz <= target_hz) {
        div = 0u;
    }

    const uint32_t clk = ((div & 0xFFu) << 8) | (((div >> 8) & 0x03u) << 6) | 0x01u;
    g_ctl.mmio.wr32(kRegClockCtl, (0x0Eu << 16) | clk);

    bool stable = false;
    for (uint32_t i = 0; i < 50000u; ++i) {
        if ((g_ctl.mmio.rd32(kRegClockCtl) & 0x02u) != 0u) {
            stable = true;
            break;
        }
        udelay(2u);
    }
    if (!stable) {
        klog("[RAVYN-SDHCI] internal clock failed to stabilize (target=%u Hz)\n", target_hz);
        return false;
    }

    g_ctl.mmio.wr32(kRegClockCtl, (0x0Eu << 16) | clk | 0x04u);
    udelay(2000u);
    return true;
}

bool wait_inhibit(uint32_t mask, uint32_t timeout_ms) noexcept {
    const uint32_t iters = timeout_ms * 200u;
    for (uint32_t i = 0; i < iters; ++i) {
        if ((g_ctl.mmio.rd32(kRegPresent) & mask) == 0u) return true;
        udelay(5u);
    }
    return false;
}

bool send_cmd(uint32_t cmd_idx, uint32_t arg, uint32_t resp_flags, uint32_t out_resp[4]) noexcept {
    uint32_t inhibit = 0x01u;
    if ((resp_flags & 0x03u) == 0x03u && cmd_idx != 12u) inhibit |= 0x02u;
    if (!wait_inhibit(inhibit, 500u)) {
        klog("[RAVYN-SDHCI] CMD%u inhibit timeout (PSTATE=0x%08x)\n",
                  cmd_idx, g_ctl.mmio.rd32(kRegPresent));
        return false;
    }

    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegArg, arg);
    const uint32_t cmd_word = ((cmd_idx & 0x3Fu) << 8) | (resp_flags & 0xFFu);
    g_ctl.mmio.wr32(kRegXferCmd, cmd_word << 16);

    bool done = false;
    for (uint32_t i = 0; i < 200000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            reset_lines(0x06u);
            return false;
        }
        if ((st & 0x01u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x01u);
            done = true;
            break;
        }
        udelay(2u);
    }
    if (!done) {
        reset_lines(0x06u);
        return false;
    }

    if ((resp_flags & 0x03u) == 0x03u) {
        for (uint32_t i = 0; i < 250000u; ++i) {
            const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
            if ((st & 0x8000u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, st);
                reset_lines(0x06u);
                return false;
            }
            if ((st & 0x02u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, 0x02u);
                break;
            }
            udelay(2u);
        }
        wait_inhibit(0x02u, 500u);
    }

    if (out_resp) {
        out_resp[0] = g_ctl.mmio.rd32(kRegResp0 + 0x0u);
        out_resp[1] = g_ctl.mmio.rd32(kRegResp0 + 0x4u);
        out_resp[2] = g_ctl.mmio.rd32(kRegResp0 + 0x8u);
        out_resp[3] = g_ctl.mmio.rd32(kRegResp0 + 0xCu);
    }
    return true;
}

bool switch_high_speed() noexcept {
    if (!wait_inhibit(0x03u, 500u)) return false;
    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegBlkSizeCnt, (1u << 16) | 0x7040u); /* 1 block of 64 bytes */
    g_ctl.mmio.wr32(kRegArg, 0x80FFFFF1u);                 /* Switch Group 1 -> SDR25 (50 MHz) */
    g_ctl.mmio.wr32(kRegXferCmd, (((6u << 8) | 0x3Au) << 16) | 0x0010u);

    bool cmd_ok = false;
    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            reset_lines(0x06u);
            return false;
        }
        if ((st & 0x01u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x01u);
            cmd_ok = true;
            break;
        }
        udelay(1u);
    }
    if (!cmd_ok) {
        reset_lines(0x06u);
        return false;
    }

    bool brr_ok = false;
    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            reset_lines(0x06u);
            return false;
        }
        if ((st & 0x20u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x20u);
            brr_ok = true;
            break;
        }
        udelay(1u);
    }
    if (!brr_ok) {
        reset_lines(0x06u);
        return false;
    }

    uint32_t words[16]{};
    auto *data_port = reinterpret_cast<volatile uint32_t *>(g_ctl.mmio.raw() + kRegDataPort);
    for (uint32_t w = 0; w < 16u; ++w) words[w] = *data_port;
    __asm__ volatile("dsb sy" ::: "memory");

    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x02u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x02u);
            break;
        }
        udelay(1u);
    }

    const auto *bytes = reinterpret_cast<const uint8_t *>(words);
    /* SD 3.01 Table 4-11: bits [379:376] = byte 16 low nibble == 1 (High-Speed selected) */
    if ((bytes[16] & 0x0Fu) != 1u) return false;
    g_ctl.mmio.wr32(kRegHostCtl1, g_ctl.mmio.rd32(kRegHostCtl1) | 0x04u);
    return true;
}

bool init_card() noexcept {
    const uint32_t cap0 = g_ctl.mmio.rd32(kRegCap0);
    const uint32_t cap1 = g_ctl.mmio.rd32(kRegCap1);
    const uint32_t pstate0 = g_ctl.mmio.rd32(kRegPresent);
    klog("[RAVYN-SDHCI] CAP0=0x%08x CAP1=0x%08x PSTATE=0x%08x\n", cap0, cap1, pstate0);

    uint32_t base_mhz = (cap0 >> 8) & 0xFFu;
    if (base_mhz == 0u) base_mhz = 200u;
    g_ctl.base_clock_hz = base_mhz * 1000000u;

    if (!reset_lines(0x01u)) {
        klog("[RAVYN-SDHCI] SW_RESET_ALL failed\n");
        return false;
    }

    g_ctl.mmio.wr32(kRegHostCtl2, 0u);
    g_ctl.mmio.wr32(kRegHostCtl1, 0u);
    udelay(5000u);
    g_ctl.mmio.wr32(kRegHostCtl1, 0x00000F00u);  /* 3.3V | Bus Power ON */
    udelay(15000u);

    g_ctl.mmio.wr32(kRegIntStsEn, 0xFFFF00FFu);
    g_ctl.mmio.wr32(kRegIntSigEn, 0u);
    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);

    if (!set_clock(400000u)) return false;

    uint32_t resp[4] = {};
    if (!send_cmd(0u, 0u, kRespNone, nullptr)) {
        klog("[RAVYN-SDHCI] CMD0 failed\n");
        return false;
    }
    udelay(2000u);

    const bool v2 = send_cmd(8u, 0x000001AAu, kResp48, resp) && ((resp[0] & 0xFFFu) == 0x1AAu);
    const uint32_t acmd41_arg = (v2 ? 0x40000000u : 0u) | 0x00FF8000u;

    uint32_t ocr = 0;
    bool ready = false;
    for (uint32_t attempt = 0; attempt < 500u; ++attempt) {
        if (!send_cmd(55u, 0u, kResp48, resp)) {
            udelay(2000u);
            continue;
        }
        if (send_cmd(41u, acmd41_arg, kResp48NoCrc, resp)) {
            ocr = resp[0];
            if ((ocr & 0x80000000u) != 0u) {
                ready = true;
                break;
            }
        }
        udelay(2000u);
    }
    if (!ready) {
        klog("[RAVYN-SDHCI] ACMD41 timeout (v2=%d ocr=0x%08x)\n", v2 ? 1 : 0, ocr);
        return false;
    }
    g_ctl.sdhc = ((ocr & 0x40000000u) != 0u);

    if (!send_cmd(2u, 0u, kResp136, resp)) {
        klog("[RAVYN-SDHCI] CMD2 failed\n");
        return false;
    }
    const uint32_t cid3 = resp[3];
    const uint32_t cid2 = resp[2];

    if (!send_cmd(3u, 0u, kResp48, resp)) {
        klog("[RAVYN-SDHCI] CMD3 failed\n");
        return false;
    }
    g_ctl.rca = resp[0] & 0xFFFF0000u;

    if (!send_cmd(9u, g_ctl.rca, kResp136, resp)) {
        klog("[RAVYN-SDHCI] CMD9 failed\n");
        return false;
    }
    const uint32_t csd_ver = (resp[3] >> 22) & 0x3u;
    if (csd_ver == 1u) {
        const uint64_t c_size = static_cast<uint64_t>((resp[1] >> 8) & 0x3FFFFFu);
        g_ctl.block_count = (c_size + 1ULL) * 1024ULL;
        g_ctl.capacity_bytes = g_ctl.block_count * kBlockSize;
    } else {
        const uint32_t read_bl_len = (resp[2] >> 8) & 0xFu;
        const uint32_t c_size = ((resp[2] & 0x03u) << 10) | ((resp[1] >> 22) & 0x3FFu);
        const uint32_t c_size_mult = (resp[1] >> 7) & 0x7u;
        g_ctl.capacity_bytes =
            (static_cast<uint64_t>(c_size + 1u) << (c_size_mult + 2u)) << read_bl_len;
        g_ctl.block_count = g_ctl.capacity_bytes / kBlockSize;
    }

    if (!send_cmd(7u, g_ctl.rca, kResp48Busy, resp)) {
        klog("[RAVYN-SDHCI] CMD7 failed\n");
        return false;
    }

    if (send_cmd(55u, g_ctl.rca, kResp48, resp) && send_cmd(6u, 2u, kResp48, resp)) {
        g_ctl.mmio.wr32(kRegHostCtl1, 0x00000F02u);  /* 3.3V ON | 4-bit bus */
    }
    if (!g_ctl.sdhc) send_cmd(16u, 512u, kResp48, resp);

    int target_mhz = 50;
    kpi_PE_parse_boot_argn("ravyn_sdhci_mhz", &target_mhz, sizeof(target_mhz));
    if (target_mhz < 1 || target_mhz > 50) target_mhz = 50;
    if (target_mhz > 25 && !switch_high_speed()) {
        klog("[RAVYN-SDHCI] High-Speed CMD6 declined -> falling back to 25 MHz\n");
        target_mhz = 25;
    }
    if (!set_clock(static_cast<uint32_t>(target_mhz) * 1000000u)) return false;

    /* Default to read-only protection unless explicit ravyn_sdhci_rw=1 is passed. */
    g_ctl.read_only = true;
    int rw_arg = 0;
    if (kpi_PE_parse_boot_argn("ravyn_sdhci_rw", &rw_arg, sizeof(rw_arg)) && rw_arg == 1) {
        g_ctl.read_only = false;
    }

    klog("[RAVYN-SDHCI] ONLINE! RCA=0x%04x SDHC=%d CSDv%u CID=%08x:%08x clk=%dMHz ro=%d "
              "sectors=%llu (%llu MiB)\n",
              g_ctl.rca >> 16, g_ctl.sdhc ? 1 : 0, csd_ver + 1u, cid3, cid2,
              target_mhz, g_ctl.read_only ? 1 : 0,
              static_cast<unsigned long long>(g_ctl.block_count),
              static_cast<unsigned long long>(g_ctl.capacity_bytes / (1024ULL * 1024ULL)));
    return true;
}

bool transfer_once(uint64_t lba, uint32_t count, bool is_read, uint8_t *buf) noexcept {
    if (!wait_inhibit(0x03u, 1000u)) return false;

    g_ctl.mmio.wr32(kRegIntStatus, 0xFFFFFFFFu);
    g_ctl.mmio.wr32(kRegBlkSizeCnt, (count << 16) | 0x7200u);
    g_ctl.mmio.wr32(kRegArg, g_ctl.sdhc ? static_cast<uint32_t>(lba)
                                        : static_cast<uint32_t>(lba * 512ULL));

    uint32_t cmd_idx = 0;
    uint32_t xfer_mode = 0;
    if (count == 1u) {
        cmd_idx = is_read ? 17u : 24u;
        xfer_mode = is_read ? 0x0010u : 0x0000u;
    } else {
        cmd_idx = is_read ? 18u : 25u;
        xfer_mode = 0x0026u | (is_read ? 0x0010u : 0x0000u);
    }
    const uint32_t cmd_word = (cmd_idx << 8) | 0x3Au;
    g_ctl.mmio.wr32(kRegXferCmd, (cmd_word << 16) | xfer_mode);

    bool cmd_ok = false;
    for (uint32_t i = 0; i < 200000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            return false;
        }
        if ((st & 0x01u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x01u);
            cmd_ok = true;
            break;
        }
        if (i < 512u) {
            __asm__ volatile("yield");
        } else {
            udelay(1u);
        }
    }
    if (!cmd_ok) return false;

    auto *data_port = reinterpret_cast<volatile uint32_t *>(g_ctl.mmio.raw() + kRegDataPort);
    const uint32_t ready_bit = is_read ? 0x20u : 0x10u;

    for (uint32_t b = 0; b < count; ++b) {
        bool blk_ready = false;
        for (uint32_t i = 0; i < 400000u; ++i) {
            const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
            if ((st & 0x8000u) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, st);
                return false;
            }
            if ((st & ready_bit) != 0u) {
                g_ctl.mmio.wr32(kRegIntStatus, ready_bit);
                blk_ready = true;
                break;
            }
            if (i < 2048u) {
                __asm__ volatile("yield");
            } else {
                udelay(1u);
            }
        }
        if (!blk_ready) return false;

        auto *words = reinterpret_cast<uint32_t *>(buf + static_cast<size_t>(b) * 512u);
        if (is_read) {
            for (uint32_t w = 0; w < 128u; ++w) words[w] = *data_port;
        } else {
            for (uint32_t w = 0; w < 128u; ++w) *data_port = words[w];
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool xfer_ok = false;
    for (uint32_t i = 0; i < 500000u; ++i) {
        const uint32_t st = g_ctl.mmio.rd32(kRegIntStatus);
        if ((st & 0x8000u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, st);
            return false;
        }
        if ((st & 0x02u) != 0u) {
            g_ctl.mmio.wr32(kRegIntStatus, 0x02u);
            xfer_ok = true;
            break;
        }
        if (i < 512u) {
            __asm__ volatile("yield");
        } else {
            udelay(1u);
        }
    }
    if (!xfer_ok) return false;

    if (!is_read) wait_inhibit(0x02u, 1000u);
    return true;
}

bool transfer(uint64_t lba, uint32_t count, bool is_read, uint8_t *buf) noexcept {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (transfer_once(lba, count, is_read, buf)) return true;
        reset_lines(0x06u);
        if (count > 1u) {
            uint32_t r[4];
            send_cmd(12u, 0u, kResp48Busy, r);
        }
        udelay(1000u);
    }
    klog("[RAVYN-SDHCI] transfer failed after 3 attempts (lba=%llu cnt=%u rd=%d)\n",
              static_cast<unsigned long long>(lba), count, is_read ? 1 : 0);
    return false;
}

/* =========================================================================
 * IOBlockStorageDevice virtual method implementations
 * ========================================================================= */
const OSMetaClass *mc_getMetaClass(const void *) noexcept { return g_meta.as_meta(); }
OSObject *mc_alloc(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

IOReturn blk_doEjectMedia(void *) noexcept { return kIOReturnUnsupported; }
IOReturn blk_doFormatMedia(void *, uint64_t) noexcept { return kIOReturnUnsupported; }

uint32_t blk_doGetFormatCapacities(const void *, uint64_t *capacities, uint32_t max_count) noexcept {
    if (capacities && max_count >= 1u) capacities[0] = g_ctl.capacity_bytes;
    return 1u;
}

IOReturn blk_doLockUnlockMedia(void *, bool) noexcept { return kIOReturnUnsupported; }
IOReturn blk_doSynchronizeCache(void *) noexcept { return kIOReturnSuccess; }
IOReturn blk_doSynchronize(void *, uint64_t, uint64_t, uint32_t) noexcept { return kIOReturnSuccess; }

char *blk_getVendorString(void *) noexcept {
    static char s[] = "Broadcom";
    return s;
}
char *blk_getProductString(void *) noexcept {
    static char s[] = "BCM2712 SDHCI SDXC";
    return s;
}
char *blk_getRevisionString(void *) noexcept {
    static char s[] = "1.0";
    return s;
}
char *blk_getAdditionalInfo(void *) noexcept {
    static char s[] = "Pi 5 Native SDHCI (macOS 27)";
    return s;
}

IOReturn blk_reportBlockSize(void *, uint64_t *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = kBlockSize;
    return kIOReturnSuccess;
}

IOReturn blk_reportMaxValidBlock(void *, uint64_t *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = (g_ctl.block_count > 0u) ? (g_ctl.block_count - 1ULL) : 0ULL;
    return kIOReturnSuccess;
}

IOReturn blk_reportMediaState(void *, bool *media_present, bool *changed_state) noexcept {
    if (media_present) *media_present = g_ctl.online;
    if (changed_state) *changed_state = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportEjectability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportLockability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportPollRequirements(void *, bool *poll_req, bool *poll_exp) noexcept {
    if (poll_req) *poll_req = false;
    if (poll_exp) *poll_exp = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportRemovability(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_reportWriteProtection(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = g_ctl.read_only;
    return kIOReturnSuccess;
}

IOReturn blk_getWriteCacheState(void *, bool *out) noexcept {
    if (!out) return kIOReturnBadArgument;
    *out = false;
    return kIOReturnSuccess;
}

IOReturn blk_setWriteCacheState(void *, bool) noexcept { return kIOReturnUnsupported; }

IOReturn blk_doAsyncReadWrite(void *, IOMemoryDescriptor *buffer, uint64_t block, uint64_t count,
                              IOStorageAttributes *, IOStorageCompletion *completion) noexcept {
    if (!buffer || !completion || !completion->action || !g_ctl.lock || count == 0u ||
        block >= g_ctl.block_count || count > g_ctl.block_count - block) {
        return kIOReturnBadArgument;
    }

    const IOByteCount length = count * kBlockSize;
    const IODirection dir = kpi_IOMemoryDescriptor_getDirection(buffer) & 0x3u;
    if (kpi_IOMemoryDescriptor_getLength(buffer) < length ||
        (dir != kIODirectionIn && dir != kIODirectionOut)) {
        return kIOReturnBadArgument;
    }

    kpi_IOLockLock(g_ctl.lock);
    static uint32_t s_io_logs = 0;
    if (s_io_logs < 6u) {
        s_io_logs++;
        klog("[RAVYN-SDHCI] I/O #%u dir=%u lba=%llu cnt=%llu\n",
             s_io_logs, dir, static_cast<unsigned long long>(block),
             static_cast<unsigned long long>(count));
    }
    if (!g_ctl.online) {
        kpi_IOLockUnlock(g_ctl.lock);
        return kIOReturnOffline;
    }
    if (dir == kIODirectionOut && g_ctl.read_only) {
        kpi_IOLockUnlock(g_ctl.lock);
        complete_storage(completion, kIOReturnLockedWrite, 0u);
        return kIOReturnSuccess;
    }

    uint64_t cur_lba = block;
    uint64_t rem = count;
    IOByteCount buf_off = 0;
    bool ok = true;

    while (rem > 0u) {
        const uint32_t chunk = static_cast<uint32_t>((rem > kMaxChunkSectors) ? kMaxChunkSectors : rem);
        const IOByteCount chunk_bytes = static_cast<IOByteCount>(chunk) * kBlockSize;

        if (dir == kIODirectionIn) {
            if (!transfer(cur_lba, chunk, true, g_ctl.bounce) ||
                kpi_IOMemoryDescriptor_writeBytes(buffer, buf_off, g_ctl.bounce, chunk_bytes) != chunk_bytes) {
                ok = false;
                break;
            }
        } else {
            if (kpi_IOMemoryDescriptor_readBytes(buffer, buf_off, g_ctl.bounce, chunk_bytes) != chunk_bytes ||
                !transfer(cur_lba, chunk, false, g_ctl.bounce)) {
                ok = false;
                break;
            }
        }
        cur_lba += chunk;
        rem -= chunk;
        buf_off += chunk_bytes;
    }

    kpi_IOLockUnlock(g_ctl.lock);
    complete_storage(completion, ok ? kIOReturnSuccess : kIOReturnIOError, buf_off);
    return kIOReturnSuccess;
}

/* IEEE 802.3 CRC32 for strict GPT header/table verification */
uint32_t crc32_ieee(const uint8_t *data, size_t len) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

bool repair_primary_gpt_from_backup() noexcept {
    if (g_ctl.block_count <= 64ULL) return false;
    uint8_t *lba01 = g_ctl.bounce;
    uint8_t *bak   = g_ctl.bounce + 4096u;

    if (!transfer(0ULL, 2u, true, lba01)) return false;
    const uint16_t cur_mbr = *reinterpret_cast<const uint16_t *>(lba01 + 510);
    const uint64_t cur_gpt = *reinterpret_cast<const uint64_t *>(lba01 + 512);
    if (cur_mbr != 0u || cur_gpt != 0ULL) {
        klog("[RAVYN-SDHCI] GPT repair skipped: LBA0/1 non-empty (mbr=0x%04x gpt=0x%016llx)\n",
             cur_mbr, static_cast<unsigned long long>(cur_gpt));
        return false;
    }

    const uint64_t last_lba = g_ctl.block_count - 1ULL;
    if (!transfer(last_lba, 1u, true, bak)) return false;
    if (*reinterpret_cast<const uint64_t *>(bak) != 0x5452415020494645ULL) {
        klog("[RAVYN-SDHCI] GPT repair aborted: Backup GPT signature invalid!\n");
        return false;
    }
    const uint32_t hdr_sz = *reinterpret_cast<const uint32_t *>(bak + 12);
    const uint32_t orig_crc = *reinterpret_cast<const uint32_t *>(bak + 16);
    if (hdr_sz < 92u || hdr_sz > 512u) return false;

    uint8_t hdr[512];
    mem_copy(hdr, bak, 512u);
    *reinterpret_cast<uint32_t *>(hdr + 16) = 0u;
    if (crc32_ieee(hdr, hdr_sz) != orig_crc) {
        klog("[RAVYN-SDHCI] GPT repair aborted: Backup GPT CRC32 mismatch!\n");
        return false;
    }

    /* Rebuild Primary GPT Header at LBA 1 */
    *reinterpret_cast<uint64_t *>(hdr + 24) = 1ULL;      /* MyLBA = 1 */
    *reinterpret_cast<uint64_t *>(hdr + 32) = last_lba;  /* AlternateLBA = last_lba */
    *reinterpret_cast<uint64_t *>(hdr + 72) = 2ULL;      /* PartitionEntryLBA = 2 */
    *reinterpret_cast<uint32_t *>(hdr + 16) = 0u;
    const uint32_t new_crc = crc32_ieee(hdr, hdr_sz);
    *reinterpret_cast<uint32_t *>(hdr + 16) = new_crc;

    /* Rebuild standard GPT Protective MBR at LBA 0 */
    uint8_t mbr[512];
    mem_zero(mbr, 512u);
    mbr[446 + 1] = 0x00u;
    mbr[446 + 2] = 0x02u;
    mbr[446 + 3] = 0x00u;
    mbr[446 + 4] = 0xEEu;  /* GPT Protective */
    mbr[446 + 5] = 0xFFu;
    mbr[446 + 6] = 0xFFu;
    mbr[446 + 7] = 0xFFu;
    *reinterpret_cast<uint32_t *>(mbr + 446 + 8) = 1u;
    const uint32_t mbr_secs = (last_lba > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(last_lba);
    *reinterpret_cast<uint32_t *>(mbr + 446 + 12) = mbr_secs;
    mbr[510] = 0x55u;
    mbr[511] = 0xAAu;

    mem_copy(lba01, mbr, 512u);
    mem_copy(lba01 + 512u, hdr, 512u);
    if (!transfer(0ULL, 2u, false, lba01)) {
        klog("[RAVYN-SDHCI] GPT repair write to LBA 0..1 failed!\n");
        return false;
    }
    klog("[RAVYN-SDHCI] RESTORED Protective MBR (LBA 0) + Primary GPT Header (LBA 1, crc=0x%08x) from Backup GPT!\n",
         new_crc);
    return true;
}

}  // namespace

bool register_service() noexcept {
    if (g_ctl.online) return true;

    g_ctl.lock = kpi_IOLockAlloc();
    g_ctl.bounce = static_cast<uint8_t *>(kpi_IOMallocData(kMaxChunkSectors * kBlockSize));
    if (!g_ctl.lock || !g_ctl.bounce) {
        klog("[RAVYN-SDHCI] failed to allocate lock/bounce buffer\n");
        return false;
    }
    if (!g_ctl.mmio.map(kSdhciPhys, 0x1000u)) {
        klog("[RAVYN-SDHCI] failed to map MMIO @ 0x%llx\n",
                  static_cast<unsigned long long>(kSdhciPhys));
        return false;
    }
    if (!init_card()) return false;
    g_ctl.online = true;

    int repair_arg = 0;
    if (kpi_PE_parse_boot_argn("ravyn_gpt_repair", &repair_arg, sizeof(repair_arg)) && repair_arg == 1) {
        repair_primary_gpt_from_backup();
    }

    /* Read-only MBR / GPT / backup-GPT partition summary so boot log confirms live microSD layout */
    if (transfer(0ULL, 6u, true, g_ctl.bounce)) {
        const uint16_t mbr_sig = *reinterpret_cast<const uint16_t *>(g_ctl.bounce + 510);
        klog("[RAVYN-SDHCI] LBA0 MBR sig=0x%04x\n", mbr_sig);
        for (uint32_t i = 0; i < 4u; ++i) {
            const uint8_t *p = g_ctl.bounce + 446u + i * 16u;
            const uint8_t ptype = p[4];
            if (ptype == 0u) continue;
            const uint32_t lba0 = *reinterpret_cast<const uint32_t *>(p + 8);
            const uint32_t secs = *reinterpret_cast<const uint32_t *>(p + 12);
            klog("[RAVYN-SDHCI]   MBR p%u: type=0x%02x lba=%u secs=%u (%u MiB)\n",
                 i + 1u, ptype, lba0, secs, secs / 2048u);
        }
        const uint64_t gpt_sig = *reinterpret_cast<const uint64_t *>(g_ctl.bounce + 512);
        klog("[RAVYN-SDHCI] LBA1 sig=0x%016llx\n", static_cast<unsigned long long>(gpt_sig));
        if (gpt_sig == 0x5452415020494645ULL) {  /* "EFI PART" */
            const uint32_t num_ents = *reinterpret_cast<const uint32_t *>(g_ctl.bounce + 512 + 80);
            const uint32_t ent_sz = *reinterpret_cast<const uint32_t *>(g_ctl.bounce + 512 + 84);
            const uint32_t max_show = (num_ents < 16u) ? num_ents : 16u;
            klog("[RAVYN-SDHCI] GPT valid! entries=%u ent_sz=%u\n", num_ents, ent_sz);
            for (uint32_t i = 0; i < max_show && ent_sz >= 128u; ++i) {
                const uint8_t *e = g_ctl.bounce + 1024u + static_cast<size_t>(i) * ent_sz;
                const uint64_t type_lo = *reinterpret_cast<const uint64_t *>(e);
                const uint64_t type_hi = *reinterpret_cast<const uint64_t *>(e + 8);
                if (type_lo == 0ULL && type_hi == 0ULL) continue;
                const uint64_t first_lba = *reinterpret_cast<const uint64_t *>(e + 32);
                const uint64_t last_lba = *reinterpret_cast<const uint64_t *>(e + 40);
                const uint64_t size_mib = ((last_lba - first_lba + 1ULL) * 512ULL) / (1024ULL * 1024ULL);
                klog("[RAVYN-SDHCI]   GPT p%u: lba %llu..%llu (%llu MiB) type_lo=0x%016llx\n",
                     i + 1u,
                     static_cast<unsigned long long>(first_lba),
                     static_cast<unsigned long long>(last_lba),
                     static_cast<unsigned long long>(size_mib),
                     static_cast<unsigned long long>(type_lo));
            }
        }
    }
    if (g_ctl.block_count > 34ULL && transfer(g_ctl.block_count - 1ULL, 1u, true, g_ctl.bounce)) {
        const uint64_t bsig = *reinterpret_cast<const uint64_t *>(g_ctl.bounce);
        klog("[RAVYN-SDHCI] Backup LBA %llu sig=0x%016llx\n",
             static_cast<unsigned long long>(g_ctl.block_count - 1ULL),
             static_cast<unsigned long long>(bsig));
    }

    int fix_isc = 0;
    if (!g_ctl.read_only &&
        kpi_PE_parse_boot_argn("ravyn_fix_isc_gpt", &fix_isc, sizeof(fix_isc)) && fix_isc == 1) {
        /* One-time idempotent GPT Type GUID upgrade for partition 5 -> Apple_APFS_ISC
         * (69646961-6700-11AA-AA11-00306543ECAC) so macOS 27 mount-phase-1 mounts xART & Hardware. */
        auto crc32_fn = [](const uint8_t *p, size_t n) noexcept -> uint32_t {
            uint32_t c = 0xFFFFFFFFu;
            for (size_t i = 0; i < n; ++i) {
                c ^= p[i];
                for (int b = 0; b < 8; ++b) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            }
            return ~c;
        };
        static constexpr uint8_t kIscGuid[16] = {
            0x61, 0x69, 0x64, 0x69, 0x00, 0x67, 0xAA, 0x11,
            0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC
        };
        uint8_t hdr_p[512], hdr_b[512];
        if (transfer(1ULL, 1u, true, hdr_p) &&
            transfer(g_ctl.block_count - 1ULL, 1u, true, hdr_b) &&
            transfer(2ULL, 32u, true, g_ctl.bounce)) {
            uint8_t *ent4 = g_ctl.bounce + 4u * 128u; /* 0-based index 4 = GPT p5 */
            bool already = true;
            for (int i = 0; i < 16; ++i) if (ent4[i] != kIscGuid[i]) already = false;
            if (!already) {
                for (int i = 0; i < 16; ++i) ent4[i] = kIscGuid[i];
                const uint32_t ent_crc = crc32_fn(g_ctl.bounce, 128u * 128u);
                const uint32_t hdr_sz_p = *reinterpret_cast<const uint32_t *>(hdr_p + 12);
                const uint32_t hdr_sz_b = *reinterpret_cast<const uint32_t *>(hdr_b + 12);
                *reinterpret_cast<uint32_t *>(hdr_p + 88) = ent_crc;
                *reinterpret_cast<uint32_t *>(hdr_p + 16) = 0u;
                *reinterpret_cast<uint32_t *>(hdr_p + 16) = crc32_fn(hdr_p, hdr_sz_p);
                *reinterpret_cast<uint32_t *>(hdr_b + 88) = ent_crc;
                *reinterpret_cast<uint32_t *>(hdr_b + 16) = 0u;
                *reinterpret_cast<uint32_t *>(hdr_b + 16) = crc32_fn(hdr_b, hdr_sz_b);
                const uint64_t backup_ents_lba = *reinterpret_cast<const uint64_t *>(hdr_b + 72);
                const bool w1 = transfer(2ULL, 32u, false, g_ctl.bounce);
                const bool w2 = transfer(1ULL, 1u, false, hdr_p);
                const bool w3 = transfer(backup_ents_lba, 32u, false, g_ctl.bounce);
                const bool w4 = transfer(g_ctl.block_count - 1ULL, 1u, false, hdr_b);
                klog("[RAVYN-SDHCI] Upgraded GPT p5 -> Apple_APFS_ISC! crc=0x%08x writes=%d%d%d%d\n",
                     ent_crc, w1, w2, w3, w4);
            } else {
                klog("[RAVYN-SDHCI] GPT p5 is already Apple_APFS_ISC!\n");
            }
        }
    }

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!g_meta.init("RavynPi5SDHCI", &kpi_gMetaClass_IOBlockStorageDevice, kInstanceSize, mc_alloc)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        klog("[RAVYN-SDHCI] failed to initialize OSMetaClass\n");
        return false;
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    g_vptr = clone_vtable(kpi_vtable_IOBlockStorageDevice, kpi::kVtableSlotsIOBlockStorageDevice);
    g_instance = kpi_IOMallocData(kInstanceSize);
    if (!g_vptr || !g_instance) {
        klog("[RAVYN-SDHCI] failed to allocate vtable/instance\n");
        return false;
    }
    mem_zero(g_instance, kInstanceSize);

    set_vslot(g_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_vptr, kpi::kSlotGetMetaClass, mc_getMetaClass);
    set_vslot(g_vptr, kpi::kSlotBlkDoEjectMedia, blk_doEjectMedia);
    set_vslot(g_vptr, kpi::kSlotBlkDoFormatMedia, blk_doFormatMedia);
    set_vslot(g_vptr, kpi::kSlotBlkDoGetFormatCapacities, blk_doGetFormatCapacities);
    set_vslot(g_vptr, kpi::kSlotBlkDoLockUnlockMedia, blk_doLockUnlockMedia);
    set_vslot(g_vptr, kpi::kSlotBlkDoSynchronizeCache, blk_doSynchronizeCache);
    set_vslot(g_vptr, kpi::kSlotBlkGetVendorString, blk_getVendorString);
    set_vslot(g_vptr, kpi::kSlotBlkGetProductString, blk_getProductString);
    set_vslot(g_vptr, kpi::kSlotBlkGetRevisionString, blk_getRevisionString);
    set_vslot(g_vptr, kpi::kSlotBlkGetAdditionalInfo, blk_getAdditionalInfo);
    set_vslot(g_vptr, kpi::kSlotBlkReportBlockSize, blk_reportBlockSize);
    set_vslot(g_vptr, kpi::kSlotBlkReportEjectability, blk_reportEjectability);
    set_vslot(g_vptr, kpi::kSlotBlkReportLockability, blk_reportLockability);
    set_vslot(g_vptr, kpi::kSlotBlkReportMaxValidBlock, blk_reportMaxValidBlock);
    set_vslot(g_vptr, kpi::kSlotBlkReportMediaState, blk_reportMediaState);
    set_vslot(g_vptr, kpi::kSlotBlkReportPollRequirements, blk_reportPollRequirements);
    set_vslot(g_vptr, kpi::kSlotBlkReportRemovability, blk_reportRemovability);
    set_vslot(g_vptr, kpi::kSlotBlkReportWriteProtection, blk_reportWriteProtection);
    set_vslot(g_vptr, kpi::kSlotBlkGetWriteCacheState, blk_getWriteCacheState);
    set_vslot(g_vptr, kpi::kSlotBlkSetWriteCacheState, blk_setWriteCacheState);
    set_vslot(g_vptr, kpi::kSlotBlkDoAsyncReadWrite, blk_doAsyncReadWrite);
    set_vslot(g_vptr, kpi::kSlotBlkDoSynchronize, blk_doSynchronize);

    kpi_IOBlockStorageDevice_ctor(g_instance, g_meta.as_meta());
    install_vptr(g_instance, g_vptr);
    kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());

    if (!kpi_IOBlockStorageDevice_init(g_instance, nullptr)) {
        klog("[RAVYN-SDHCI] IOBlockStorageDevice::init failed\n");
        return false;
    }

    auto *svc = static_cast<IOService *>(g_instance);
    kpi_IORegistryEntry_setName(svc, "RavynPi5SDHCI", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "RavynPi5SDHCI");
    /* Note: "Protocol Characteristics" in IOKit must be an OSDictionary (never an OSString),
     * otherwise CarbonCore's FSNode_FillIOKitProperties throws -[NSTaggedPointerString objectForKey:]. */

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(svc, resources)) {
        klog("[RAVYN-SDHCI] attach to IOResources failed\n");
        return false;
    }
    kpi_IOService_start(svc, resources);
    kpi_IOService_registerService(svc, 0u);
    klog("[RAVYN-SDHCI] Registered IOBlockStorageDevice -> publishing disk0/APFS!\n");
    return true;
}

bool is_online() noexcept { return g_ctl.online; }

}  // namespace ravyn::sdhci
