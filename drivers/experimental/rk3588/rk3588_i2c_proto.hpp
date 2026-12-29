// SPDX-License-Identifier: MIT
#pragma once
/* Rockchip RK3588 I2C controller protocol and register-level master engine.
 *
 * Register offsets, bitfields, clock-divider formula, and TX/TRX/RX/RRX
 * state transitions follow the Rockchip RK3588 Technical Reference Manual
 * (Part 2, I2C chapter). Pure header so both the freestanding kernel driver
 * and host C++20 unit tests exercise the exact same transfer logic. */

#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_i2c {

/* Register offsets (RK3588 TRM Part 2, I2C register summary). */
inline constexpr uint32_t kRegCon = 0x0000u;
inline constexpr uint32_t kRegClkdiv = 0x0004u;
inline constexpr uint32_t kRegMrxAddr = 0x0008u;
inline constexpr uint32_t kRegMrxRaddr = 0x000Cu;
inline constexpr uint32_t kRegMtxCnt = 0x0010u;
inline constexpr uint32_t kRegMrxCnt = 0x0014u;
inline constexpr uint32_t kRegIen = 0x0018u;
inline constexpr uint32_t kRegIpd = 0x001Cu;
inline constexpr uint32_t kRegFcnt = 0x0020u;
inline constexpr uint32_t kRegTxData0 = 0x0100u;
inline constexpr uint32_t kRegRxData0 = 0x0200u;

/* I2C_CON bits (RK3588 TRM Part 2). */
inline constexpr uint32_t kConEn = 1u << 0;
inline constexpr uint32_t kConModeShift = 1u;
inline constexpr uint32_t kConModeMask = 3u << kConModeShift;
inline constexpr uint32_t kConStart = 1u << 3;
inline constexpr uint32_t kConStop = 1u << 4;
inline constexpr uint32_t kConLastAck = 1u << 5; /* 0 = ACK, 1 = NACK on final RX byte */
inline constexpr uint32_t kConAct2Nak = 1u << 6; /* 1 = stop transaction on NAK */
inline constexpr uint32_t kConTimingMask = 0xFF00u;
inline constexpr uint32_t kConVersionShift = 16u;

/* I2C_IPD / I2C_IEN bits (W1C in I2C_IPD). */
inline constexpr uint32_t kIpdBtf = 1u << 0;
inline constexpr uint32_t kIpdBrf = 1u << 1;
inline constexpr uint32_t kIpdMbtf = 1u << 2;
inline constexpr uint32_t kIpdMbrf = 1u << 3;
inline constexpr uint32_t kIpdStart = 1u << 4;
inline constexpr uint32_t kIpdStop = 1u << 5;
inline constexpr uint32_t kIpdNakRcv = 1u << 6;
inline constexpr uint32_t kIpdAll = 0x7Fu;

/* I2C_MRXADDR / I2C_MRXRADDR valid-byte flags. */
inline constexpr uint32_t kAddrByte0Valid = 1u << 24;
inline constexpr uint32_t kAddrByte1Valid = 1u << 25;
inline constexpr uint32_t kAddrByte2Valid = 1u << 26;

inline constexpr uint32_t kMaxChunkBytes = 32u; /* 8 x 32-bit TXDATA/RXDATA words */
inline constexpr uint32_t kMaxRegAddrBytes = 3u;
inline constexpr uint8_t kMaxAddr7 = 0x7Fu;
inline constexpr uint32_t kDefaultPclkHz = 200'000'000u;
inline constexpr uint32_t kStandardBusHz = 100'000u;
inline constexpr uint32_t kPollStepUs = 10u;
inline constexpr uint32_t kDefaultTimeoutUs = 10'000u;

enum class Mode : uint32_t {
    kTx = 0u,  /* Transmit only (TXDATA0..7, MTXCNT) */
    kTrx = 1u, /* Combined: MRXADDR(W) + MRXRADDR -> Sr -> MRXADDR(R) + RX */
    kRx = 2u,  /* Receive only (continuation chunks, no address phase) */
    kRrx = 3u, /* Receive with slave address: MRXADDR(R) + RX */
};

enum class Status : int {
    kOk = 0,
    kInvalidArg = 1,
    kNotReady = 2,
    kNak = 3,
    kTimeout = 4,
};

