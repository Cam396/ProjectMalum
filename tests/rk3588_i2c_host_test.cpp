// SPDX-License-Identifier: MIT
/* Host C++20 contract tests for the RK3588 I2C controller protocol and state machine.
 * Runs in both Debug and Release (-DNDEBUG); assertions stay active under NDEBUG. */

#include "rk3588_i2c_proto.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

using namespace malum::rk3588_i2c;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                                  \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

struct DelayCounter {
    uint32_t calls = 0u;
    uint32_t total_us = 0u;
    void operator()(uint32_t us) noexcept {
        ++calls;
        total_us += us;
    }
};

struct DelayRef {
    DelayCounter *counter = nullptr;
    void operator()(uint32_t us) const noexcept {
        if (counter) (*counter)(us);
    }
};

/* Behavioral register model of a Rockchip RK3588 I2C master + one 7-bit I2C slave.
 * Models CON, CLKDIV, MRXADDR, MRXRADDR, MTXCNT, MRXCNT, IEN, IPD (W1C), TXDATA0..7, RXDATA0..7. */
struct MockI2cMmio {
    bool is_valid = true;
    bool unpowered = false;
    bool stall_start = false;
    bool stall_tx = false;
    bool stall_rx = false;
    bool stall_stop = false;

    uint16_t hw_version = 0x0003u;
    uint32_t con = 0u;
    uint32_t clkdiv = 0u;
    uint32_t mrxaddr = 0u;
    uint32_t mrxraddr = 0u;
    uint32_t ien = 0u;
    uint32_t ipd = 0u;
    uint32_t txdata[8]{};
    uint32_t rxdata[8]{};

    /* Slave model (e.g., HYM8563 at 0x51 with 256-byte register file). */
    uint8_t slave_addr = 0x51u;
    uint8_t slave_regs[256]{};
    uint32_t slave_ptr = 0u;
    uint32_t nak_on_tx_chunk = 0u; /* 1-based chunk index to force NACK, 0 = disabled */
    uint32_t nak_on_rx_chunk = 0u;

    /* Wire observations for assertions. */
    uint32_t start_count = 0u;
    uint32_t stop_count = 0u;
    uint32_t tx_chunks = 0u;
    uint32_t rx_chunks = 0u;
    uint32_t last_ack_on_rx_chunks = 0u;
    bool in_transfer = false;
    bool tx_addr_seen = false;
    bool tx_slave_matched = false;
    uint8_t tx_wire[256]{};
    uint32_t tx_wire_len = 0u;

    bool valid() const noexcept { return is_valid; }

    uint32_t rd32(uint32_t off) const noexcept {
        if (unpowered) return 0xFFFFFFFFu;
        if (off == kRegCon) return (static_cast<uint32_t>(hw_version) << kConVersionShift) | (con & 0xFFFFu);
        if (off == kRegClkdiv) return clkdiv;
        if (off == kRegMrxAddr) return mrxaddr;
        if (off == kRegMrxRaddr) return mrxraddr;
        if (off == kRegIen) return ien;
        if (off == kRegIpd) return ipd;
        if (off >= kRegRxData0 && off < kRegRxData0 + 32u) return rxdata[(off - kRegRxData0) / 4u];
        return 0u;
    }

    void wr32(uint32_t off, uint32_t val) noexcept {
        if (unpowered) return;
        if (off == kRegCon) {
            con = val & 0xFFFFu;
            if ((con & kConEn) && (con & kConStart)) {
                ++start_count;
                in_transfer = true;
                tx_addr_seen = false;
                tx_slave_matched = false;
                tx_wire_len = 0u;
                tx_chunks = 0u;
                rx_chunks = 0u;
                last_ack_on_rx_chunks = 0u;
                if (!stall_start) ipd |= kIpdStart;
            }
            if ((con & kConEn) && (con & kConStop)) {
                ++stop_count;
                in_transfer = false;
                if (!stall_stop) ipd |= kIpdStop;
            }
            return;
        }
        if (off == kRegClkdiv) {
            clkdiv = val;
            return;
        }
        if (off == kRegMrxAddr) {
            mrxaddr = val;
            return;
        }
        if (off == kRegMrxRaddr) {
            mrxraddr = val;
            return;
        }
        if (off == kRegIen) {
            ien = val;
            return;
        }
        if (off == kRegIpd) {
            ipd &= ~val;
            return;
        }
        if (off >= kRegTxData0 && off < kRegTxData0 + 32u) {
            txdata[(off - kRegTxData0) / 4u] = val;
            return;
        }
        if (off == kRegMtxCnt) {
            handle_tx(val & 0x3Fu);
            return;
        }
        if (off == kRegMrxCnt) {
            handle_rx(val & 0x3Fu);
            return;
        }
    }

