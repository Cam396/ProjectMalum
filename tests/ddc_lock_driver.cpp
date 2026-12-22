// SPDX-License-Identifier: MIT
/* Host test for the lock around HDMI control bus transfers. Two threads use the driver's own functions (cut out
 * of hdmi_ddc.cpp by test_ddc_lock.py) on one model bus controller: one reads the EDID, as the hot-plug
 * check does, the other writes the scrambling setting, as a mode change does. Then one thread reads a display
 * with more than two EDID blocks. */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

#include "display_edid.hpp"

namespace {

using malum::mbox::edid_sum_ok;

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
void klog(const char *, ...) {}
void mem_zero(void *p, size_t n) {
    __builtin_memset(p, 0, n);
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
    uint32_t segment;
    bool no_segments;    /* an old display: nobody answers at the segment's address */
    const uint8_t *edid; /* what the display holds, or a counter */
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
    } else if (chip == 0x30u << 1) {
        if (g_bus.no_segments) return r[at / 4] |= kBscIicIntrp | kBscIicNoAck;
        g_bus.segment = data;
    } else if (chip == 0x50u << 1) {
        g_bus.offset = static_cast<uint8_t>(data);
    } else if (g_bus.edid) {
        __builtin_memcpy(&r[kBscRegDataOut0 / 4], g_bus.edid + g_bus.segment * 256u + g_bus.offset, 32u);
    } else {
        for (uint32_t i = 0; i < 8u; ++i)
            r[kBscRegDataOut0 / 4 + i] = (g_bus.offset + i * 4u) * 0x01010101u + 0x03020100u;
    }
    /* the display forgets the segment at a STOP */
    if (!(r[at / 4] & kBscIicNoStop)) g_bus.segment = 0u;
    return r[at / 4] |= kBscIicIntrp;
}
bool ddc_region(uint32_t port, MmioRegion &) {
    return port == 0u;
}

} // namespace

/* The length that is read, or 0 if the bytes are not the display's. */
static uint32_t read_all(const uint8_t *edid, bool no_segments = false) {
    g_bus.edid = edid;
    g_bus.no_segments = no_segments;
    uint8_t got[malum::mbox::kEdidMaxBytes]{};
    uint32_t st = 0u;
    if (!bsc_ddc_read_block({}, 0u, got, &st) || !bsc_ddc_read_block({}, 128u, got + 128u, &st)) return 0u;
    const uint32_t length = read_more_blocks({}, 0u, got);
    for (uint32_t i = 0u; i < sizeof(got); ++i)
        if (got[i] != (i < length ? edid[i] : 0u)) return 0u;
    return length;
}

static bool more_blocks() {
    uint8_t edid[4 * 128];
    const auto sum = [&](uint32_t n) {
        uint8_t *const b = edid + n * 128u;
        b[127] = 0u;
        for (uint32_t i = 0u; i < 127u; ++i)
            b[127] = static_cast<uint8_t>(b[127] - b[i]);
    };
    for (uint32_t i = 0u; i < sizeof(edid); ++i)
        edid[i] = static_cast<uint8_t>(i * 7u + i / 128u + 1u);
    edid[0] = 0u;
    edid[126] = 3u;
    for (uint32_t n = 0u; n < 4u; ++n)
        sum(n);
    bool ok = read_all(edid) == 512u;
    ok = ok && read_all(edid, true) == 256u; /* no segments */
    edid[3 * 128 + 5] ^= 1u;                 /* the last block is damaged */
    ok = ok && read_all(edid) == 384u;
    edid[126] = 1u;
    ok = ok && read_all(edid) == 256u;
    /* one extension for old readers, two in truth */
    const uint8_t announced[] = {0x02, 0x03, 0x4f, 0xf1, 0xe2, 0x78, 0x02};
    __builtin_memcpy(edid + 128, announced, sizeof(announced));
    return ok && read_all(edid) == 384u;
}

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
    if (!more_blocks()) {
        std::fprintf(stderr, "FAIL EDID blocks after the second\n");
        return 1;
    }
    if (read == kRounds && wrote == kRounds && g_bus.scdc_good == kRounds && !g_bus.scdc_bad) return 0;
    std::fprintf(stderr, "FAIL transfers disturbed each other\n");
    return 1;
}