constexpr const char *status_name(Status s) noexcept {
    switch (s) {
    case Status::kOk:
        return "ok";
    case Status::kInvalidArg:
        return "invalid-arg";
    case Status::kNotReady:
        return "not-ready";
    case Status::kNak:
        return "nak";
    case Status::kTimeout:
        return "timeout";
    }
    return "unknown";
}

constexpr uint32_t mode_bits(Mode m) noexcept {
    return (static_cast<uint32_t>(m) << kConModeShift) & kConModeMask;
}

/* Compute I2C_CLKDIV = (clkdivh << 16) | clkdivl for target SCL <= bus_hz.
 * TRM formula: f_scl = pclk_hz / (8 * (clkdivl + 1 + clkdivh + 1)).
 * Returns 0 on invalid (zero) clocks. */
constexpr uint32_t compute_clkdiv(uint32_t pclk_hz, uint32_t bus_hz) noexcept {
    if (pclk_hz == 0u || bus_hz == 0u) return 0u;
    const uint64_t denom = 8ULL * static_cast<uint64_t>(bus_hz);
    uint64_t total = (static_cast<uint64_t>(pclk_hz) + denom - 1ULL) / denom;
    if (total < 2ULL) total = 2ULL;
    uint64_t low = (total + 1ULL) / 2ULL;
    uint64_t high = total - low;
    if (high < 1ULL) high = 1ULL;
    uint64_t divl = low - 1ULL;
    uint64_t divh = high - 1ULL;
    if (divl > 0xFFFFULL) divl = 0xFFFFULL;
    if (divh > 0xFFFFULL) divh = 0xFFFFULL;
    return static_cast<uint32_t>((divh << 16) | divl);
}

constexpr uint32_t encode_mrxaddr(uint8_t addr7, bool read_bit) noexcept {
    const uint32_t byte0 = (static_cast<uint32_t>(addr7 & kMaxAddr7) << 1) | (read_bit ? 1u : 0u);
    return kAddrByte0Valid | byte0;
}

constexpr uint32_t encode_mrxraddr(const uint8_t *reg, uint32_t reg_len) noexcept {
    if (!reg || reg_len == 0u || reg_len > kMaxRegAddrBytes) return 0u;
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < reg_len; ++i) {
        v |= static_cast<uint32_t>(reg[i]) << (i * 8u);
        v |= 1u << (24u + i);
    }
    return v;
}

constexpr uint32_t pack_tx_word(const uint8_t *bytes, uint32_t len, uint32_t word_index) noexcept {
    const uint32_t base = word_index * 4u;
    uint32_t word = 0u;
    for (uint32_t b = 0u; b < 4u && base + b < len; ++b) {
        word |= static_cast<uint32_t>(bytes[base + b]) << (b * 8u);
    }
    return word;
}

inline void unpack_rx_word(uint32_t word, uint8_t *out, uint32_t len, uint32_t word_index) noexcept {
    const uint32_t base = word_index * 4u;
    for (uint32_t b = 0u; b < 4u && base + b < len; ++b) {
        out[base + b] = static_cast<uint8_t>((word >> (b * 8u)) & 0xFFu);
    }
}