    void handle_tx(uint32_t count) noexcept {
        ++tx_chunks;
        if (stall_tx) return;
        if (nak_on_tx_chunk != 0u && tx_chunks == nak_on_tx_chunk) {
            ipd |= kIpdNakRcv;
            return;
        }
        for (uint32_t i = 0u; i < count; ++i) {
            const uint8_t b = static_cast<uint8_t>((txdata[i / 4u] >> ((i % 4u) * 8u)) & 0xFFu);
            if (!tx_addr_seen) {
                tx_addr_seen = true;
                tx_slave_matched = ((b >> 1) == slave_addr) && ((b & 1u) == 0u);
                if (!tx_slave_matched) {
                    ipd |= kIpdNakRcv;
                    return;
                }
            } else if (tx_wire_len < sizeof(tx_wire)) {
                tx_wire[tx_wire_len++] = b;
            }
        }
        ipd |= kIpdMbtf;
    }

    void handle_rx(uint32_t count) noexcept {
        ++rx_chunks;
        if ((con & kConLastAck) != 0u) last_ack_on_rx_chunks |= (1u << (rx_chunks - 1u));
        if (stall_rx) return;
        if (nak_on_rx_chunk != 0u && rx_chunks == nak_on_rx_chunk) {
            ipd |= kIpdNakRcv;
            return;
        }

        const uint32_t mode = (con & kConModeMask) >> kConModeShift;
        if (rx_chunks == 1u) {
            if ((mrxaddr & kAddrByte0Valid) == 0u) {
                ipd |= kIpdNakRcv;
                return;
            }
            const uint8_t addr7 = static_cast<uint8_t>((mrxaddr & 0xFEu) >> 1);
            if (addr7 != slave_addr) {
                ipd |= kIpdNakRcv;
                return;
            }
            if (mode == static_cast<uint32_t>(Mode::kTrx)) {
                if ((mrxraddr & kAddrByte0Valid) != 0u) slave_ptr = mrxraddr & 0xFFu;
            }
        }

        memset(rxdata, 0, sizeof(rxdata));
        for (uint32_t i = 0u; i < count; ++i) {
            const uint8_t b = slave_regs[(slave_ptr + i) & 0xFFu];
            rxdata[i / 4u] |= static_cast<uint32_t>(b) << ((i % 4u) * 8u);
        }
        slave_ptr = (slave_ptr + count) & 0xFFu;
        ipd |= kIpdMbrf;
    }
};

