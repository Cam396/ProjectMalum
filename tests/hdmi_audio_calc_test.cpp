// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* Host unit tests for src/hdmi_audio_calc.hpp: every test vector of spec section 16.
 * Plain C++20 with main(); only <cstdio>, <cstdint> and <cstring>. */

#include <stdint.h>

#include <cstdio>
#include <cstring>

#include "hdmi_audio_calc.hpp"

/* The test bodies below sit in an anonymous namespace at global scope, while the
 * headers nest their names one or two levels deep (malum::hdmi_audio::calc,
 * malum::firmware). File-scope aliases make the unqualified `calc::` /
 * `firmware::` references inside resolve without re-indenting the whole file. */
namespace calc = malum::hdmi_audio::calc;
namespace firmware = malum::firmware;

namespace {

int g_checks = 0;
int g_failures = 0;

void u64_hex(uint64_t v, char *out) {
    static const char digits[] = "0123456789abcdef";
    char tmp[17];
    int n = 0;
    do {
        tmp[n++] = digits[v & 15u];
        v >>= 4;
    } while (v);
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < n; ++i)
        out[2 + i] = tmp[n - 1 - i];
    out[2 + n] = '\0';
}

void report(const char *name, uint64_t expected, uint64_t actual) {
    ++g_checks;
    if (expected != actual) {
        ++g_failures;
        char e[24], a[24];
        u64_hex(expected, e);
        u64_hex(actual, a);
        std::printf("FAIL %s: expected %s, actual %s\n", name, e, a);
    }
}

void report_bool(const char *name, bool expected, bool actual) {
    report(name, expected ? 1u : 0u, actual ? 1u : 0u);
}