/* Polled Rockchip I2C master state machine. Caller provides synchronization. */
template <class Mmio, class DelayUs> class Controller {
  public:
    constexpr Controller() noexcept = default;

    Status init(Mmio *mmio, DelayUs delay_us, uint32_t pclk_hz = kDefaultPclkHz, uint32_t bus_hz = 0u,
                uint32_t timeout_us = kDefaultTimeoutUs) noexcept {
        ready_ = false;
        if (!mmio || !mmio->valid() || timeout_us == 0u) return Status::kInvalidArg;

        const uint32_t con = mmio->rd32(kRegCon);
        if (con == 0xFFFFFFFFu) return Status::kNotReady;

        mmio_ = mmio;
        delay_us_ = delay_us;
        timeout_us_ = timeout_us;
        version_ = static_cast<uint16_t>(con >> kConVersionShift);
        timing_bits_ = con & kConTimingMask;

        /* Quiesce before programming clock divisor. */
        mmio_->wr32(kRegIen, 0u);
        mmio_->wr32(kRegIpd, kIpdAll);
        mmio_->wr32(kRegCon, timing_bits_);

        uint32_t clkdiv = 0u;
        if (bus_hz != 0u) {
            clkdiv = compute_clkdiv(pclk_hz, bus_hz);
            if (clkdiv == 0u) return Status::kInvalidArg;
            mmio_->wr32(kRegClkdiv, clkdiv);
        } else {
            clkdiv = mmio_->rd32(kRegClkdiv);
            if (clkdiv == 0u) {
                const uint32_t fallback_pclk = (pclk_hz != 0u) ? pclk_hz : kDefaultPclkHz;
                clkdiv = compute_clkdiv(fallback_pclk, kStandardBusHz);
                mmio_->wr32(kRegClkdiv, clkdiv);
            }
        }

        clkdiv_ = clkdiv;
        ready_ = true;
        return Status::kOk;
    }

    bool ready() const noexcept { return ready_; }
    uint16_t version() const noexcept { return version_; }
    uint32_t clkdiv() const noexcept { return clkdiv_; }

    void quiesce() noexcept {
        if (mmio_ && mmio_->valid()) {
            mmio_->wr32(kRegIen, 0u);
            mmio_->wr32(kRegIpd, kIpdAll);
            mmio_->wr32(kRegCon, timing_bits_);
        }
        ready_ = false;
    }

    Status probe(uint8_t addr7) noexcept { return write(addr7, nullptr, 0u); }

    Status write(uint8_t addr7, const uint8_t *data, uint32_t len) noexcept {
        return write_parts(addr7, nullptr, 0u, data, len);
    }

    Status write_reg(uint8_t addr7, const uint8_t *reg, uint32_t reg_len, const uint8_t *data,
                     uint32_t len) noexcept {
        if (!reg || reg_len == 0u) return Status::kInvalidArg;
        return write_parts(addr7, reg, reg_len, data, len);
    }

    Status read_reg(uint8_t addr7, const uint8_t *reg, uint32_t reg_len, uint8_t *out,
                    uint32_t len) noexcept {
        if (!ready_) return Status::kNotReady;
        if (addr7 > kMaxAddr7 || !reg || reg_len == 0u || reg_len > kMaxRegAddrBytes || !out || len == 0u) {
            return Status::kInvalidArg;
        }
        return read_impl(addr7, Mode::kTrx, reg, reg_len, out, len);
    }

    Status read(uint8_t addr7, uint8_t *out, uint32_t len) noexcept {
        if (!ready_) return Status::kNotReady;
        if (addr7 > kMaxAddr7 || !out || len == 0u) return Status::kInvalidArg;
        return read_impl(addr7, Mode::kRrx, nullptr, 0u, out, len);
    }

  private:
    uint32_t base_con(Mode mode, bool last_ack) const noexcept {
        return timing_bits_ | kConEn | mode_bits(mode) | kConAct2Nak | (last_ack ? kConLastAck : 0u);
    }

    Status poll_ipd(uint32_t wait_mask, uint32_t &out_ipd) noexcept {
        const uint32_t max_iters = (timeout_us_ + kPollStepUs - 1u) / kPollStepUs;
        for (uint32_t i = 0u; i <= max_iters; ++i) {
            const uint32_t ipd = mmio_->rd32(kRegIpd);
            if ((ipd & wait_mask) != 0u) {
                out_ipd = ipd;
                return Status::kOk;
            }
            if (i < max_iters) delay_us_(kPollStepUs);
        }
        out_ipd = mmio_->rd32(kRegIpd);
        return Status::kTimeout;
    }

    Status send_start(Mode mode, bool last_ack) noexcept {
        mmio_->wr32(kRegIen, 0u);
        mmio_->wr32(kRegIpd, kIpdAll);
        const uint32_t con = base_con(mode, last_ack);
        mmio_->wr32(kRegCon, con | kConStart);
        uint32_t ipd = 0u;
        const Status st = poll_ipd(kIpdStart, ipd);
        mmio_->wr32(kRegIpd, kIpdStart);
        mmio_->wr32(kRegCon, con);
        return st;
    }

    Status send_stop() noexcept {
        mmio_->wr32(kRegIpd, kIpdAll);
        mmio_->wr32(kRegCon, timing_bits_ | kConEn | kConStop);
        uint32_t ipd = 0u;
        const Status st = poll_ipd(kIpdStop, ipd);
        mmio_->wr32(kRegIpd, kIpdStop);
        mmio_->wr32(kRegCon, timing_bits_);
        return st;
    }

    Status finish(Status xfer_status) noexcept {
        const Status stop_status = send_stop();
        return (xfer_status != Status::kOk) ? xfer_status : stop_status;
    }

    Status write_parts(uint8_t addr7, const uint8_t *prefix, uint32_t prefix_len, const uint8_t *data,
                       uint32_t len) noexcept {
        if (!ready_) return Status::kNotReady;
        if (addr7 > kMaxAddr7) return Status::kInvalidArg;
        if ((prefix_len > 0u && !prefix) || (len > 0u && !data)) return Status::kInvalidArg;

        const uint64_t total64 = 1ULL + static_cast<uint64_t>(prefix_len) + static_cast<uint64_t>(len);
        if (total64 > 0xFFFFFFFFULL) return Status::kInvalidArg;

        const Status start_st = send_start(Mode::kTx, false);
        if (start_st != Status::kOk) return finish(start_st);

        const uint8_t addr_byte = static_cast<uint8_t>((addr7 & kMaxAddr7) << 1);
        uint64_t stream_pos = 0ULL;
        while (stream_pos < total64) {
            const uint32_t remain = static_cast<uint32_t>(total64 - stream_pos);
            const uint32_t chunk = (remain < kMaxChunkBytes) ? remain : kMaxChunkBytes;

            uint8_t buf[kMaxChunkBytes]{};
            for (uint32_t i = 0u; i < chunk; ++i) {
                const uint64_t idx = stream_pos + i;
                if (idx == 0ULL) {
                    buf[i] = addr_byte;
                } else if (idx - 1ULL < prefix_len) {
                    buf[i] = prefix[idx - 1ULL];
                } else {
                    buf[i] = data[idx - 1ULL - prefix_len];
                }
            }

            const uint32_t words = (chunk + 3u) / 4u;
            for (uint32_t w = 0u; w < words; ++w) {
                mmio_->wr32(kRegTxData0 + w * 4u, pack_tx_word(buf, chunk, w));
            }

            mmio_->wr32(kRegIpd, kIpdAll);
            mmio_->wr32(kRegMtxCnt, chunk);

            uint32_t ipd = 0u;
            const Status st = poll_ipd(kIpdMbtf | kIpdNakRcv, ipd);
            mmio_->wr32(kRegIpd, ipd & (kIpdMbtf | kIpdNakRcv));
            if (st != Status::kOk) return finish(st);
            if ((ipd & kIpdNakRcv) != 0u) return finish(Status::kNak);

            stream_pos += chunk;
        }
        return finish(Status::kOk);
    }

    Status read_impl(uint8_t addr7, Mode first_mode, const uint8_t *reg, uint32_t reg_len, uint8_t *out,
                     uint32_t len) noexcept {
        uint32_t offset = 0u;
        bool first = true;
        while (offset < len) {
            const uint32_t remain = len - offset;
            const uint32_t chunk = (remain < kMaxChunkBytes) ? remain : kMaxChunkBytes;
            const bool is_last = (offset + chunk == len);

            if (first) {
                const bool read_bit = (first_mode == Mode::kRrx);
                mmio_->wr32(kRegMrxAddr, encode_mrxaddr(addr7, read_bit));
                mmio_->wr32(kRegMrxRaddr, (reg_len > 0u) ? encode_mrxraddr(reg, reg_len) : 0u);
                const Status start_st = send_start(first_mode, is_last);
                if (start_st != Status::kOk) return finish(start_st);
                first = false;
            } else {
                mmio_->wr32(kRegCon, base_con(Mode::kRx, is_last));
            }

            mmio_->wr32(kRegIpd, kIpdAll);
            mmio_->wr32(kRegMrxCnt, chunk);

            uint32_t ipd = 0u;
            const Status st = poll_ipd(kIpdMbrf | kIpdNakRcv, ipd);
            mmio_->wr32(kRegIpd, ipd & (kIpdMbrf | kIpdNakRcv));
            if (st != Status::kOk) return finish(st);
            if ((ipd & kIpdNakRcv) != 0u) return finish(Status::kNak);

            const uint32_t words = (chunk + 3u) / 4u;
            for (uint32_t w = 0u; w < words; ++w) {
                unpack_rx_word(mmio_->rd32(kRegRxData0 + w * 4u), out + offset, chunk, w);
            }
            offset += chunk;
        }
        return finish(Status::kOk);
    }

    Mmio *mmio_ = nullptr;
    DelayUs delay_us_{};
    uint32_t timeout_us_ = kDefaultTimeoutUs;
    uint32_t timing_bits_ = 0u;
    uint32_t clkdiv_ = 0u;
    uint16_t version_ = 0u;
    bool ready_ = false;
};

} // namespace malum::rk3588_i2c
