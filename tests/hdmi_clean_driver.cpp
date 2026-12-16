// Host unit driver for malum-kext/hdmi_bcm2712_clean.hpp (HDMI_SPEC.md section 6).
// Invoked as `hdmi_clean_driver <case>`; exits 0 when the case passes, 1 on failure, 2 on usage.

#include "hdmi_bcm2712_clean.hpp"

#include <cstdio>
#include <cstring>

namespace {

using namespace ravyn::display::hdmi_clean;

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                      \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (false)

#define CHECK_EQ(actual, expected)                                                                           \
    do {                                                                                                     \
        auto actual_ = (actual);                                                                             \
        auto expected_ = (expected);                                                                         \
        if (!(actual_ == expected_)) {                                                                       \
            std::printf("FAIL %s:%d: %s == %s (got %lld, want %lld)\n", __FILE__, __LINE__, #actual,         \
                        #expected, (long long)actual_, (long long)expected_);                                \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (false)

void case_port_descriptors() {
    static_assert(port_for_fw_display_id(2u) == 0);
    static_assert(port_for_fw_display_id(7u) == 1);
    static_assert(port_for_fw_display_id(0u) == -1);
    static_assert(port_desc(0u)->fw_display_id == 2u);

    // Compare through locals: g++ -Waddress rejects folded address-vs-null static_asserts.
    const PortDesc *p0 = port_desc(0u);
    const PortDesc *p1 = port_desc(1u);
    const PortDesc *p2 = port_desc(2u);
    CHECK(p0 != nullptr);
    CHECK(p1 != nullptr);
    CHECK(p2 == nullptr);

    CHECK_EQ(p0->port, 0u);
    CHECK_EQ(p0->fw_display_id, 2u);
    CHECK_EQ(p0->hdmi_base, 0x107c701400ull);
    CHECK_EQ(p0->dvp_base, 0x107c701000ull);
    CHECK_EQ(p0->phy_base, 0x107c701d00ull);
    CHECK_EQ(p0->rm_base, 0x107c702000ull);
    CHECK_EQ(p0->packet_base, 0x107c703800ull);
    CHECK_EQ(p0->csc_base, 0x107c700100ull);
    CHECK_EQ(p0->pv_base, 0x107c410000ull);
    CHECK_EQ(p0->ddc_base, 0x107d508200ull);
    CHECK_EQ(p0->dvp_gate_bit, 1u << 3);

    CHECK_EQ(p1->port, 1u);
    CHECK_EQ(p1->fw_display_id, 7u);
    CHECK_EQ(p1->hdmi_base, 0x107c706400ull);
    CHECK_EQ(p1->dvp_base, 0x107c706000ull);
    CHECK_EQ(p1->phy_base, 0x107c706d00ull);
    CHECK_EQ(p1->rm_base, 0x107c707000ull);
    CHECK_EQ(p1->packet_base, 0x107c708800ull);
    CHECK_EQ(p1->csc_base, 0x107c700180ull);
    CHECK_EQ(p1->pv_base, 0x107c411000ull);
    CHECK_EQ(p1->ddc_base, 0x107d508280ull);
    CHECK_EQ(p1->dvp_gate_bit, 1u << 4);

    CHECK_EQ(port_for_fw_display_id(2u), 0);
    CHECK_EQ(port_for_fw_display_id(7u), 1);
    CHECK_EQ(port_for_fw_display_id(9u), -1);
}

void case_mode_validation() {
    static_assert(validate_timing(kMode1080p60));
    static_assert(validate_timing(kMode1440p60));
    static_assert(validate_timing(kMode1440p144));
    static_assert(validate_timing(kMode4k30));
    static_assert(validate_timing(kMode4k60));

    CHECK(validate_timing(kMode1080p60));
    CHECK(validate_timing(kMode1440p60));
    CHECK(validate_timing(kMode1440p144));
    CHECK(validate_timing(kMode4k30));
    CHECK(validate_timing(kMode4k60));

    // Horizontal values must be non-zero, divisible by ppc = 2, and <= 0xffff * ppc.
    ModeTiming bad = kMode1080p60;
    bad.h_active = 0u;
    CHECK(!validate_timing(bad));
    bad = kMode1080p60;
    bad.h_sync = 43u; // odd: not divisible by ppc.
    CHECK(!validate_timing(bad));
    bad = kMode1080p60;
    bad.h_active = 0x20000u; // 0x20000 / 2 = 0x10000 > 0xffff.
    CHECK(!validate_timing(bad));

    // Vertical values must be non-zero and <= 0xffff.
    bad = kMode1080p60;
    bad.v_active = 0u;
    CHECK(!validate_timing(bad));
    bad = kMode1080p60;
    bad.v_fp = 0x10000u;
    CHECK(!validate_timing(bad));

    // pixel_clock_hz must fall inside the BCM2712 TMDS window [25 MHz, 600 MHz].
    bad = kMode1080p60;
    bad.pixel_clock_hz = 24999999u;
    CHECK(!validate_timing(bad));
    bad = kMode4k60;
    bad.pixel_clock_hz = 600000001u;
    CHECK(!validate_timing(bad));

    // Refresh is reported in millihertz (spec 3.1 formula).
    CHECK_EQ(refresh_mhz(kMode1080p60), 60000u);
    CHECK_EQ(refresh_mhz(kMode1440p60), 59950u);
    CHECK_EQ(refresh_mhz(kMode1440p144), 143980u);
    CHECK_EQ(refresh_mhz(kMode4k30), 30000u);
    CHECK_EQ(refresh_mhz(kMode4k60), 60000u);
    const ModeTiming zero{};
    CHECK_EQ(refresh_mhz(zero), 0u);
}

void case_hdmi20_scdc() {
    static_assert(kScdcI2cAddr == 0x54u);
    static_assert(scdc_tmds_config_byte(340000001u) == 0x03u);
    static_assert(scdc_tmds_config_byte(340000000u) == 0x00u);

    CHECK_EQ(kScdcRegTmdsConfig, 0x20u);
    CHECK_EQ(kScdcRegScramblerStatus, 0x21u);
    CHECK_EQ(kScdcScramblingEnable, 0x01u);
    CHECK_EQ(kScdcTmdsBitClockRatio40, 0x02u);

    // Threshold is strict: above 340 MHz, never at or below.
    CHECK(!needs_hdmi20_scrambling(0u));
    CHECK(!needs_hdmi20_scrambling(339999999u));
    CHECK(!needs_hdmi20_scrambling(340000000u));
    CHECK(needs_hdmi20_scrambling(340000001u));
    CHECK(needs_hdmi20_scrambling(kTmdsMaxHz));

    CHECK_EQ(scdc_tmds_config_byte(340000000u), 0x00u);
    CHECK_EQ(scdc_tmds_config_byte(340000001u), 0x03u);

    // Preset classification (spec 3.3): only 1440p144 and 4K60 exceed the threshold.
    CHECK(!needs_hdmi20_scrambling(kMode1080p60.pixel_clock_hz));
    CHECK(!needs_hdmi20_scrambling(kMode1440p60.pixel_clock_hz));
    CHECK(!needs_hdmi20_scrambling(kMode4k30.pixel_clock_hz));
    CHECK(needs_hdmi20_scrambling(kMode1440p144.pixel_clock_hz));
    CHECK(needs_hdmi20_scrambling(kMode4k60.pixel_clock_hz));
    CHECK_EQ(scdc_tmds_config_byte(kMode1080p60.pixel_clock_hz), 0x00u);
    CHECK_EQ(scdc_tmds_config_byte(kMode1440p144.pixel_clock_hz), 0x03u);
    CHECK_EQ(scdc_tmds_config_byte(kMode4k60.pixel_clock_hz), 0x03u);
}

struct PllExpect {
    uint32_t tmds_hz;
    uint64_t vco_hz;
    uint32_t vco_div;
    uint32_t word_sel;
    bool scrambled;
};

void case_vc6_pll_synthesis() {
    static const PllExpect expects[] = {
        {148500000u, 8910000000ull, 6u, 0u, false}, // 1080p60 (spec 4 example 1).
        {241500000u, 9660000000ull, 4u, 0u, false}, // 1440p60.
        {580000000u, 11600000000ull, 2u, 3u, true}, // 1440p144 (spec 4 example 3).
        {297000000u, 8910000000ull, 3u, 0u, false}, // 4K30 (spec 4 example 2).
        {594000000u, 11880000000ull, 2u, 3u, true}, // 4K60 (spec 4 example 4).
    };
    for (const PllExpect &e : expects) {
        Vc6PllConfig cfg{};
        CHECK(compute_vc6_pll(e.tmds_hz, cfg));
        CHECK_EQ(cfg.tmds_hz, e.tmds_hz);
        CHECK_EQ(cfg.vco_hz, e.vco_hz);
        CHECK_EQ(cfg.vco_div, e.vco_div);
        CHECK_EQ(cfg.ref_reg, 0x2036u);
        CHECK_EQ(cfg.post_reg, 9u);
        CHECK_EQ(cfg.vco_reg, 0x400u | e.vco_div);
        CHECK_EQ(cfg.word_sel_reg, e.word_sel);
        CHECK_EQ(cfg.scrambled, e.scrambled);
        // RM offset register: bit 31 set; 9.22 fixed-point value = VCO / (2 * 54 MHz).
        CHECK(cfg.rm_offset_reg & 0x80000000u);
        const uint64_t rm_frac = (uint64_t)(cfg.rm_offset_reg & 0x7fffffffu);
        CHECK_EQ(rm_frac, ((e.vco_hz << 22) + 54000000ull) / 108000000ull);
    }

    // Invalid TMDS bounds are rejected; exact window edges synthesize.
    Vc6PllConfig cfg{};
    CHECK(!compute_vc6_pll(24999999u, cfg));
    CHECK(!compute_vc6_pll(600000001u, cfg));
    CHECK(compute_vc6_pll(kTmdsMinHz, cfg));
    CHECK_EQ(cfg.vco_div, 32u);
    CHECK_EQ(cfg.vco_hz, 8000000000ull);
    CHECK(compute_vc6_pll(kTmdsMaxHz, cfg));
    CHECK_EQ(cfg.vco_div, 2u);
    CHECK_EQ(cfg.vco_hz, 12000000000ull);
}

void case_vc6_pll_roundtrip() {
    const uint32_t tmds_rates[] = {148500000u, 241500000u, 580000000u, 297000000u, 594000000u};
    for (uint32_t tmds : tmds_rates) {
        Vc6PllConfig cfg{};
        CHECK(compute_vc6_pll(tmds, cfg));
        const uint32_t recovered = recover_tmds_hz(cfg.rm_offset_reg, cfg.vco_reg, cfg.ref_reg, cfg.post_reg);
        const uint32_t diff = recovered > tmds ? recovered - tmds : tmds - recovered;
        if (diff > 2u) {
            std::printf("FAIL round-trip %u Hz -> %u Hz (off by %u)\n", tmds, recovered, diff);
            ++g_failures;
        }
    }

    // 1080p60 quantizes exactly at the reference resolution.
    Vc6PllConfig cfg{};
    CHECK(compute_vc6_pll(148500000u, cfg));
    CHECK_EQ(recover_tmds_hz(cfg.rm_offset_reg, cfg.vco_reg, cfg.ref_reg, cfg.post_reg), 148500000u);

    // Failure modes: wrong ref config, wrong post divider, zero VCO divider.
    CHECK_EQ(recover_tmds_hz(cfg.rm_offset_reg, cfg.vco_reg, 0x2035u, cfg.post_reg), 0u);
    CHECK_EQ(recover_tmds_hz(cfg.rm_offset_reg, cfg.vco_reg, cfg.ref_reg, 8u), 0u);
    CHECK_EQ(recover_tmds_hz(cfg.rm_offset_reg, 0x400u, cfg.ref_reg, cfg.post_reg), 0u);
}

void case_pixelvalve() {
    static_assert(kPvPixelsPerClock == 2u);
    static_assert(kPvRegHorzA == 0x0cu && kPvRegHorzB == 0x10u);
    static_assert(kPvRegVertA == 0x14u && kPvRegVertB == 0x18u);

    PvTimingRegs regs{};
    CHECK(encode_pv_timings(kMode1080p60, regs));
    // PV_HORZA: [31:16] = h_bp/ppc = 74, [15:0] = h_sync/ppc = 22.
    CHECK_EQ(regs.horza, (74u << 16) | 22u);
    // PV_HORZB: [31:16] = h_fp/ppc = 44, [15:0] = h_active/ppc = 960.
    CHECK_EQ(regs.horzb, (44u << 16) | 960u);
    // PV_VERTA: [31:16] = v_bp = 36, [15:0] = v_sync = 5.
    CHECK_EQ(regs.verta, (36u << 16) | 5u);
    // PV_VERTB: [31:16] = v_fp = 4, [15:0] = v_active = 1080.
    CHECK_EQ(regs.vertb, (4u << 16) | 1080u);

    ModeTiming decoded{};
    CHECK(decode_pv_timings(regs, decoded));
    CHECK_EQ(decoded.h_active, 1920u);
    CHECK_EQ(decoded.h_fp, 88u);
    CHECK_EQ(decoded.h_sync, 44u);
    CHECK_EQ(decoded.h_bp, 148u);
    CHECK_EQ(decoded.v_active, 1080u);
    CHECK_EQ(decoded.v_fp, 4u);
    CHECK_EQ(decoded.v_sync, 5u);
    CHECK_EQ(decoded.v_bp, 36u);
    CHECK_EQ(decoded.pixel_clock_hz, 0u); // Not encoded in PV registers.

    // Mode-set readback verification against hardware-shaped registers.
    CHECK(verify_pv_readback(kMode1080p60, regs));
    PvTimingRegs wrong = regs;
    wrong.horzb ^= 1u;
    CHECK(!verify_pv_readback(kMode1080p60, wrong));

    // Encode rejects invalid horizontals (odd, zero, oversized), invalid verticals, and ppc == 0.
    ModeTiming bad = kMode1080p60;
    bad.h_sync = 43u;
    CHECK(!encode_pv_timings(bad, regs));
    bad = kMode1080p60;
    bad.h_active = 0u;
    CHECK(!encode_pv_timings(bad, regs));
    bad = kMode1080p60;
    bad.h_fp = 0x20000u;
    CHECK(!encode_pv_timings(bad, regs));
    bad = kMode1080p60;
    bad.v_sync = 0u;
    CHECK(!encode_pv_timings(bad, regs));
    CHECK(!encode_pv_timings(kMode1080p60, regs, 0u));
    CHECK(!decode_pv_timings(regs, decoded, 0u));

    // Custom pixels-per-clock scales the horizontal divider fields.
    PvTimingRegs regs4{};
    CHECK(encode_pv_timings(kMode4k60, regs4, 4u));
    CHECK_EQ(regs4.horzb & 0xffffu, 3840u / 4u);
    ModeTiming decoded4{};
    CHECK(decode_pv_timings(regs4, decoded4, 4u));
    CHECK_EQ(decoded4.h_active, 3840u);
    CHECK(!verify_pv_readback(kMode4k60, regs4, 2u)); // ppc mismatch must fail.

    // Every preset encodes, verifies, and round-trips at the default ppc.
    const ModeTiming presets[] = {kMode1080p60, kMode1440p60, kMode1440p144, kMode4k30, kMode4k60};
    for (const ModeTiming &m : presets) {
        PvTimingRegs r{};
        CHECK(encode_pv_timings(m, r));
        CHECK(verify_pv_readback(m, r));
        ModeTiming d{};
        CHECK(decode_pv_timings(r, d));
        CHECK_EQ(d.h_active, m.h_active);
        CHECK_EQ(d.h_fp, m.h_fp);
        CHECK_EQ(d.h_sync, m.h_sync);
        CHECK_EQ(d.h_bp, m.h_bp);
        CHECK_EQ(d.v_active, m.v_active);
        CHECK_EQ(d.v_fp, m.v_fp);
        CHECK_EQ(d.v_sync, m.v_sync);
        CHECK_EQ(d.v_bp, m.v_bp);
    }
}

void case_dual_display() {
    static_assert(kMaxPorts == 2u);

    // HDMI0 (port 0, fw display id 2): firmware already allocated at the target size.
    OutputPlan fw_plan = plan_output(0u, 0u, 2u, true, 3840u, 2160u, kMode4k60);
    CHECK(fw_plan.present);
    CHECK_EQ(fw_plan.port, 0u);
    CHECK_EQ(fw_plan.fw_index, 0u);
    CHECK_EQ(fw_plan.fw_display_id, 2u);
    CHECK_EQ(fw_plan.width, 3840u);
    CHECK_EQ(fw_plan.height, 2160u);
    CHECK_EQ(fw_plan.refresh_mhz, 60000u);
    CHECK_EQ(fw_plan.tmds_hz, 594000000u);
    CHECK(fw_plan.hdmi20_scrambling);
    CHECK(fw_plan.route == RouteKind::kFirmwareOnly);

    // HDMI1 (port 1, fw display id 7): firmware allocated a different size -> clean-room HW path.
    OutputPlan hw_plan = plan_output(1u, 1u, 7u, true, 1920u, 1080u, kMode1440p144);
    CHECK(hw_plan.present);
    CHECK(hw_plan.route == RouteKind::kCleanRoomHardware);
    CHECK_EQ(hw_plan.port, 1u);
    CHECK_EQ(hw_plan.fw_display_id, 7u);
    CHECK_EQ(hw_plan.tmds_hz, 580000000u);
    CHECK(hw_plan.hdmi20_scrambling);
    CHECK_EQ(hw_plan.refresh_mhz, 143980u);

    // Non-HDMI 2.0 mode via clean-room hardware: no scrambling.
    OutputPlan sd_plan = plan_output(0u, 0u, 2u, false, 0u, 0u, kMode1080p60);
    CHECK(sd_plan.present);
    CHECK(sd_plan.route == RouteKind::kCleanRoomHardware);
    CHECK(!sd_plan.hdmi20_scrambling);
    CHECK_EQ(sd_plan.tmds_hz, 148500000u);

    // Invalid target (TMDS above 600 MHz) with no firmware match -> no route.
    ModeTiming too_fast = kMode4k60;
    too_fast.pixel_clock_hz = 700000000u;
    OutputPlan none_plan = plan_output(0u, 0u, 2u, false, 0u, 0u, too_fast);
    CHECK(!none_plan.present);
    CHECK(none_plan.route == RouteKind::kNone);
    CHECK_EQ(none_plan.tmds_hz, 0u);
    CHECK_EQ(none_plan.width, 0u);

    // Unknown port -> no route even when firmware matches.
    OutputPlan bad_port = plan_output(2u, 0u, 2u, true, 3840u, 2160u, kMode4k60);
    CHECK(!bad_port.present);
    CHECK(bad_port.route == RouteKind::kNone);

    // DualDisplayPlan aggregation: both ports present, active_count = 2.
    DualDisplayPlan dual{};
    dual.outputs[0] = plan_output(0u, 0u, 2u, true, 1920u, 1080u, kMode1080p60);
    dual.outputs[1] = plan_output(1u, 1u, 7u, false, 0u, 0u, kMode4k60);
    uint32_t count = 0;
    if (dual.outputs[0].present) {
        ++count;
    }
    if (dual.outputs[1].present) {
        ++count;
    }
    CHECK_EQ(count, 2u);
    CHECK(dual.outputs[0].route == RouteKind::kFirmwareOnly);
    CHECK(dual.outputs[1].route == RouteKind::kCleanRoomHardware);
    dual.active_count = count;
    CHECK_EQ(dual.active_count, 2u);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::printf("usage: hdmi_clean_driver <case>\n");
        return 2;
    }
    struct Entry {
        const char *name;
        void (*fn)();
    };
    static const Entry entries[] = {
        {"port_descriptors", case_port_descriptors},
        {"mode_validation", case_mode_validation},
        {"hdmi20_scdc", case_hdmi20_scdc},
        {"vc6_pll_synthesis", case_vc6_pll_synthesis},
        {"vc6_pll_roundtrip", case_vc6_pll_roundtrip},
        {"pixelvalve", case_pixelvalve},
        {"dual_display", case_dual_display},
    };
    for (const Entry &e : entries) {
        if (std::strcmp(argv[1], e.name) == 0) {
            e.fn();
            if (g_failures != 0) {
                std::printf("%s: %d failure(s)\n", e.name, g_failures);
                return 1;
            }
            std::printf("%s: ok\n", e.name);
            return 0;
        }
    }
    std::printf("unknown case: %s\n", argv[1]);
    return 2;
}