void report_ptr(const char *name, const void *expected, const void *actual) {
    ++g_checks;
    if (expected != actual) {
        ++g_failures;
        std::printf("FAIL %s: expected %p, actual %p\n", name, expected, actual);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.1: rate table and MAI divider vectors.                       */
/* ------------------------------------------------------------------ */

void test_rate_table() {
    struct expected_row {
        uint32_t hz;
        uint8_t cta_bit;
        uint8_t mai;
        uint8_t iec;
        uint32_t n;
        uint32_t smp;
    };
    const expected_row rows[7] = {
        {32000u, 0u, 7u, 0x3u, 4096u, 0x000D2F00u},    {44100u, 1u, 8u, 0x0u, 6272u, 0x01D4C030u},
        {48000u, 2u, 9u, 0x2u, 6144u, 0x0008CA00u},    {88200u, 3u, 11u, 0x8u, 12544u, 0x00EA6030u},
        {96000u, 4u, 12u, 0xAu, 12288u, 0x00046500u},  {176400u, 5u, 14u, 0xCu, 25088u, 0x00753030u},
        {192000u, 6u, 15u, 0xEu, 24576u, 0x00046501u},
    };
    char name[64];
    for (size_t i = 0; i < 7u; ++i) {
        const expected_row &er = rows[i];
        std::snprintf(name, sizeof(name), "16.1 rate table hz=%u", er.hz);
        const calc::rate_info *ri = calc::find_rate(er.hz);
        report_bool(name, ri != nullptr, true); /* non-null presence */
        if (!ri) continue;
        std::snprintf(name, sizeof(name), "16.1 cta_bit %u Hz", er.hz);
        report(name, er.cta_bit, ri->cta_bit);
        std::snprintf(name, sizeof(name), "16.1 mai_rate_code %u Hz", er.hz);
        report(name, er.mai, ri->mai_rate_code);
        std::snprintf(name, sizeof(name), "16.1 iec_fs_code %u Hz", er.hz);
        report(name, er.iec, ri->iec_fs_code);
        std::snprintf(name, sizeof(name), "16.1 hdmi_n %u Hz", er.hz);
        report(name, er.n, ri->hdmi_n);
        std::snprintf(name, sizeof(name), "16.1 table smp %u Hz", er.hz);
        report(name, er.smp, ri->smp_value);
        std::snprintf(name, sizeof(name), "16.1 formula smp %u Hz", er.hz);
        report(name, er.smp, calc::smp_register_value(er.hz));
    }
    /* Unknown rates have no row and no formula value. */
    report_ptr("16.1 find_rate(48001)", nullptr, calc::find_rate(48001u));
    report("16.1 smp_register_value(48001)", 0u, calc::smp_register_value(48001u));

    /* Default selection from bitmask (spec 12.1 step 5). */
    report("16.1 preferred_rate(0x7F) == 48000", 48000u, calc::preferred_rate(0x7Fu));
    const uint32_t pick_03 = calc::preferred_rate(0x03u);
    report_bool("16.1 preferred_rate(0x03) in {32000,44100}", pick_03 == 32000u || pick_03 == 44100u, true);
    report("16.1 preferred_rate(0x01) == 32000", 32000u, calc::preferred_rate(0x01u));
    report("16.1 preferred_rate(0x00) == 0", 0u, calc::preferred_rate(0x00u));
    report("16.1 rate_in_mask(0x04, 48000)", 1u, calc::rate_in_mask(0x04u, 48000u) ? 1u : 0u);
    report("16.1 rate_in_mask(0x04, 96000)", 0u, calc::rate_in_mask(0x04u, 96000u) ? 1u : 0u);
}

/* ------------------------------------------------------------------ */
/* Spec 4.1 / 5.2: MAI register window addressing and the HDMI_MAI_FMT */
/* word (the two pure parts the round-6 hardware fix depends on).      */
/* ------------------------------------------------------------------ */

void test_mai_window() {
    char name[80];
    /* Spec 4.1: the shared HD / MAI block base, the per-port window offsets and the
     * 0x14-byte window size. */
    constexpr uint64_t kBase = 0x107C720000ULL;
    const uint64_t windows[2] = {0x10ULL, 0x30ULL};
    /* Spec 5.2: the five HDMI_MAI_* register offsets, all relative to the port window. */
    const uint32_t regs[5] = {0x00u, 0x04u, 0x08u, 0x0Cu, 0x10u}; /* CTL, THR, FMT, DATA, SMP */

    for (uint32_t port = 0; port < 2u; ++port) {
        const uint64_t window_base = kBase + windows[port];
        for (size_t r = 0; r < 5u; ++r) {
            const uint64_t addr = calc::mai_reg_addr(port, regs[r]);
            std::snprintf(name, sizeof(name), "4.1/5.2 port %u reg 0x%02x address", port, regs[r]);
            report(name, window_base + regs[r], addr);
            std::snprintf(name, sizeof(name), "4.1/5.2 port %u reg 0x%02x in window", port, regs[r]);
            report_bool(name, addr >= window_base && addr + 4u <= window_base + calc::kMaiWindowSize, true);
        }
        /* Spec 5.2 DATA row: the HDMI_MAI_DATA address — the DMA destination FIFO port —
         * already includes the window: 0x10_7C72_001C for HDMI0, 0x10_7C72_003C for HDMI1. */
        std::snprintf(name, sizeof(name), "5.2 DATA fifo address port %u", port);
        report(name, (port == 0u) ? 0x107C72001CULL : 0x107C72003CULL, calc::mai_reg_addr(port, 0x0Cu));
    }
    /* port >= 2 has no MAI window. */
    report("4.1 port 2 has no MAI window", 0ULL, calc::mai_reg_addr(2u, 0x00u));

    /* Spec 5.2 / 6.4: the HDMI_MAI_FMT word for every supported rate: AUDIO_FORMAT = 2
     * (LPCM) in [23:16], the 6.4 MAI rate code in [15:8], nothing else set. */
    for (size_t r = 0; r < calc::kRateCount; ++r) {
        const uint32_t fmt = calc::fmt_register_value(calc::kRates[r].hz);
        std::snprintf(name, sizeof(name), "5.2 FMT %u Hz AUDIO_FORMAT", calc::kRates[r].hz);
        report(name, 2u, (fmt >> 16) & 0xFFu);
        std::snprintf(name, sizeof(name), "5.2/6.4 FMT %u Hz SAMPLE_RATE", calc::kRates[r].hz);
        report(name, calc::kRates[r].mai_rate_code, (fmt >> 8) & 0xFFu);
        std::snprintf(name, sizeof(name), "5.2 FMT %u Hz exact word", calc::kRates[r].hz);
        report(name, (2u << 16) | (static_cast<uint32_t>(calc::kRates[r].mai_rate_code) << 8), fmt);
    }
    report("5.2 FMT unknown rate", 0u, calc::fmt_register_value(48001u));
}

/* ------------------------------------------------------------------ */
/* Spec 16.2: ACR N and CTS vectors.                                    */
/* ------------------------------------------------------------------ */

void test_acr_cts() {
    const uint64_t tmds[6] = {25200000ULL,  74250000ULL,  148500000ULL,
                              297000000ULL, 594000000ULL, 148351648ULL};
    const uint64_t expected[6][7] = {
        {25200u, 28000u, 25200u, 28000u, 25200u, 28000u, 25200u},
        {74250u, 82500u, 74250u, 82500u, 74250u, 82500u, 74250u},
        {148500u, 165000u, 148500u, 165000u, 148500u, 165000u, 148500u},
        {297000u, 330000u, 297000u, 330000u, 297000u, 330000u, 297000u},
        {594000u, 660000u, 594000u, 660000u, 594000u, 660000u, 594000u},
        {148352u, 164835u, 148352u, 164835u, 148352u, 164835u, 148352u},
    };
    char name[80];
    for (size_t t = 0; t < 6u; ++t) {
        for (size_t r = 0; r < 7u; ++r) {
            std::snprintf(name, sizeof(name), "16.2 CTS tmds=%llu fs=%u",
                          static_cast<unsigned long long>(tmds[t]), calc::kRates[r].hz);
            report(name, expected[t][r], calc::acr_cts(tmds[t], calc::kRates[r].hz, calc::kRates[r].hdmi_n));
        }
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.3: TMDS recovery from PHY/RM readback.                       */
/* ------------------------------------------------------------------ */

void test_tmds_recovery() {
    constexpr uint32_t kRefOk = 0x00002036u;  /* REFCLK_SEL_CMOS=1, REFFRQ=54 */
    constexpr uint32_t kKdivOk = 0x00000009u; /* BYPASS_EN=0, CLK0_SEL=2, KDIV=1 */

    struct valid_case {
        const char *name;
        uint32_t rm_offset;
        uint32_t vcoclk;
        uint64_t vco_hz;
        uint64_t tmds_hz;
    };
    const valid_case valid[5] = {
        {"480p", 0x95000000u, 0x00000424u, 9072000000ULL, 25200000ULL},
        {"720p60", 0x94A00000u, 0x0000040Cu, 8910000000ULL, 74250000ULL},
        {"1080p60", 0x94A00000u, 0x00000406u, 8910000000ULL, 148500000ULL},
        {"4K30", 0x94A00000u, 0x00000403u, 8910000000ULL, 297000000ULL},
        {"4K60", 0x9B800000u, 0x00000402u, 11880000000ULL, 594000000ULL},
    };
    char name[80];
    for (size_t i = 0; i < 5u; ++i) {
        const calc::phy_rm_readback rb = {kRefOk, kKdivOk, valid[i].vcoclk, valid[i].rm_offset};
        std::snprintf(name, sizeof(name), "16.3 %s VCO", valid[i].name);
        report(name, valid[i].vco_hz, calc::recover_vco_hz(rb));
        std::snprintf(name, sizeof(name), "16.3 %s TMDS", valid[i].name);
        report(name, valid[i].tmds_hz, calc::recover_tmds_hz(rb));
    }

    /* Invalid readback cases: all must return 0. */
    struct invalid_case {
        const char *name;
        uint32_t refclk;
        uint32_t post_kdiv;
        uint32_t vcoclk;
        uint32_t rm_offset;
    };
    const invalid_case invalid[9] = {
        {"OFFSET_ONLY==0", kRefOk, kKdivOk, 0x00000406u, 0x14A00000u},
        {"VCODIV_EN==0", kRefOk, kKdivOk, 0x00000006u, 0x94A00000u},
        {"VCODIV==0", kRefOk, kKdivOk, 0x00000400u, 0x94A00000u},
        {"BYPASS_EN==1", kRefOk, 0x00000019u, 0x00000406u, 0x94A00000u},
        {"KDIV!=1", kRefOk, 0x00000008u, 0x00000406u, 0x94A00000u},
        {"REFCLK_SEL_CMOS==0", 0x00000036u, kKdivOk, 0x00000406u, 0x94A00000u},
        {"REFFRQ!=54", 0x00002037u, kKdivOk, 0x00000406u, 0x94A00000u},
        {"VCO<8GHz", kRefOk, kKdivOk, 0x00000406u, 0x92000000u},
        {"VCO>12GHz", kRefOk, kKdivOk, 0x00000406u, 0x9C000000u},
    };
    for (size_t i = 0; i < 9u; ++i) {
        const calc::phy_rm_readback rb = {invalid[i].refclk, invalid[i].post_kdiv, invalid[i].vcoclk,
                                          invalid[i].rm_offset};
        std::snprintf(name, sizeof(name), "16.3 invalid %s", invalid[i].name);
        report(name, 0u, calc::recover_tmds_hz(rb));
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.4: IEC 60958 subframe and channel-status vectors.            */
/* ------------------------------------------------------------------ */

void test_subframes() {
    struct vec {
        int16_t sample;
        uint32_t frame;
        uint32_t channel;
        uint32_t hz; /* picks the IEC fs code */
        uint32_t expected;
    };
    const vec vectors[7] = {
        {0, 0u, 0u, 48000u, 0x00000008u},       {0, 2u, 0u, 48000u, 0xC0000002u},
        {23100, 0u, 0u, 48000u, 0x05A3C008u},   {-1, 1u, 1u, 48000u, 0x0FFFF004u},
        {1, 25u, 0u, 48000u, 0x40001002u},      {-32768, 33u, 1u, 44100u, 0x48000004u},
        {32767, 192u, 0u, 96000u, 0x87FFF008u},
    };
    char name[80];
    for (size_t i = 0; i < 7u; ++i) {
        const calc::rate_info *ri = calc::find_rate(vectors[i].hz);
        std::snprintf(name, sizeof(name), "16.4 subframe sample=%d frame=%u ch=%u hz=%u", vectors[i].sample,
                      vectors[i].frame, vectors[i].channel, vectors[i].hz);
        report(name, vectors[i].expected,
               calc::subframe_word(vectors[i].sample, vectors[i].frame, vectors[i].channel,
                                   ri ? ri->iec_fs_code : 0u));
    }

    /* Even parity (bits [31:4]) across all 192 frames x 2 channels for varied samples. */
    const int16_t samples[8] = {0, 1, -1, 23100, -32768, 32767, 23100, -12345};
    for (size_t s = 0; s < 8u; ++s) {
        for (uint32_t frame = 0; frame < 192u; ++frame) {
            for (uint32_t ch = 0; ch < 2u; ++ch) {
                const uint32_t w = calc::subframe_word(samples[s], frame, ch, 0x2u);
                const uint32_t ones = __builtin_popcount(w >> 4);
                std::snprintf(name, sizeof(name), "16.4 parity s=%d f=%u c=%u", samples[s], frame, ch);
                report_bool(name, (ones & 1u) == 0u, true);
                const uint32_t preamble = calc::subframe_word(samples[s], frame, ch, 0x2u) & 0xFu;
                const uint32_t want_preamble = (ch != 0u) ? 0x4u : ((frame % 192u) == 0u ? 0x8u : 0x2u);
                std::snprintf(name, sizeof(name), "16.4 preamble s=%d f=%u c=%u", samples[s], frame, ch);
                report(name, want_preamble, preamble);
                std::snprintf(name, sizeof(name), "16.4 payload s=%d f=%u c=%u", samples[s], frame, ch);
                report(name, static_cast<uint16_t>(samples[s]), (w >> 12) & 0xFFFFu);
                std::snprintf(name, sizeof(name), "16.4 V/U bits s=%d f=%u c=%u", samples[s], frame, ch);
                report(name, 0u, (w >> 28) & 0x3u);
            }
        }
    }

    /* Channel-status byte 3 bits across frames 24-27 for all 7 rates. */
    for (size_t r = 0; r < calc::kRateCount; ++r) {
        for (uint32_t frame = 24u; frame < 28u; ++frame) {
            const uint32_t c = calc::subframe_c_bit(frame, calc::kRates[r].iec_fs_code);
            std::snprintf(name, sizeof(name), "16.4 cs byte3 frame=%u rate=%u", frame, calc::kRates[r].hz);
            report(name, (calc::kRates[r].iec_fs_code >> (frame % 8u)) & 1u, c);
        }
        /* Full channel-status block shape (spec 10.3). */
        const uint8_t b0 = calc::channel_status_byte(0u, calc::kRates[r].iec_fs_code);
        const uint8_t b1 = calc::channel_status_byte(8u, calc::kRates[r].iec_fs_code);
        const uint8_t b2 = calc::channel_status_byte(16u, calc::kRates[r].iec_fs_code);
        const uint8_t b4 = calc::channel_status_byte(32u, calc::kRates[r].iec_fs_code);
        const uint8_t b5 = calc::channel_status_byte(40u, calc::kRates[r].iec_fs_code);
        std::snprintf(name, sizeof(name), "16.4 cs byte0 rate=%u", calc::kRates[r].hz);
        report(name, 0x04u, b0);
        std::snprintf(name, sizeof(name), "16.4 cs byte1 rate=%u", calc::kRates[r].hz);
        report(name, 0u, b1);
        std::snprintf(name, sizeof(name), "16.4 cs byte2 rate=%u", calc::kRates[r].hz);
        report(name, 0u, b2);
        std::snprintf(name, sizeof(name), "16.4 cs byte3 rate=%u", calc::kRates[r].hz);
        report(name, calc::kRates[r].iec_fs_code,
               calc::channel_status_byte(24u, calc::kRates[r].iec_fs_code));
        std::snprintf(name, sizeof(name), "16.4 cs byte4 rate=%u", calc::kRates[r].hz);
        report(name, 0x02u, b4);
        std::snprintf(name, sizeof(name), "16.4 cs byte5 rate=%u", calc::kRates[r].hz);
        report(name, 0u, b5);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.5: Audio InfoFrame bytes and packed Packet RAM words.        */
/* ------------------------------------------------------------------ */

void test_infoframe() {
    uint8_t bytes[14];
    calc::audio_infoframe_bytes(bytes);
    const uint8_t want[14] = {0x84u, 0x01u, 0x0Au, 0x70u, 0x01u, 0x00u, 0x00u,
                              0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    char name[80];
    for (size_t i = 0; i < 14u; ++i) {
        std::snprintf(name, sizeof(name), "16.5 infoframe byte %zu", i);
        report(name, want[i], bytes[i]);
    }
    uint32_t sum = 0;
    for (size_t i = 0; i < 14u; ++i)
        sum += bytes[i];
    report("16.5 infoframe checksum sum mod 256", 0u, sum & 0xFFu);

    uint32_t words[9];
    calc::infoframe_packet_words(words);
    report("16.5 word 0", 0x000A0184u, words[0]);
    report("16.5 word 1", 0x00000170u, words[1]);
    for (size_t i = 2; i < 9u; ++i) {
        std::snprintf(name, sizeof(name), "16.5 word %zu", i);
        report(name, 0u, words[i]);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.6: EDID CTA-861 SAD parsing.                                 */
/* ------------------------------------------------------------------ */

/* Fill a 128-byte base block: EDID header, `ext_count` in byte 126, and a checksum over
 * all 128 bytes. Spec 12.1 step 3 sums bytes 0..127 (byte 126 included) and step 4 reads
 * the extension count from byte 126 — so the count must be written *before* the checksum
 * is computed, never patched in afterwards. */
void fill_base_block(uint8_t *b, uint8_t ext_count, bool corrupt_header, bool corrupt_checksum) {
    for (size_t i = 0; i < 128u; ++i)
        b[i] = 0u;
    const uint8_t hdr[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (size_t i = 0; i < 8u; ++i)
        b[i] = hdr[i];
    b[126] = ext_count;
    if (corrupt_header) b[4] = 0x00u;
    uint32_t sum = 0u;
    for (size_t i = 0; i < 128u; ++i)
        sum += b[i];
    uint8_t cs = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
    if (corrupt_checksum) cs = static_cast<uint8_t>(cs ^ 0xFFu);
    b[127] = cs;
}

void fill_cta_block(uint8_t *b, uint8_t flags, uint8_t dtd_off, const uint8_t *dbc, size_t dbc_len,
                    bool corrupt_checksum) {
    for (size_t i = 0; i < 128u; ++i)
        b[i] = 0u;
    b[0] = 0x02u;
    b[2] = dtd_off;
    b[3] = flags;
    for (size_t i = 0; i < dbc_len; ++i)
        b[4u + i] = dbc[i];
    uint32_t sum = 0u;
    for (size_t i = 0; i < 127u; ++i)
        sum += b[i];
    uint8_t cs = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
    if (corrupt_checksum) cs = static_cast<uint8_t>(cs ^ 0xFFu);
    b[127] = cs;
}

void make_edid(uint8_t *out, const uint8_t *cta_block) {
    fill_base_block(out, 1u, false, false); /* one extension block (spec 12.1 step 4) */
    if (cta_block) std::memcpy(out + 128u, cta_block, 128u);
}

void test_edid_parsing() {
    uint8_t edid[256];
    uint8_t cta[128];
    char name[80];

    /* 1. Basic Audio only: flags 0x40, empty DTD data block collection. */
    fill_cta_block(cta, 0x40u, 4u, nullptr, 0u, false);
    make_edid(edid, cta);
    report("16.6 basic audio only", 0x07u, calc::parse_edid_lpcm_rates(edid, 256u));

    /* 2. Audio Data Block LPCM 2-ch 16-bit: header 0x23, SAD (0x09, 0x55, 0x01). */
    const uint8_t dbc2[4] = {0x23u, 0x09u, 0x55u, 0x01u};
    fill_cta_block(cta, 0x00u, 8u, dbc2, sizeof(dbc2), false);
    make_edid(edid, cta);
    report("16.6 LPCM 2-ch 16-bit SAD", 0x55u, calc::parse_edid_lpcm_rates(edid, 256u));

    /* 3. Filtering non-16-bit and non-LPCM: header 0x26, SADs (09 7F 06) and (11 7F 01). */
    const uint8_t dbc3[7] = {0x26u, 0x09u, 0x7Fu, 0x06u, 0x11u, 0x7Fu, 0x01u};
    fill_cta_block(cta, 0x00u, 11u, dbc3, sizeof(dbc3), false);
    make_edid(edid, cta);
    report("16.6 filtered SADs", 0x00u, calc::parse_edid_lpcm_rates(edid, 256u));

    /* 4. Mono LPCM ignored: SAD (08 7F 01). */
    const uint8_t dbc4[4] = {0x23u, 0x08u, 0x7Fu, 0x01u};
    fill_cta_block(cta, 0x00u, 8u, dbc4, sizeof(dbc4), false);
    make_edid(edid, cta);
    report("16.6 mono ignored", 0x00u, calc::parse_edid_lpcm_rates(edid, 256u));

    /* 5. Rejection cases. */
    report("16.6 nullptr edid", 0u, calc::parse_edid_lpcm_rates(nullptr, 256u));
    fill_base_block(edid, 0u, false, false);
    report("16.6 length 128", 0u, calc::parse_edid_lpcm_rates(edid, 128u));
    fill_base_block(edid, 0u, true, false);
    report("16.6 corrupt base header", 0u, calc::parse_edid_lpcm_rates(edid, 128u));
    fill_base_block(edid, 0u, false, true);
    report("16.6 bad base checksum", 0u, calc::parse_edid_lpcm_rates(edid, 128u));
    fill_cta_block(cta, 0x40u, 4u, nullptr, 0u, true);
    make_edid(edid, cta);
    std::snprintf(name, sizeof(name), "16.6 bad CTA extension checksum");
    report(name, 0u, calc::parse_edid_lpcm_rates(edid, 256u));
}

/* ------------------------------------------------------------------ */
/* Spec 16.7: float32-to-int16 conversion edge cases.                   */
/* ------------------------------------------------------------------ */

void test_float_conversion() {
    struct vec {
        const char *name;
        uint32_t bits;
        int16_t expected;
    };
    const vec vectors[16] = {
        {"+0.0f", 0x00000000u, 0},      {"-0.0f", 0x80000000u, 0},      {"+2^-16", 0x37800000u, 0},
        {"+2^-15", 0x38000000u, 1},     {"-2^-15", 0xB8000000u, -1},    {"+0.5f", 0x3F000000u, 16384},
        {"-0.5f", 0xBF000000u, -16384}, {"+0.75f", 0x3F400000u, 24576}, {"-0.75f", 0xBF400000u, -24576},
        {"+1.0f", 0x3F800000u, 32767},  {"-1.0f", 0xBF800000u, -32768}, {"+1.5f", 0x3FC00000u, 32767},
        {"-1.5f", 0xBFC00000u, -32768}, {"quiet NaN", 0x7FC00000u, 0},  {"signaling NaN", 0x7F800001u, 0},
        {"+Inf", 0x7F800000u, 32767},
    };
    char name[80];
    for (size_t i = 0; i < 16u; ++i) {
        std::snprintf(name, sizeof(name), "16.7 %s", vectors[i].name);
        ++g_checks;
        const int16_t actual = calc::float_bits_to_int16(vectors[i].bits);
        if (actual != vectors[i].expected) {
            ++g_failures;
            std::printf("FAIL %s: expected %d, actual %d\n", name, vectors[i].expected, actual);
        }
    }
    /* -Inf completes the set. */
    ++g_checks;
    const int16_t neg_inf = calc::float_bits_to_int16(0xFF800000u);
    if (neg_inf != -32768) {
        ++g_failures;
        std::printf("FAIL 16.7 -Inf: expected %d, actual %d\n", -32768, neg_inf);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.8: DMA40 control block and FDT route vectors.                */
/* ------------------------------------------------------------------ */

void test_control_block() {
    char name[80];
    calc::cb_words cbw = {};
    calc::cb_geometry geom = {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u};
    report_bool("16.8 valid CB geometry", true, calc::build_cb(geom, cbw));
    report("16.8 TI", 0x00009404u, cbw.ti);
    report("16.8 SRC", 0x00000000u, cbw.src);
    report("16.8 SRCI", 0x00005001u, cbw.srci);
    report("16.8 DEST", 0x7C72001Cu, cbw.dest);
    report("16.8 DESTI", 0x00000010u, cbw.desti);
    report("16.8 LEN", 0x00018000u, cbw.len);
    report("16.8 NEXT_CB", 0x08000C00u, cbw.next_cb);
    report("16.8 RESERVED", 0u, cbw.reserved);

    struct invalid_case {
        const char *name;
        calc::cb_geometry geom;
    };
    const invalid_case invalid[8] = {
        {"zero ring", {0x0ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u}},
        {"zero CB", {0x100000000ULL, 0x18000ULL, 0x0ULL, 0x107C72001CULL, 10u}},
        {"zero FIFO", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x0ULL, 10u}},
        {"misaligned ring", {0x100000008ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u}},
        {"misaligned CB", {0x100000000ULL, 0x18000ULL, 0x100018010ULL, 0x107C72001CULL, 10u}},
        {"misaligned FIFO", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001EULL, 10u}},
        {"DREQ 0", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 0u}},
        {"DREQ 32", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 32u}},
    };
    for (size_t i = 0; i < 8u; ++i) {
        std::snprintf(name, sizeof(name), "16.8 invalid %s", invalid[i].name);
        report_bool(name, false, calc::cb_geometry_valid(invalid[i].geom));
        calc::cb_words rejected = {};
        report_bool(name, false, calc::build_cb(invalid[i].geom, rejected));
    }
    /* CB overlapping the ring. */
    const calc::cb_geometry overlap = {0x100000000ULL, 0x18000ULL, 0x100010000ULL, 0x107C72001CULL, 10u};
    report_bool("16.8 CB overlaps ring", false, calc::cb_geometry_valid(overlap));
    /* Ring crossing a 4 GiB boundary. */
    const calc::cb_geometry crosses = {0xFFFFF000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u};
    report_bool("16.8 ring crosses 4 GiB boundary", false, calc::cb_geometry_valid(crosses));
}

/* Synthetic FDT builder for the route-parse vectors. */
struct fdt_builder {
    uint8_t buf[4096];
    uint32_t len = 0;
    uint8_t strings[512];
    uint32_t str_len = 0;

    uint32_t add_string(const char *s) {
        const uint32_t off = str_len;
        while (*s)
            strings[str_len++] = static_cast<uint8_t>(*s++);
        strings[str_len++] = 0;
        return off;
    }
    void be32(uint32_t v) {
        buf[len++] = static_cast<uint8_t>(v >> 24);
        buf[len++] = static_cast<uint8_t>(v >> 16);
        buf[len++] = static_cast<uint8_t>(v >> 8);
        buf[len++] = static_cast<uint8_t>(v);
    }
    void begin_node(const char *name) {
        be32(1u); /* FDT_BEGIN_NODE */
        while (*name)
            buf[len++] = static_cast<uint8_t>(*name++);
        buf[len++] = 0;
        len = (len + 3u) & ~3u;
    }
    void prop(uint32_t nameoff, const uint8_t *data, uint32_t size) {
        be32(3u); /* FDT_PROP */
        be32(size);
        be32(nameoff);
        for (uint32_t i = 0; i < size; ++i)
            buf[len++] = data[i];
        len = (len + 3u) & ~3u;
    }
    void end_node() { be32(2u); }

    /* Assemble the final blob: 40-byte header + structure + strings. The header layout must
     * satisfy firmware_fdt.hpp's reader (structure at +8, strings at +12, strings_size at +32,
     * structure_size at +36, version >= 17 at +20). */
    uint32_t finish(uint32_t *out_total) {
        const uint32_t struct_size = len;
        const uint32_t total = 40u + len + str_len;
        /* Shift the structure block after the 40-byte header (backwards copy avoids overlap). */
        for (uint32_t i = struct_size; i > 0; --i)
            buf[40u + i - 1u] = buf[i - 1u];
        for (uint32_t i = 0; i < str_len; ++i)
            buf[40u + struct_size + i] = strings[i];
        const uint32_t strings_off = 40u + struct_size;
        be32_at(0, 0xd00dfeedu);
        be32_at(4, total);
        be32_at(8, 40u);
        be32_at(12, strings_off);
        be32_at(16, 17u);
        be32_at(20, 17u); /* last_comp_version: reader requires >= 17 */
        be32_at(28, str_len);
        be32_at(32, str_len);     /* strings_size per the reader */
        be32_at(36, struct_size); /* structure_size per the reader */
        *out_total = total;
        return total;
    }
    void be32_at(uint32_t off, uint32_t v) {
        buf[off] = static_cast<uint8_t>(v >> 24);
        buf[off + 1] = static_cast<uint8_t>(v >> 16);
        buf[off + 2] = static_cast<uint8_t>(v >> 8);
        buf[off + 3] = static_cast<uint8_t>(v);
    }
};

void build_route_fdt(fdt_builder &b, uint32_t chan_mask, uint32_t dma_ref, uint32_t dreq, bool hdmi0) {
    const uint32_t off_compat = b.add_string("compatible");
    const uint32_t off_ph = b.add_string("phandle");
    const uint32_t off_cells = b.add_string("#dma-cells");
    const uint32_t off_mask = b.add_string("brcm,dma-channel-mask");
    const uint32_t off_dmas = b.add_string("dmas");

    b.begin_node("");    /* root (empty name: the FDT reader's depth-0 node) */
    b.begin_node("axi"); /* node names are relative to their parent in the FDT path */
    b.begin_node("dma@10600");
    {
        const char s[] = "brcm,bcm2712-dma";
        b.prop(off_compat, reinterpret_cast<const uint8_t *>(s),
               static_cast<uint32_t>(sizeof(s))); /* includes the NUL */
    }
    {
        const uint8_t ph[4] = {0u, 0u, 0u, 1u};
        b.prop(off_ph, ph, 4u);
    }
    {
        const uint8_t cells[4] = {0u, 0u, 0u, 1u}; /* #dma-cells = 1 */
        b.prop(off_cells, cells, 4u);
    }
    {
        const uint8_t mask[4] = {static_cast<uint8_t>(chan_mask >> 24), static_cast<uint8_t>(chan_mask >> 16),
                                 static_cast<uint8_t>(chan_mask >> 8), static_cast<uint8_t>(chan_mask)};
        b.prop(off_mask, mask, 4u);
    }
    b.end_node();
    b.end_node(); /* /axi */

    b.begin_node("soc@107c000000");
    b.begin_node(hdmi0 ? "hdmi@7c701400" : "hdmi@7c706400");
    {
        const char s[] = "brcm,bcm2712-hdmi0";
        const char s1[] = "brcm,bcm2712-hdmi1";
        const char *compat = hdmi0 ? s : s1;
        b.prop(off_compat, reinterpret_cast<const uint8_t *>(compat),
               static_cast<uint32_t>(std::strlen(compat) + 1u));
    }
    {
        /* dmas: two big-endian cells: the DMA40 phandle, then the request specifier. */
        uint8_t cell[8];
        cell[0] = static_cast<uint8_t>(dma_ref >> 24);
        cell[1] = static_cast<uint8_t>(dma_ref >> 16);
        cell[2] = static_cast<uint8_t>(dma_ref >> 8);
        cell[3] = static_cast<uint8_t>(dma_ref);
        /* BCM2712 request specifier: DREQ [4:0], QoS [19:16]=10, panic QoS [23:20]=15,
         * wide-read hint [24], multi-beat hint [30], WAIT_FOR_WRITES [28], DISDEBUG [29]. */
        const uint32_t specifier =
            dreq | (10u << 16) | (15u << 20) | (1u << 24) | (1u << 28) | (1u << 29) | (1u << 30);
        cell[4] = static_cast<uint8_t>(specifier >> 24);
        cell[5] = static_cast<uint8_t>(specifier >> 16);
        cell[6] = static_cast<uint8_t>(specifier >> 8);
        cell[7] = static_cast<uint8_t>(specifier);
        b.prop(off_dmas, cell, 8u);
    }
    b.end_node();
    b.end_node(); /* /soc@107c000000 */
    b.end_node(); /* root */
}

void test_fdt_route() {
    char name[80];

    /* Valid route for port 0. */
    fdt_builder b = {};
    build_route_fdt(b, 0x07c0u, 1u, 10u, true);
    uint32_t total = 0;
    b.finish(&total);
    firmware::Tree tree(b.buf, total);
    calc::dma_route route = {};
    report_bool("16.8 FDT valid route port 0", true, calc::parse_dma_route(tree, 0u, route));
    report("16.8 FDT route DREQ", 10u, route.dreq);
    /* Only bits [23:16] and [29:28] of the DT cell map into CS (spec 9.5). */
    report("16.8 FDT route CS flags", (10u << 16) | (15u << 20) | (1u << 28) | (1u << 29), route.cs_flags);
    report("16.8 FDT route phandle", 1u, route.dma_ph);

    /* Valid route for port 1. dma_ref must equal the builder's phandle (1); the
     * mismatched-phandle rejection is covered by the dedicated vector below. */
    fdt_builder b1 = {};
    build_route_fdt(b1, 0x0fc0u, 1u, 17u, false);
    uint32_t total1 = 0;
    b1.finish(&total1);
    firmware::Tree tree1(b1.buf, total1);
    calc::dma_route route1 = {};
    report_bool("16.8 FDT valid route port 1", true, calc::parse_dma_route(tree1, 1u, route1));
    report("16.8 FDT port 1 DREQ", 17u, route1.dreq);

    /* Channel 10 masked out. */
    fdt_builder bm = {};
    build_route_fdt(bm, 0x03ffu, 1u, 10u, true);
    uint32_t totalm = 0;
    bm.finish(&totalm);
    firmware::Tree treem(bm.buf, totalm);
    calc::dma_route routem = {};
    std::snprintf(name, sizeof(name), "16.8 FDT channel 10 masked out");
    report_bool(name, false, calc::parse_dma_route(treem, 0u, routem));

    /* Mismatched phandle in the dmas cell. */
    fdt_builder bp = {};
    build_route_fdt(bp, 0x07c0u, 2u, 10u, true);
    uint32_t totalp = 0;
    bp.finish(&totalp);
    firmware::Tree treep(bp.buf, totalp);
    calc::dma_route routep = {};
    std::snprintf(name, sizeof(name), "16.8 FDT mismatched phandle");
    report_bool(name, false, calc::parse_dma_route(treep, 0u, routep));

    /* DREQ 0. */
    fdt_builder bd = {};
    build_route_fdt(bd, 0x07c0u, 1u, 0u, true);
    uint32_t totald = 0;
    bd.finish(&totald);
    firmware::Tree treed(bd.buf, totald);
    calc::dma_route routed = {};
    std::snprintf(name, sizeof(name), "16.8 FDT DREQ 0");
    report_bool(name, false, calc::parse_dma_route(treed, 0u, routed));

    /* port >= 2. */
    std::snprintf(name, sizeof(name), "16.8 FDT port 2");
    report_bool(name, false, calc::parse_dma_route(tree, 2u, routem));
}

/* ------------------------------------------------------------------ */
/* Spec 16.9: loop-tracking, timestamp clamp, current-frame, rate.       */
/* All position vectors use N = 12,288 (N/2 = 6,144, late-tick          */
/* cross-check tolerance N/4 = 3,072).                                  */
/* ------------------------------------------------------------------ */

void test_loop_tracking() {
    constexpr uint32_t N = 12288u;
    char name[64];

    /* 16.9 table 1: forward-distance classification (normal tick, E < N/2). */
    struct fwd_row {
        const char *name;
        uint32_t last;
        uint32_t k;
        uint32_t d;
        calc::normal_tick_class cls;
        bool wraps;     /* the engine emits exactly one wrap timestamp */
        uint32_t new_l; /* L after the tick: k on progress/wrap, unchanged otherwise */
        uint32_t b;     /* backward distance on a reject (0 elsewhere) */
    };
    static const fwd_row fwd_rows[] = {
        {"16.9 fwd no-progress", 500u, 500u, 0u, calc::normal_tick_class::no_progress, false, 500u, 0u},
        {"16.9 fwd progress", 500u, 1200u, 700u, calc::normal_tick_class::progress, false, 1200u, 0u},
        {"16.9 fwd progress+wrap", 12000u, 200u, 488u, calc::normal_tick_class::wrap, true, 200u, 0u},
        {"16.9 fwd exact-wrap N-1->0", 12287u, 0u, 1u, calc::normal_tick_class::wrap, true, 0u, 0u},
        {"16.9 fwd upper-bound N/2-1", 1000u, 7143u, 6143u, calc::normal_tick_class::progress, false, 7143u,
         0u},
        {"16.9 fwd exact-N/2 boundary", 1000u, 7144u, 6144u, calc::normal_tick_class::reject, false, 1000u,
         6144u},
        {"16.9 fwd small-backward", 1000u, 990u, 12278u, calc::normal_tick_class::reject, false, 1000u, 10u},
        {"16.9 fwd backward-across-0", 5u, 12285u, 12280u, calc::normal_tick_class::reject, false, 5u, 8u},
    };
    for (const auto &r : fwd_rows) {
        const calc::normal_tick_class cls = calc::classify_normal_tick(r.last, r.k, N);
        std::snprintf(name, sizeof(name), "%s: d", r.name);
        report(name, r.d, calc::forward_distance(r.last, r.k, N));
        std::snprintf(name, sizeof(name), "%s: class", r.name);
        report(name, static_cast<uint64_t>(r.cls), static_cast<uint64_t>(cls));
        std::snprintf(name, sizeof(name), "%s: wraps", r.name);
        report_bool(name, r.wraps, cls == calc::normal_tick_class::wrap);
        /* The engine publishes L <- k only on genuine progress (progress or wrap);
         * no-progress and reject leave L untouched. */
        const bool advances =
            cls == calc::normal_tick_class::progress || cls == calc::normal_tick_class::wrap;
        std::snprintf(name, sizeof(name), "%s: new L", r.name);
        report(name, r.new_l, advances ? r.k : r.last);
        std::snprintf(name, sizeof(name), "%s: b", r.name);
        report(name, r.b,
               cls == calc::normal_tick_class::reject ? (N - calc::forward_distance(r.last, r.k, N)) : 0u);
    }

    /* 16.9 table 2: late-tick resolution (E >= N/2). */
    struct late_row {
        const char *name;
        uint32_t last;
        uint32_t k;
        uint64_t E;
        bool no_progress; /* d == 0: the engine takes the no-progress path */
        uint64_t q;
        uint64_t a_adv;
        bool accept;
        uint64_t w; /* wraps delivered; 0 when the reading is rejected */
        uint32_t new_l;
    };
    static const late_row late_rows[] = {
        {"16.9 late 0-wrap", 2000u, 10000u, 8000u, false, 0u, 8000u, true, 0u, 10000u},
        {"16.9 late 1-wrap", 8000u, 3712u, 8000u, false, 0u, 8000u, true, 1u, 3712u},
        {"16.9 late 2-wrap", 10000u, 2000u, 16600u, false, 1u, 16576u, true, 2u, 2000u},
        {"16.9 late stalled-DMA", 4000u, 4000u, 7680u, true, 0u, 0u, false, 0u, 4000u},
        {"16.9 late backward-glitch", 2000u, 1900u, 6500u, false, 0u, 12188u, false, 0u, 2000u},
    };
    for (const auto &r : late_rows) {
        const uint32_t d = calc::forward_distance(r.last, r.k, N);
        if (r.no_progress) {
            std::snprintf(name, sizeof(name), "%s: d == 0 (no progress)", r.name);
            report_bool(name, true, d == 0u);
            continue;
        }
        std::snprintf(name, sizeof(name), "%s: q", r.name);
        const uint64_t q = calc::late_tick_revolutions(r.E, d, N);
        report(name, r.q, q);
        std::snprintf(name, sizeof(name), "%s: A_adv", r.name);
        const uint64_t a_adv = q * N + d;
        report(name, r.a_adv, a_adv);
        std::snprintf(name, sizeof(name), "%s: accept", r.name);
        const bool accepted = calc::late_tick_accept(a_adv, r.E, N);
        report_bool(name, r.accept, accepted);
        std::snprintf(name, sizeof(name), "%s: w", r.name);
        const uint64_t w = accepted ? (q + ((r.k < r.last) ? 1u : 0u)) : 0u;
        report(name, r.w, w);
        std::snprintf(name, sizeof(name), "%s: new L", r.name);
        report(name, r.new_l, accepted ? r.k : r.last);
    }

    /* 16.9 table 3: loop timestamp clamp (strictly increasing, never in the future). */
    struct clamp_row {
        const char *name;
        uint64_t t_prev;
        uint64_t t_now;
        uint64_t t_raw;
        uint64_t expected;
    };
    static const clamp_row clamp_rows[] = {
        {"16.9 clamp normal-back-calc", 1000000u, 2000000u, 1800000u, 1800000u},
        {"16.9 clamp earlier-than-previous", 1000000u, 2000000u, 950000u, 1000001u},
        {"16.9 clamp equal-to-previous", 1000000u, 2000000u, 1000000u, 1000001u},
        {"16.9 clamp future", 1000000u, 2000000u, 2050000u, 2000000u},
        {"16.9 clamp degenerate now==prev", 1000000u, 1000000u, 999000u, 1000000u},
    };
    for (const auto &r : clamp_rows) {
        std::snprintf(name, sizeof(name), "%s", r.name);
        report(name, r.expected, calc::clamp_wrap_timestamp(r.t_prev, r.t_now, r.t_raw));
    }

    /* 16.9 table 4: current-frame selection (kSlotAudioCurrentFrame). */
    struct cur_row {
        const char *name;
        uint32_t last;
        uint32_t k;
        bool live;
        uint32_t expected;
    };
    static const cur_row cur_rows[] = {
        {"16.9 cur normal-advance", 1000u, 1300u, true, 1300u},
        {"16.9 cur equal-to-L", 1000u, 1000u, true, 1000u},
        {"16.9 cur backward-glitch", 1000u, 950u, true, 1000u},
        {"16.9 cur jump->=N/2", 1000u, 7144u, true, 1000u},
        {"16.9 cur wrapped-ahead-of-watchdog", 12000u, 100u, true, 12000u},
        {"16.9 cur unreadable-or-inactive", 1000u, 0u, false, 1000u},
    };
    for (const auto &r : cur_rows) {
        std::snprintf(name, sizeof(name), "%s", r.name);
        report(name, r.expected, calc::select_current_frame(r.last, r.k, r.live, N));
    }

    /* 16.9 table 5: measured ring consumption rate (row 6 forces the 128-bit path). */
    struct rate_row {
        const char *name;
        uint64_t frames;
        uint64_t dt_ns;
        uint64_t expected;
    };
    static const rate_row rate_rows[] = {
        {"16.9 rate 480k-in-10s", 480000u, 10000000000ull, 48000u},
        {"16.9 rate 960k-in-5s", 960000u, 5000000000ull, 192000u},
        {"16.9 rate 44.1k-in-1s", 44100u, 1000000000ull, 44100u},
        {"16.9 rate 480005-in-10s", 480005u, 10000000000ull, 48001u},
        {"16.9 rate dt-zero", 1000u, 0u, 0u},
        {"16.9 rate 128-bit-overflow", 48000000000ull, 1000000000000000ull, 48000u},
    };
    for (const auto &r : rate_rows) {
        std::snprintf(name, sizeof(name), "%s", r.name);
        report(name, r.expected, calc::consumption_rate(r.frames, r.dt_ns));
    }

    /* Direct shift-subtract 128/64 divider vectors. */
    {
        uint64_t rem = 0xDEADu;
        std::snprintf(name, sizeof(name), "16.9 div 100/7 quotient");
        report(name, 14u, calc::div_u128_by_u64(0u, 100u, 7u, &rem));
        std::snprintf(name, sizeof(name), "16.9 div 100/7 remainder");
        report(name, 2u, rem);
        std::snprintf(name, sizeof(name), "16.9 div 2^64/2 (top-bit numerator)");
        report(name, 9223372036854775808ull, calc::div_u128_by_u64(1u, 0u, 2u, nullptr));
        std::snprintf(name, sizeof(name), "16.9 div (2*2^64+5)/2^63 quotient");
        report(name, 4u, calc::div_u128_by_u64(2u, 5u, 1ull << 63, nullptr));
    }

    /* Overflow-safe E and back-calculated nanoseconds (spec 13.4 step 4; no 16.x table,
     * sanity vectors for the split-whole-seconds arithmetic). */
    {
        std::snprintf(name, sizeof(name), "13.4 E 3.5s@48k");
        report(name, 168000u, calc::expected_frames(3500000000ull, 48000u));
        std::snprintf(name, sizeof(name), "13.4 E 10^15 ns@192k (64-bit overflow row)");
        report(name, 192000000000ull, calc::expected_frames(1000000000000000ull, 192000u));
        std::snprintf(name, sizeof(name), "13.4 E sub-second remainder");
        report(name, 24000u, calc::expected_frames(500000000ull, 48000u));
        std::snprintf(name, sizeof(name), "13.4 frames->ns one ring @48k");
        report(name, 256000000ull, calc::frames_to_nanoseconds(12288u, 48000u));
        std::snprintf(name, sizeof(name), "13.4 frames->ns 5s+100f @48k");
        report(name, 5002083333ull, calc::frames_to_nanoseconds(48000u * 5u + 100u, 48000u));
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.10: software volume and mute vectors.                         */
/* ------------------------------------------------------------------ */

void test_volume_mute() {
    char name[64];

    /* 16.10 table 1: volume step -> Q0.16 gain mapping. The bottom-step row
     * (v=1), octave-boundary rows (v=16/48/88/96/144/152/160), and all 16
     * base-table rows at q=0 (v=161..176). */
    struct gain_row {
        uint32_t v;
        uint32_t expected;
    };
    static const gain_row gain_rows[] = {
        {0u, 0u},       {1u, 33u},      {16u, 64u},     {48u, 256u},    {88u, 1448u},
        {96u, 2048u},   {144u, 16384u}, {152u, 23171u}, {160u, 32768u}, {161u, 34219u},
        {162u, 35734u}, {163u, 37316u}, {164u, 38968u}, {165u, 40693u}, {166u, 42495u},
        {167u, 44376u}, {168u, 46341u}, {169u, 48393u}, {170u, 50535u}, {171u, 52773u},
        {172u, 55109u}, {173u, 57549u}, {174u, 60097u}, {175u, 62757u}, {176u, 65536u},
    };
    for (const auto &r : gain_rows) {
        std::snprintf(name, sizeof(name), "16.10 gain v=%u", r.v);
        report(name, r.expected, calc::volume_gain(r.v));
    }

    /* Strict monotonicity g(v-1) < g(v) for every v in [1, 176] (spec 13.9 / 16.10).
     * This covers every row of the 16-entry base table through the 11 octaves. */
    bool monotonic = true;
    for (uint32_t v = 1u; v <= 176u; ++v) {
        if (calc::volume_gain(v - 1u) >= calc::volume_gain(v)) {
            monotonic = false;
            break;
        }
    }
    report_bool("16.10 strict monotonicity over all 177 steps", true, monotonic);

    /* 16.10 table 2: sample scaling with symmetric round-half-away-from-zero and
     * saturation (5 samples x 6 gains: unity, -3 dB, -6 dB, -30 dB, the bottom
     * step's 33, and the muted/silent gain 0). */
    struct scale_row {
        int16_t s;
        int16_t exp_65536; /* vol 176, unity */
        int16_t exp_46341; /* vol 168, -3 dB */
        int16_t exp_32768; /* vol 160, -6 dB */
        int16_t exp_2048;  /* vol 96, -30 dB */
        int16_t exp_33;    /* vol 1, -66.0 dB */
        int16_t exp_0;     /* vol 0 or muted */
    };
    static const scale_row scale_rows[] = {
        {0, 0, 0, 0, 0, 0, 0},
        {1, 1, 1, 1, 0, 0, 0},
        {-1, -1, -1, -1, 0, 0, 0},
        {32767, 32767, 23170, 16384, 1024, 16, 0},
        {-32768, -32768, -23171, -16384, -1024, -17, 0},
    };
    for (const auto &r : scale_rows) {
        const uint32_t gains[6] = {65536u, 46341u, 32768u, 2048u, 33u, 0u};
        const int16_t expected[6] = {r.exp_65536, r.exp_46341, r.exp_32768, r.exp_2048, r.exp_33, r.exp_0};
        for (size_t i = 0; i < 6u; ++i) {
            std::snprintf(name, sizeof(name), "16.10 scale s=%d g=%u", static_cast<int>(r.s), gains[i]);
            report(name, static_cast<uint64_t>(static_cast<int32_t>(expected[i])),
                   static_cast<uint64_t>(static_cast<int32_t>(calc::scale_sample(r.s, gains[i]))));
        }
    }

    /* Muted silence still carries valid IEC 60958 framing (16.10 bullet 1, matching
     * 16.4): scaled-to-zero samples encode as ordinary silence subframes. */
    std::snprintf(name, sizeof(name), "16.10 muted subframe frame0 ch0 @48k");
    report(name, 0x00000008u, calc::subframe_word(0, 0u, 0u, 0x2u));
    std::snprintf(name, sizeof(name), "16.10 muted subframe frame2 ch0 @48k");
    report(name, 0xC0000002u, calc::subframe_word(0, 2u, 0u, 0x2u));

    /* Spec 16.10 volume-while-muted: the engine keeps one atomic word — bits
     * [16:0] the unmuted Q0.16 gain, bit [31] the mute bit. A volume change
     * replaces the gain field and preserves the mute bit (the stored level
     * updates but the output stays silent); a mute change replaces only the
     * mute bit and preserves the gain field. Model both rules here:
     * vol 160, mute, then set 168 -> stored gain 46341 while still muted;
     * unmute then applies the stored 46341, not 32768. */
    {
        uint32_t word = calc::volume_gain(160u);               /* 32768, unmuted */
        word |= 0x80000000u;                                   /* mute */
        word = (word & 0x80000000u) | calc::volume_gain(168u); /* volume while muted */
        report_bool("16.10 volume-while-muted keeps the mute bit", (word & 0x80000000u) != 0u, true);
        report("16.10 volume-while-muted stores the new gain", calc::volume_gain(168u), word & 0x1FFFFu);
        word &= ~0x80000000u; /* unmute */
        report("16.10 unmute applies the stored gain", calc::volume_gain(168u), word);
    }

    /* The remaining 16.10 bullets (handler BadArgument rejection for volume -1/177
     * and mute -1/2, and the initial-value flush) are engine-level behaviours of
     * the value-change handlers in src/hdmi_audio_engine.cpp, exercised on
     * hardware; their pure math (volume_gain, scale_sample) is covered above. */
}

} // namespace

int main() {
    test_rate_table();
    test_mai_window();
    test_acr_cts();
    test_tmds_recovery();
    test_subframes();
    test_infoframe();
    test_edid_parsing();
    test_float_conversion();
    test_control_block();
    test_fdt_route();
    test_loop_tracking();
    test_volume_mute();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0 ? 1 : 0;
}