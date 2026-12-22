// SPDX-License-Identifier: MIT
/* Host test for the SD driver's use of irq_wait.hpp. test_irq_wait.py cuts the functions out of the .cpp files;
 * the registers here are plain memory. */
#include "irq_wait.hpp"

#include <cstdio>
#include <functional>

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

struct OSObject {};
struct IOService {};

/* One thread: what the hardware does while the driver sleeps happens in g_asleep, on a clock that only moves there. */
uint64_t g_now;
int g_naps, g_polls;
std::function<void()> g_asleep;
struct FakeKernel {
    int woken;
    static bool may_sleep() { return true; }
    bool init() { return true; }
    uint64_t now_us() const { return g_now; }
    void pause(uint64_t) const {
        ++g_polls;
        g_now += 10u;
    }
    int lock() { return 0; }
    void unlock(int) {}
    uint32_t nap;
    bool prepare(void *, uint32_t us) {
        nap = us;
        woken = 0;
        return true;
    }
    void block() {
        ++g_naps;
        if (g_asleep) g_asleep();
        if (!woken) g_now += nap;
    }
    void wake(void *) { ++woken; }
};
using DeviceInterrupt = malum::InterruptWait<FakeKernel>;

namespace sd {
constexpr uint32_t kRegIntStatus = 0x30u, kRegIntSigEn = 0x38u;
struct Mmio {
    uint32_t status = 0u, signal = 0u;
    uint32_t rd32(uint32_t reg) { return reg == kRegIntStatus ? status : signal; }
    void wr32(uint32_t reg, uint32_t v);
};
struct {
    Mmio mmio;
} g_ctl;
DeviceInterrupt g_irq{};
bool g_wired = true;
void level();
#include "sd_wait.inc"
void level() {
    if (g_wired && (g_ctl.mmio.status & g_ctl.mmio.signal)) sd_interrupt(nullptr, nullptr, nullptr, 0);
}
void Mmio::wr32(uint32_t reg, uint32_t v) {
    if (reg == kRegIntStatus) {
        status &= ~v;
    } else {
        signal = v;
        level();
    }
}
void raise(uint32_t bits) {
    g_ctl.mmio.status |= bits;
    level();
}
void begin() {
    g_naps = g_polls = 0;
    g_ctl.mmio.status = 0u;
}
void run() {
    uint32_t st = 0u;
    begin();
    CHECK(g_irq.enable());
    for (const uint32_t bits : {0x2u, 0x00208000u}) { /* complete; data CRC error */
        begin();
        g_asleep = [&] { raise(bits); };
        const uint64_t start = g_now;
        CHECK(wait_transfer(st) && st == bits);
        CHECK(g_now - start < 1000u); /* woken, not found after a nap */
        CHECK(g_naps == 1 && g_ctl.mmio.signal == 0u);
        CHECK(g_ctl.mmio.status == bits); /* only the driver's own code clears it */
    }
    /* Command Complete comes first and must neither end the wait nor interrupt. */
    begin();
    g_asleep = [&] {
        if (g_naps == 1)
            raise(0x1u);
        else
            raise(0x2u);
    };
    CHECK(wait_transfer(st) && st == 0x3u && g_naps == 2);
    CHECK(g_irq.enabled());
    /* No completion at all: the same 4 s for everybody, then the driver's error path. */
    begin();
    g_asleep = nullptr;
    const uint64_t start = g_now;
    CHECK(!wait_transfer(st));
    CHECK(g_now - start >= 4000000u && g_now - start < 4100000u);
    CHECK(g_ctl.mmio.signal == 0u);
    /* A dead interrupt: right answers, then polling. */
    g_wired = false;
    for (int i = 0; i < 3; ++i) {
        begin();
        g_asleep = [&] { raise(0x2u); };
        CHECK(wait_transfer(st) && st == 0x2u);
    }
    CHECK(!g_irq.enabled());
}
} // namespace sd
} // namespace

int main() {
    sd::run();
    if (g_failures) return 1;
    std::puts("sd wait: OK");
    return 0;
}
