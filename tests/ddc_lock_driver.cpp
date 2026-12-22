// SPDX-License-Identifier: MIT
/* Host test for the lock around HDMI control bus transfers. Two threads use the driver's own functions (cut out
 * of vc_mailbox.cpp by test_ddc_lock.py) on one model bus controller: one reads the EDID, as the hot-plug
 * check does, the other writes the scrambling setting, as a mode change does. */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {

struct IOLock {
    std::mutex m;
};
IOLock g_the_lock, *g_ddc_lock = &g_the_lock;
namespace platform {
struct ScopedIoLock {
    IOLock *lock;
    explicit ScopedIoLock(IOLock *l) : lock(l) { lock->m.lock(); }
    ~ScopedIoLock() { lock->m.unlock(); }
};
} // namespace platform

uint64_t now_usec() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}
void udelay(uint32_t) {
    std::this_thread::yield();
}

/* The controller: a transfer starts with the enable bit and is done after a few looks at the status. */
struct Bus {
    std::mutex m;
    uint32_t reg[0x60 / 4];
    int looks_left;
    uint8_t offset; /* the EDID byte the display sends next */
    std::atomic<int> scdc_good, scdc_bad;
} g_bus;
struct MmioRegion {
    void wr32(uint32_t at, uint32_t value) const;
    uint32_t rd32(uint32_t at) const;
};
bool ddc_region(uint32_t port, MmioRegion &out);

#include "ddc.inc"

void MmioRegion::wr32(uint32_t at, uint32_t value) const {
    std::lock_guard guard(g_bus.m);
    g_bus.reg[at / 4] = value & ~(at == kBscRegIicEn ? kBscIicIntrp : 0u);
    if (at == kBscRegIicEn && (value & kBscIicEnable)) g_bus.looks_left = 3;
}
uint32_t MmioRegion::rd32(uint32_t at) const {
    std::lock_guard guard(g_bus.m);
    auto &r = g_bus.reg;
    if (at != kBscRegIicEn || !(r[at / 4] & kBscIicEnable) || (r[at / 4] & kBscIicIntrp)) return r[at / 4];
    if (g_bus.looks_left-- > 0) return r[at / 4];
    const uint32_t chip = r[kBscRegChipAddr / 4], count = r[kBscRegCnt / 4], data = r[kBscRegDataIn0 / 4];
    if (chip == 0x54u << 1) {
        const bool good = count == 2u && data == 0x0320u && (r[kBscRegCtl / 4] & 1u) == 0u;
        ++(good ? g_bus.scdc_good : g_bus.scdc_bad);
    } else if (chip == 0x50u << 1) {
        g_bus.offset = static_cast<uint8_t>(data);
    } else {
        for (uint32_t i = 0; i < 8u; ++i)
            r[kBscRegDataOut0 / 4 + i] = (g_bus.offset + i * 4u) * 0x01010101u + 0x03020100u;
    }
    return r[at / 4] |= kBscIicIntrp;
}
bool ddc_region(uint32_t port, MmioRegion &) {
    return port == 0u;
}

} // namespace

int main() {
    constexpr int kRounds = 400;
    int wrote = 0, read = 0;
    std::thread mode_change([&] {
        for (int i = 0; i < kRounds; ++i)
            wrote += scdc_write(0u, 0x20u, 0x03u);
    });
    for (int i = 0; i < kRounds; ++i) {
        uint8_t block[128]{};
        uint32_t st = 0;
        bool good = bsc_ddc_read_block({}, 0u, block, &st);
        for (uint32_t b = 0; b < sizeof(block); ++b)
            good = good && block[b] == b;
        read += good;
    }
    mode_change.join();
    std::printf("ddc lock: %d/%d EDID blocks, %d/%d SCDC writes, %d at the display, %d damaged\n", read,
                kRounds, wrote, kRounds, g_bus.scdc_good.load(), g_bus.scdc_bad.load());
    if (read == kRounds && wrote == kRounds && g_bus.scdc_good == kRounds && !g_bus.scdc_bad) return 0;
    std::fprintf(stderr, "FAIL transfers disturbed each other\n");
    return 1;
}
