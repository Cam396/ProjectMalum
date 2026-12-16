// Clean-room BCM2712 dual-display HDMI driver contract (docs/HDMI_SPEC.md section 6).
//
// Pure freestanding C++20: no kernel, libc, or floating-point dependencies.
// Verified with:
//   clang++ --target=aarch64-none-elf -std=c++20 -ffreestanding -mgeneral-regs-only
//       -Wall -Wextra -Werror
#pragma once

#include <stdint.h>

namespace ravyn::display::hdmi_clean {

// ---------------------------------------------------------------------------
// Constants (HDMI_SPEC.md sections 1-5)
// ---------------------------------------------------------------------------

inline constexpr uint32_t kMaxPorts = 2u;
inline constexpr uint64_t kRefClockHz = 54000000ULL; // 54 MHz reference crystal.
inline constexpr uint64_t kVcoMinHz = 8000000000ULL; // VC6 PLL VCO operating window.
inline constexpr uint64_t kVcoMaxHz = 12000000000ULL;
inline constexpr uint32_t kTmdsMinHz = 25000000u; // BCM2712 HDMI 2.0 TMDS range.
inline constexpr uint32_t kTmdsMaxHz = 600000000u;
inline constexpr uint32_t kHdmi20ScrambleThresholdHz = 340000000u;

inline constexpr uint32_t kScdcI2cAddr = 0x54u; // SCDC 7-bit slave address (0xA8/0xA9 bus bytes).
inline constexpr uint32_t kScdcRegTmdsConfig = 0x20u;
inline constexpr uint32_t kScdcRegScramblerStatus = 0x21u;
inline constexpr uint8_t kScdcScramblingEnable = 0x01u;
inline constexpr uint8_t kScdcTmdsBitClockRatio40 = 0x02u;

inline constexpr uint32_t kPvPixelsPerClock = 2u; // BCM2712 HDMI PixelValve: 2 px/clk.
inline constexpr uint32_t kPvRegControl = 0x00u;
inline constexpr uint32_t kPvRegVControl = 0x04u;
inline constexpr uint32_t kPvRegHorzA = 0x0cu;
inline constexpr uint32_t kPvRegHorzB = 0x10u;
inline constexpr uint32_t kPvRegVertA = 0x14u;
inline constexpr uint32_t kPvRegVertB = 0x18u;

inline constexpr uint32_t kPhyRegRef = 0x1cu;
inline constexpr uint32_t kPhyRegRefExpected = 0x2036u; // 54 MHz ref config (mask 0x23ff).
inline constexpr uint32_t kPhyRegPost = 0x28u;
inline constexpr uint32_t kPhyRegPostDivider = 9u; // [4:0] = 10 - 1 (10-bit TMDS serialization).
inline constexpr uint32_t kPhyRegVco = 0x2cu;
inline constexpr uint32_t kPhyRegVcoEnable = 0x400u; // Bit 10 enables the VCO divider.
inline constexpr uint32_t kPhyRegPllCfg = 0x44u;
inline constexpr uint32_t kPhyRegWordSel = 0x54u;
inline constexpr uint32_t kRmRegControl = 0x00u;
inline constexpr uint32_t kRmRegOffset = 0x18u;
inline constexpr uint32_t kRmRegFormat = 0x1cu;

// ---------------------------------------------------------------------------
// Port descriptors (HDMI_SPEC.md section 2)
// ---------------------------------------------------------------------------

struct PortDesc {
    uint32_t port;
    uint32_t fw_display_id;
    uint64_t hdmi_base;
    uint64_t dvp_base;
    uint64_t phy_base;
    uint64_t rm_base;
    uint64_t packet_base;
    uint64_t csc_base;
    uint64_t pv_base;
    uint64_t ddc_base;
    uint32_t dvp_gate_bit;
};

inline constexpr PortDesc kPortHdmi0 = {0u,
                                        2u,
                                        0x107c701400ull,
                                        0x107c701000ull,
                                        0x107c701d00ull,
                                        0x107c702000ull,
                                        0x107c703800ull,
                                        0x107c700100ull,
                                        0x107c410000ull,
                                        0x107d508200ull,
                                        1u << 3};

inline constexpr PortDesc kPortHdmi1 = {1u,
                                        7u,
                                        0x107c706400ull,
                                        0x107c706000ull,
                                        0x107c706d00ull,
                                        0x107c707000ull,
                                        0x107c708800ull,
                                        0x107c700180ull,
                                        0x107c411000ull,
                                        0x107d508280ull,
                                        1u << 4};

constexpr const PortDesc *port_desc(uint32_t port) noexcept {
    if (port == 0u) {
        return &kPortHdmi0;
    }
    if (port == 1u) {
        return &kPortHdmi1;
    }
    return nullptr;
}

// Firmware display ids are fixed by the BCM2712 framebuffer firmware: HDMI0 = 2, HDMI1 = 7.
constexpr int port_for_fw_display_id(uint32_t fw_display_id) noexcept {
    if (fw_display_id == 2u) {
        return 0;
    }
    if (fw_display_id == 7u) {
        return 1;
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Mode timings & HDMI 2.0 classification (HDMI_SPEC.md section 3)
// ---------------------------------------------------------------------------

struct ModeTiming {
    uint32_t h_active;
    uint32_t h_fp;
    uint32_t h_sync;
    uint32_t h_bp;
    uint32_t v_active;
    uint32_t v_fp;
    uint32_t v_sync;
    uint32_t v_bp;
    uint32_t pixel_clock_hz;
    bool h_pos_sync;
    bool v_pos_sync;
};

// CTA-861-G and VESA CVT-RB2 presets (spec section 3.3). Sync polarity is not pinned by the
// spec; negative-negative is the common CEA/VESA detail-timing default.
inline constexpr ModeTiming kMode1080p60 = {1920u, 88u, 44u,        148u,  1080u, 4u,
                                            5u,    36u, 148500000u, false, false};
inline constexpr ModeTiming kMode1440p60 = {2560u, 48u, 32u,        80u,   1440u, 3u,
                                            5u,    33u, 241500000u, false, false};
inline constexpr ModeTiming kMode1440p144 = {2560u, 48u, 32u,        80u,   1440u, 3u,
                                             5u,    33u, 580000000u, false, false};
inline constexpr ModeTiming kMode4k30 = {3840u, 176u, 88u,        296u,  2160u, 8u,
                                         10u,   72u,  297000000u, false, false};
inline constexpr ModeTiming kMode4k60 = {3840u, 176u, 88u,        296u,  2160u, 8u,
                                         10u,   72u,  594000000u, false, false};

// Horizontal values must be non-zero, divisible by ppc, and (val / ppc) <= 0xffff; vertical
// values must be non-zero and <= 0xffff (spec section 5). pixel_clock_hz must fall inside the
// BCM2712 TMDS window because 8 bpc RGB 4:4:4 gives tmds_char_rate == pixel_clock (spec 3.1).
constexpr bool validate_timing(const ModeTiming &m) noexcept {
    constexpr uint32_t ppc = kPvPixelsPerClock;
    if (m.h_active == 0u || m.h_fp == 0u || m.h_sync == 0u || m.h_bp == 0u) {
        return false;
    }
    if (m.v_active == 0u || m.v_fp == 0u || m.v_sync == 0u || m.v_bp == 0u) {
        return false;
    }
    if (m.h_active % ppc != 0u || m.h_fp % ppc != 0u || m.h_sync % ppc != 0u || m.h_bp % ppc != 0u) {
        return false;
    }
    if (m.h_active > 0xffffu * ppc || m.h_fp > 0xffffu * ppc || m.h_sync > 0xffffu * ppc ||
        m.h_bp > 0xffffu * ppc) {
        return false;
    }
    if (m.v_active > 0xffffu || m.v_fp > 0xffffu || m.v_sync > 0xffffu || m.v_bp > 0xffffu) {
        return false;
    }
    return m.pixel_clock_hz >= kTmdsMinHz && m.pixel_clock_hz <= kTmdsMaxHz;
}

// Refresh in millihertz: floor(pixel_clock_hz * 1000 / (h_total * v_total)) (spec 3.1), so
// 1080p60 yields 60000. Returns 0 for a degenerate all-zero blanking total.
constexpr uint32_t refresh_mhz(const ModeTiming &m) noexcept {
    const uint64_t h_total = (uint64_t)m.h_active + m.h_fp + m.h_sync + m.h_bp;
    const uint64_t v_total = (uint64_t)m.v_active + m.v_fp + m.v_sync + m.v_bp;
    if (h_total == 0u || v_total == 0u) {
        return 0u;
    }
    return (uint32_t)((m.pixel_clock_hz * 1000ull) / (h_total * v_total));
}

constexpr bool needs_hdmi20_scrambling(uint32_t tmds_hz) noexcept {
    return tmds_hz > kHdmi20ScrambleThresholdHz;
}

// SCDC TMDS_CONFIG byte: scrambling enable + 1/40 TMDS bit clock ratio above 340 MHz.
constexpr uint8_t scdc_tmds_config_byte(uint32_t tmds_hz) noexcept {
    return needs_hdmi20_scrambling(tmds_hz)
               ? static_cast<uint8_t>(kScdcScramblingEnable | kScdcTmdsBitClockRatio40)
               : 0u;
}

// ---------------------------------------------------------------------------
// VC6 HDMI TX PHY / PLL & Rate Manager synthesizer (HDMI_SPEC.md section 4)
// ---------------------------------------------------------------------------

struct Vc6PllConfig {
    uint32_t tmds_hz;
    uint64_t vco_hz;
    uint32_t vco_div;
    uint32_t ref_reg;
    uint32_t post_reg;
    uint32_t vco_reg;
    uint32_t rm_offset_reg;
    uint32_t word_sel_reg;
    bool scrambled;
};

constexpr bool compute_vc6_pll(uint32_t tmds_hz, Vc6PllConfig &out) noexcept {
    if (tmds_hz < kTmdsMinHz || tmds_hz > kTmdsMaxHz) {
        return false;
    }
    const uint64_t t10 = (uint64_t)tmds_hz * 10ull;
    // Smallest vco_div keeping VCO inside the window: ceil(kVcoMinHz / (tmds * 10)).
    const uint64_t vco_div = (kVcoMinHz + t10 - 1ull) / t10;
    if (vco_div == 0u || vco_div > 0x3ffull) {
        return false; // 10-bit kPhyRegVco divider field; unreachable inside the TMDS window.
    }
    const uint64_t vco_hz = t10 * vco_div;
    if (vco_hz < kVcoMinHz || vco_hz > kVcoMaxHz) {
        return false;
    }
    out.tmds_hz = tmds_hz;
    out.vco_hz = vco_hz;
    out.vco_div = (uint32_t)vco_div;
    out.ref_reg = kPhyRegRefExpected;
    out.post_reg = kPhyRegPostDivider;
    out.vco_reg = kPhyRegVcoEnable | (uint32_t)vco_div;
    // RM offset register: VCO / (2 * 54 MHz) in unsigned 9.22 fixed point, bit 31 enables
    // offset mode. 12 GHz << 22 stays below 2^64, so uint64_t cannot overflow (spec section 4).
    const uint64_t rm_frac = ((vco_hz << 22) + kRefClockHz) / (2ull * kRefClockHz);
    out.rm_offset_reg = 0x80000000u | static_cast<uint32_t>(rm_frac & 0x7fffffffull);
    out.scrambled = needs_hdmi20_scrambling(tmds_hz);
    out.word_sel_reg = out.scrambled ? 3u : 0u;
    return true;
}

// Inverse of the RM offset equation (spec section 4): tmds = rm * 2 * ref / (vco_div * 10 * 2^22),
// rounded. ref_reg must carry the expected 54 MHz config and post_reg's divider field must be 9;
// otherwise the equation's ref/post assumptions do not hold and 0 is returned as failure.
constexpr uint32_t recover_tmds_hz(uint32_t rm_offset_reg, uint32_t vco_reg, uint32_t ref_reg,
                                   uint32_t post_reg) noexcept {
    if (ref_reg != kPhyRegRefExpected) {
        return 0u;
    }
    if ((post_reg & 0x1fu) != kPhyRegPostDivider) {
        return 0u;
    }
    const uint32_t vco_div = vco_reg & 0x3ffu;
    if (vco_div == 0u) {
        return 0u;
    }
    const uint64_t rm = rm_offset_reg & 0x7fffffffu;
    const uint64_t num = rm * 2ull * kRefClockHz;
    const uint64_t den = (uint64_t)vco_div * 10ull * (1ull << 22);
    return static_cast<uint32_t>((num + den / 2ull) / den);
}

// ---------------------------------------------------------------------------
// PixelValve timing encoder / decoder (HDMI_SPEC.md section 5)
// ---------------------------------------------------------------------------

struct PvTimingRegs {
    uint32_t horza;
    uint32_t horzb;
    uint32_t verta;
    uint32_t vertb;
};

constexpr bool encode_pv_timings(const ModeTiming &m, PvTimingRegs &out,
                                 uint32_t ppc = kPvPixelsPerClock) noexcept {
    if (ppc == 0u) {
        return false;
    }
    if (m.h_active == 0u || m.h_fp == 0u || m.h_sync == 0u || m.h_bp == 0u) {
        return false;
    }
    if (m.h_active % ppc != 0u || m.h_fp % ppc != 0u || m.h_sync % ppc != 0u || m.h_bp % ppc != 0u) {
        return false;
    }
    const uint32_t h_max = 0xffffu * ppc;
    if (m.h_active > h_max || m.h_fp > h_max || m.h_sync > h_max || m.h_bp > h_max) {
        return false;
    }
    if (m.v_active == 0u || m.v_fp == 0u || m.v_sync == 0u || m.v_bp == 0u) {
        return false;
    }
    if (m.v_active > 0xffffu || m.v_fp > 0xffffu || m.v_sync > 0xffffu || m.v_bp > 0xffffu) {
        return false;
    }
    out.horza = ((m.h_bp / ppc) << 16) | (m.h_sync / ppc);
    out.horzb = ((m.h_fp / ppc) << 16) | (m.h_active / ppc);
    out.verta = ((uint32_t)m.v_bp << 16) | m.v_sync;
    out.vertb = ((uint32_t)m.v_fp << 16) | m.v_active;
    return true;
}

// Fills the timing fields from PV_HORZA/HORZB/VERTA/VERTB. pixel_clock_hz and sync polarity are
// not encoded in the PixelValve registers, so they are reported as zero/false.
constexpr bool decode_pv_timings(const PvTimingRegs &regs, ModeTiming &out,
                                 uint32_t ppc = kPvPixelsPerClock) noexcept {
    if (ppc == 0u) {
        return false;
    }
    out.h_bp = (regs.horza >> 16) * ppc;
    out.h_sync = (regs.horza & 0xffffu) * ppc;
    out.h_fp = (regs.horzb >> 16) * ppc;
    out.h_active = (regs.horzb & 0xffffu) * ppc;
    out.v_bp = regs.verta >> 16;
    out.v_sync = regs.verta & 0xffffu;
    out.v_fp = regs.vertb >> 16;
    out.v_active = regs.vertb & 0xffffu;
    out.pixel_clock_hz = 0u;
    out.h_pos_sync = false;
    out.v_pos_sync = false;
    return true;
}

constexpr bool verify_pv_readback(const ModeTiming &expected, const PvTimingRegs &observed,
                                  uint32_t ppc = kPvPixelsPerClock) noexcept {
    PvTimingRegs encoded{};
    if (!encode_pv_timings(expected, encoded, ppc)) {
        return false;
    }
    return encoded.horza == observed.horza && encoded.horzb == observed.horzb &&
           encoded.verta == observed.verta && encoded.vertb == observed.vertb;
}

// ---------------------------------------------------------------------------
// Dual-display route planner (HDMI_SPEC.md section 6.5)
// ---------------------------------------------------------------------------

enum class RouteKind : uint8_t { kNone, kFirmwareOnly, kCleanRoomHardware };

struct OutputPlan {
    bool present;
    uint32_t port;
    uint32_t fw_index;
    uint32_t fw_display_id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t tmds_hz;
    bool hdmi20_scrambling;
    RouteKind route;
};

struct DualDisplayPlan {
    uint32_t active_count;
    OutputPlan outputs[kMaxPorts];
};

constexpr OutputPlan plan_output(uint32_t port, uint32_t fw_index, uint32_t fw_display_id, bool fw_allocated,
                                 uint32_t fw_w, uint32_t fw_h, const ModeTiming &target) noexcept {
    OutputPlan plan{};
    if (port_desc(port) == nullptr) {
        return plan;
    }
    const bool fw_matches = fw_allocated && fw_w == target.h_active && fw_h == target.v_active;
    Vc6PllConfig pll{};
    const bool pll_ok = compute_vc6_pll(target.pixel_clock_hz, pll);
    RouteKind route = RouteKind::kNone;
    if (fw_matches) {
        route = RouteKind::kFirmwareOnly;
    } else if (validate_timing(target) && pll_ok) {
        route = RouteKind::kCleanRoomHardware;
    }
    if (route == RouteKind::kNone) {
        return plan;
    }
    plan.present = true;
    plan.port = port;
    plan.fw_index = fw_index;
    plan.fw_display_id = fw_display_id;
    plan.width = target.h_active;
    plan.height = target.v_active;
    plan.refresh_mhz = refresh_mhz(target);
    plan.tmds_hz = target.pixel_clock_hz;
    plan.hdmi20_scrambling = needs_hdmi20_scrambling(target.pixel_clock_hz);
    plan.route = route;
    return plan;
}

} // namespace ravyn::display::hdmi_clean