int test_pure_helpers() {
    CHECK(compute_clkdiv(0u, 100'000u) == 0u);
    CHECK(compute_clkdiv(200'000'000u, 0u) == 0u);

    /* 200 MHz -> 100 kHz: 8 * (124 + 1 + 124 + 1) = 2000 -> exact 100,000 Hz. */
    const uint32_t d100 = compute_clkdiv(200'000'000u, 100'000u);
    const uint32_t dl100 = d100 & 0xFFFFu;
    const uint32_t dh100 = d100 >> 16;
    CHECK(dl100 == 124u && dh100 == 124u);
    CHECK(200'000'000u / (8u * (dl100 + 1u + dh100 + 1u)) == 100'000u);

    /* 200 MHz -> 400 kHz: must round UP divisor so actual SCL <= 400 kHz. */
    const uint32_t d400 = compute_clkdiv(200'000'000u, 400'000u);
    const uint32_t dl400 = d400 & 0xFFFFu;
    const uint32_t dh400 = d400 >> 16;
    const uint32_t scl400 = 200'000'000u / (8u * (dl400 + 1u + dh400 + 1u));
    CHECK(scl400 <= 400'000u && scl400 >= 390'000u);

    /* Very low target frequency clamps cleanly to 0xFFFF without overflow. */
    const uint32_t d_clamp = compute_clkdiv(200'000'000u, 1u);
    CHECK(d_clamp == 0xFFFFFFFFu);

    CHECK(encode_mrxaddr(0x51u, false) == (kAddrByte0Valid | 0xA2u));
    CHECK(encode_mrxaddr(0x51u, true) == (kAddrByte0Valid | 0xA3u));

    const uint8_t reg1[1] = {0x02u};
    const uint8_t reg2[2] = {0x12u, 0x34u};
    const uint8_t reg3[3] = {0xAAu, 0xBBu, 0xCCu};
    CHECK(encode_mrxraddr(reg1, 1u) == (kAddrByte0Valid | 0x02u));
    CHECK(encode_mrxraddr(reg2, 2u) == (kAddrByte0Valid | kAddrByte1Valid | 0x00003412u));
    CHECK(encode_mrxraddr(reg3, 3u) == (kAddrByte0Valid | kAddrByte1Valid | kAddrByte2Valid | 0x00CCBBAAu));
    CHECK(encode_mrxraddr(nullptr, 1u) == 0u);
    CHECK(encode_mrxraddr(reg1, 0u) == 0u);
    CHECK(encode_mrxraddr(reg3, 4u) == 0u);

    const uint8_t payload[6] = {0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u};
    CHECK(pack_tx_word(payload, 6u, 0u) == 0x44332211u);
    CHECK(pack_tx_word(payload, 6u, 1u) == 0x00006655u);
    uint8_t out[6]{};
    unpack_rx_word(0x44332211u, out, 6u, 0u);
    unpack_rx_word(0x00006655u, out, 6u, 1u);
    CHECK(memcmp(payload, out, 6u) == 0);
    return 0;
}

int test_init_and_quiesce() {
    MockI2cMmio mmio{};
    DelayCounter delay{};
    Controller<MockI2cMmio, DelayRef> ctrl{};

    /* Operations before init fail cleanly. */
    uint8_t b = 0u;
    CHECK(!ctrl.ready());
    CHECK(ctrl.probe(0x51u) == Status::kNotReady);
    CHECK(ctrl.read_reg(0x51u, &b, 1u, &b, 1u) == Status::kNotReady);

    /* Invalid MMIO or unpowered bus (0xFFFFFFFF) rejected. */
    mmio.is_valid = false;
    CHECK(ctrl.init(&mmio, DelayRef{&delay}) == Status::kInvalidArg);
    mmio.is_valid = true;
    mmio.unpowered = true;
    CHECK(ctrl.init(&mmio, DelayRef{&delay}) == Status::kNotReady);
    mmio.unpowered = false;

    /* Preserve firmware CLKDIV and timing bits [15:8] when bus_hz == 0. */
    mmio.con = 0x1500u;
    mmio.clkdiv = 0x007C007Cu;
    CHECK(ctrl.init(&mmio, DelayRef{&delay}, kDefaultPclkHz, 0u) == Status::kOk);
    CHECK(ctrl.ready());
    CHECK(ctrl.version() == 0x0003u);
    CHECK(ctrl.clkdiv() == 0x007C007Cu);
    CHECK(mmio.clkdiv == 0x007C007Cu);
    CHECK(mmio.con == 0x1500u);

    /* Fallback to 100 kHz when firmware left CLKDIV == 0. */
    mmio.clkdiv = 0u;
    CHECK(ctrl.init(&mmio, DelayRef{&delay}, 200'000'000u, 0u) == Status::kOk);
    CHECK(ctrl.clkdiv() == compute_clkdiv(200'000'000u, 100'000u));

    /* Explicit 400 kHz programming. */
    CHECK(ctrl.init(&mmio, DelayRef{&delay}, 200'000'000u, 400'000u) == Status::kOk);
    CHECK(mmio.clkdiv == compute_clkdiv(200'000'000u, 400'000u));

    /* Quiesce disables controller and blocks further calls. */
    ctrl.quiesce();
    CHECK(!ctrl.ready());
    CHECK((mmio.con & kConEn) == 0u);
    CHECK(ctrl.probe(0x51u) == Status::kNotReady);
    return 0;
}

int test_probe_and_tx() {
    MockI2cMmio mmio{};
    DelayCounter delay{};
    Controller<MockI2cMmio, DelayRef> ctrl{};
    CHECK(ctrl.init(&mmio, DelayRef{&delay}, 200'000'000u, 100'000u) == Status::kOk);

    /* Probe present device (0x51) -> ACK + STOP. */
    CHECK(ctrl.probe(0x51u) == Status::kOk);
    CHECK(mmio.start_count == 1u && mmio.stop_count == 1u);
    CHECK((mmio.con & kConEn) == 0u);

    /* Probe absent device (0x52) -> NACK + STOP (bus released!). */
    CHECK(ctrl.probe(0x52u) == Status::kNak);
    CHECK(mmio.start_count == 2u && mmio.stop_count == 2u);
    CHECK((mmio.con & kConEn) == 0u);

    /* Multi-chunk write: 70 bytes -> 1 + 70 = 71 wire bytes across 3 chunks (32 + 32 + 7). */
    uint8_t tx[70]{};
    for (uint32_t i = 0u; i < sizeof(tx); ++i)
        tx[i] = static_cast<uint8_t>(i * 3u + 1u);
    CHECK(ctrl.write(0x51u, tx, sizeof(tx)) == Status::kOk);
    CHECK(mmio.tx_chunks == 3u);
    CHECK(mmio.tx_wire_len == sizeof(tx));
    CHECK(memcmp(mmio.tx_wire, tx, sizeof(tx)) == 0);
    CHECK(mmio.start_count == 3u && mmio.stop_count == 3u);

    /* Combined register write (2-byte reg + 40-byte payload -> 43 wire bytes, 2 chunks). */
    const uint8_t reg[2] = {0x02u, 0x00u};
    uint8_t payload[40]{};
    for (uint32_t i = 0u; i < sizeof(payload); ++i)
        payload[i] = static_cast<uint8_t>(0xA0u + i);
    CHECK(ctrl.write_reg(0x51u, reg, 2u, payload, sizeof(payload)) == Status::kOk);
    CHECK(mmio.tx_chunks == 2u);
    CHECK(mmio.tx_wire_len == 42u);
    CHECK(mmio.tx_wire[0] == 0x02u && mmio.tx_wire[1] == 0x00u);
    CHECK(memcmp(mmio.tx_wire + 2u, payload, sizeof(payload)) == 0);
    return 0;
}

int test_read_reg_and_pure_read() {
    MockI2cMmio mmio{};
    for (uint32_t i = 0u; i < 256u; ++i)
        mmio.slave_regs[i] = static_cast<uint8_t>(i ^ 0x5Au);
    /* Populate HYM8563-like BCD registers at 0x02..0x08. */
    const uint8_t rtc[7] = {0x45u, 0x30u, 0x14u, 0x29u, 0x02u, 0x12u, 0x26u};
    memcpy(mmio.slave_regs + 0x02u, rtc, sizeof(rtc));

    DelayCounter delay{};
    Controller<MockI2cMmio, DelayRef> ctrl{};
    CHECK(ctrl.init(&mmio, DelayRef{&delay}, 200'000'000u, 100'000u) == Status::kOk);

    /* Single-chunk combined register read (7 bytes from reg 0x02). */
    const uint8_t reg02 = 0x02u;
    uint8_t got[7]{};
    CHECK(ctrl.read_reg(0x51u, &reg02, 1u, got, sizeof(got)) == Status::kOk);
    CHECK(memcmp(got, rtc, sizeof(rtc)) == 0);
    CHECK(mmio.mrxaddr == encode_mrxaddr(0x51u, false));
    CHECK(mmio.mrxraddr == encode_mrxraddr(&reg02, 1u));
    CHECK(mmio.rx_chunks == 1u);
    CHECK(mmio.last_ack_on_rx_chunks == 0x1u);
    CHECK(mmio.stop_count == 1u);

    /* Multi-chunk register read (70 bytes -> 32 + 32 + 6): kConLastAck ONLY on chunk 3! */
    const uint8_t reg10 = 0x10u;
    uint8_t big[70]{};
    CHECK(ctrl.read_reg(0x51u, &reg10, 1u, big, sizeof(big)) == Status::kOk);
    CHECK(mmio.rx_chunks == 3u);
    CHECK(mmio.last_ack_on_rx_chunks == (1u << 2));
    CHECK(memcmp(big, mmio.slave_regs + 0x10u, sizeof(big)) == 0);
    CHECK(mmio.stop_count == 2u);

    /* Pure read without register address (kModeRrx + continuation kModeRx). */
    mmio.slave_ptr = 0x80u;
    uint8_t raw[40]{};
    CHECK(ctrl.read(0x51u, raw, sizeof(raw)) == Status::kOk);
    CHECK(mmio.mrxaddr == encode_mrxaddr(0x51u, true));
    CHECK(mmio.mrxraddr == 0u);
    CHECK(mmio.rx_chunks == 2u);
    CHECK(mmio.last_ack_on_rx_chunks == (1u << 1));
    CHECK(memcmp(raw, mmio.slave_regs + 0x80u, sizeof(raw)) == 0);
    return 0;
}

int test_errors_and_recovery() {
    MockI2cMmio mmio{};
    DelayCounter delay{};
    Controller<MockI2cMmio, DelayRef> ctrl{};
    CHECK(ctrl.init(&mmio, DelayRef{&delay}, 200'000'000u, 100'000u, 100u) == Status::kOk);

    /* Invalid arguments rejected without touching the bus. */
    uint8_t buf[4]{};
    CHECK(ctrl.probe(0x80u) == Status::kInvalidArg);
    CHECK(ctrl.write(0x51u, nullptr, 4u) == Status::kInvalidArg);
    CHECK(ctrl.read_reg(0x51u, buf, 0u, buf, 1u) == Status::kInvalidArg);
    CHECK(ctrl.read_reg(0x51u, buf, 4u, buf, 1u) == Status::kInvalidArg);
    CHECK(ctrl.read_reg(0x51u, buf, 1u, nullptr, 1u) == Status::kInvalidArg);
    CHECK(ctrl.read_reg(0x51u, buf, 1u, buf, 0u) == Status::kInvalidArg);
    CHECK(ctrl.read(0x51u, nullptr, 1u) == Status::kInvalidArg);
    CHECK(ctrl.read(0x51u, buf, 0u) == Status::kInvalidArg);
    CHECK(mmio.start_count == 0u);

    /* Mid-transfer TX NACK issues STOP and leaves bus usable for next call. */
    mmio.nak_on_tx_chunk = 2u;
    uint8_t big_tx[40]{};
    CHECK(ctrl.write(0x51u, big_tx, sizeof(big_tx)) == Status::kNak);
    CHECK(mmio.stop_count == 1u);
    CHECK((mmio.con & kConEn) == 0u);
    mmio.nak_on_tx_chunk = 0u;
    CHECK(ctrl.probe(0x51u) == Status::kOk);

    /* Bounded timeouts on START, TX, and RX. */
    mmio.stall_start = true;
    const uint32_t before_delay = delay.calls;
    CHECK(ctrl.probe(0x51u) == Status::kTimeout);
    CHECK(delay.calls > before_delay);
    mmio.stall_start = false;

    mmio.stall_tx = true;
    CHECK(ctrl.probe(0x51u) == Status::kTimeout);
    mmio.stall_tx = false;

    mmio.stall_rx = true;
    const uint8_t reg0 = 0u;
    CHECK(ctrl.read_reg(0x51u, &reg0, 1u, buf, 1u) == Status::kTimeout);
    mmio.stall_rx = false;

    /* Bus recovers cleanly after all timeouts. */
    CHECK(ctrl.read_reg(0x51u, &reg0, 1u, buf, 1u) == Status::kOk);
    return 0;
}

} // namespace

int main() {
    if (test_pure_helpers() != 0) return 1;
    if (test_init_and_quiesce() != 0) return 1;
    if (test_probe_and_tx() != 0) return 1;
    if (test_read_reg_and_pure_read() != 0) return 1;
    if (test_errors_and_recovery() != 0) return 1;
    printf("rk3588_i2c_host_test: ALL PASS\n");
    return 0;
}
