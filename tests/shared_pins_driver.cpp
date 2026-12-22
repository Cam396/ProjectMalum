// SPDX-License-Identifier: MIT
/* Host test: the activity LED must not undo a change of the SD card's supply. Both are bits of one GPIO
 * register, written from two threads. The mock register runs the other driver between a read and the write
 * that follows it, unless the shared lock is held. test_shared_pins.py cuts the functions out of the drivers. */

#include <cstdint>
#include <cstdio>

#include "led_bcm2712.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using malum::led::kAct;
using malum::led::level;
constexpr uint32_t kData = 4u, kGioData = 4u, kGioIoDir = 8u;

uint32_t g_register[4];
bool g_locked;
void (*g_other)(); /* the other thread, waiting to run */

void let_other_run() {
    if (g_locked || !g_other) return;
    auto *run = g_other;
    g_other = nullptr;
    run();
}

struct MmioRegion {
    bool valid() const { return true; }
    uint32_t rd32(uint32_t off) const {
        const uint32_t v = g_register[off / 4u];
        if (off == kData) let_other_run();
        return v;
    }
    void wr32(uint32_t off, uint32_t v) const { g_register[off / 4u] = v; }
};

struct IOSimpleLock {
} g_simple;
IOSimpleLock *kpi_IOSimpleLockAlloc() {
    return &g_simple;
}
void kpi_IOSimpleLockLock(IOSimpleLock *) {
    CHECK(!g_locked);
    g_locked = true;
}
void kpi_IOSimpleLockUnlock(IOSimpleLock *) {
    g_locked = false;
    let_other_run();
}

namespace radio {
#include "radio_pins.inc"
}

MmioRegion gio;
bool idle_high = false;
struct {
    MmioRegion gio_aon;
} g_ctl;

#include "shared_pins.inc"

void card_off() {
    gio_set_sd_rails(false, false);
}
void led_dark() {
    drive(true);
}

} // namespace

int main() {
    radio::init_pins();
    constexpr uint32_t kOther = 1u << 20;

    g_register[1] = kOther | kPinVccEn | kPinIo1v8;
    g_other = card_off;
    drive(true);
    CHECK(g_register[1] == (kOther | kAct)); /* the card is off, the LED dark, nothing else moved */

    g_register[1] = kOther;
    g_register[2] = ~0u;
    g_other = led_dark;
    gio_set_sd_rails(true, true);
    CHECK(g_register[1] == (kOther | kAct | kPinVccEn | kPinIo1v8));
    CHECK(g_register[2] == ~(kPinVccEn | kPinIo1v8));
    CHECK(!g_other && !g_locked);

    if (g_failures) return 1;
    std::puts("shared pins: OK");
    return 0;
}
