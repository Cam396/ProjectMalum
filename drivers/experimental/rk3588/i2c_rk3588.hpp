// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

namespace malum::i2c {

// One owner, one target. Page references are to RK3588 TRM Part 1 V1.0.
template <typename Regs, void (*Delay)(uint32_t)> class Master {
  public:
    Regs regs{};

    void init() noexcept {
        regs.wr32(kControl, 0);
        regs.wr32(kInterrupts, 0);
        // pp.1492,1496: 200 MHz / (8 * (125 + 125)) = 100 kHz.
        regs.wr32(kDivider, 124u << 16 | 124u);
    }

    template <unsigned N> bool write(uint8_t reg, const uint8_t (&data)[N]) noexcept {
        static_assert(N == 1 || N == 7);
        bool ok = start(kOn | kNakEnds);
        if (ok) {
            // pp.1492,1499-1500: low byte first, including the write address.
            uint32_t word = kWrite | uint32_t{reg} << 8;
            for (unsigned i = 2; i < N + 2; ++i) {
                word |= uint32_t{data[i - 2]} << (8 * (i % 4));
                if (i % 4 == 3 || i == N + 1) {
                    regs.wr32(kSendData + 4 * (i / 4), word);
                    word = 0;
                }
            }
            regs.wr32(kSendCount, N + 2);
            ok = wait(kSent, kDataUs);
        }
        return stop() && ok;
    }

    template <unsigned N> bool read(uint8_t reg, uint8_t (&data)[N]) noexcept {
        static_assert(N == 1 || N == 7);
        bool ok = start(kOn | kNakEnds | kAddressThenReceive | kRefuseLast);
        uint32_t words[2]{};
        if (ok) {
            // pp.1492-93,1510: mode 01 supplies both directions across the restart.
            regs.wr32(kDeviceAddress, kValid | kRead);
            regs.wr32(kRegisterAddress, kValid | reg);
            regs.wr32(kReceiveCount, N);
            ok = wait(kReceived, kDataUs);
            if (ok) {
                words[0] = regs.rd32(kReceiveData);
                if constexpr (N > 4) words[1] = regs.rd32(kReceiveData + 4);
            }
        }
        if (!stop() || !ok) return false;
        for (unsigned i = 0; i < N; ++i)
            data[i] = static_cast<uint8_t>(words[i / 4] >> (8 * (i % 4)));
        return true;
    }

  private:
    // PCF8563 rev. 11.1 pp.2-3. No caller selects a device on this shared bus.
    static constexpr uint32_t kWrite = 0xA2, kRead = 0xA3;
    // Our budgets: even the 10-byte combined read needs only 90 SCL cycles plus framing.
    static constexpr uint32_t kBusUs = 1000, kDataUs = 5000, kPollUs = 10;

    // pp.1495-96
    static constexpr uint32_t kControl = 0x00, kDivider = 0x04;
    static constexpr uint32_t kOn = 1u << 0, kAddressThenReceive = 1u << 1, kStart = 1u << 3, kStop = 1u << 4,
                              kRefuseLast = 1u << 5, kNakEnds = 1u << 6;
    // pp.1496-97
    static constexpr uint32_t kDeviceAddress = 0x08, kRegisterAddress = 0x0C, kValid = 1u << 24,
                              kSendCount = 0x10, kReceiveCount = 0x14;
    // pp.1497-99
    static constexpr uint32_t kInterrupts = 0x18, kEvents = 0x1C;
    static constexpr uint32_t kSent = 1u << 2, kReceived = 1u << 3, kStarted = 1u << 4, kStopped = 1u << 5,
                              kNak = 1u << 6, kAllEvents = 0xFF;
    // pp.1499-1500
    static constexpr uint32_t kSendData = 0x100, kReceiveData = 0x200;

    bool wait(uint32_t wanted, uint32_t limit_us) noexcept {
        for (uint32_t waited = 0;; waited += kPollUs) {
            const uint32_t events = regs.rd32(kEvents);
            if (events & wanted) return !(events & kNak);
            if (waited >= limit_us || (wanted != kStopped && (events & kNak))) return false;
            Delay(kPollUs);
        }
    }

    bool start(uint32_t control) noexcept {
        regs.wr32(kEvents, kAllEvents);
        regs.wr32(kControl, control);
        regs.wr32(kControl, control | kStart);
        const bool started = wait(kStarted, kBusUs);
        regs.wr32(kControl, control);
        return started;
    }

    // Attempt STOP even on timeout. A late NAK still counts as failure.
    bool stop() noexcept {
        regs.wr32(kControl, kOn | kStop);
        const bool stopped = wait(kStopped, kBusUs);
        regs.wr32(kControl, 0);
        return stopped;
    }
};

} // namespace malum::i2c
