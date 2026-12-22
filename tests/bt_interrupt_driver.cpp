// SPDX-License-Identifier: MIT
/* Host test: a Bluetooth serial read that is waiting for data ends when its thread is interrupted. It compiles
 * the driver's own read function (cut out by test_bt_interrupt.py) against a mock IOLockSleep that returns what
 * XNU returns: THREAD_AWAKENED 0, THREAD_TIMED_OUT 1, THREAD_INTERRUPTED 2. */

#include <cstdint>
#include <cstdio>

namespace {

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnNotOpen = 2, kIOReturnAborted = 3;
constexpr uint32_t kRxRingSize = 16u, kThreadAbortsafe = 2u;
constexpr uint32_t kPdSRxqEmpty = 1u, kPdSRxqFull = 2u, kPdSRxqHighWater = 4u;

struct IOLock {
} g_lock;
int g_held, g_sleeps, g_wait_result;

struct BtUartService {
    IOLock *lock = &g_lock;
    bool acquired = true, active = true;
    uint32_t rx_count = 0u, rx_head = 0u, rx_chan = 0u, port_state = 0u;
    uint8_t rx_buf[kRxRingSize] = {};
    struct Port {
        struct {
            uint32_t count() const { return 0u; }
        } rx;
    } p, *port = &p;
} g_port;

void kpi_IOLockLock(IOLock *) {
    ++g_held;
}
void kpi_IOLockUnlock(IOLock *) {
    --g_held;
}
int kpi_IOLockSleep(IOLock *, void *, uint32_t) {
    if (++g_sleeps == 3) g_port.active = false; /* end the test if the driver goes on waiting */
    return g_wait_result;
}
void wake_worker(BtUartService *) {}

#include "bt_interrupt.inc"

int failed(const char *what) {
    std::fprintf(stderr, "FAIL %s: sleeps=%d held=%d\n", what, g_sleeps, g_held);
    return 1;
}

} // namespace

int main() {
    uint8_t buf[4];
    uint32_t got = 9u;
    g_wait_result = 2;
    if (bt_dequeue_data(&g_port, buf, 4u, &got, 1u) != kIOReturnAborted || g_sleeps != 1 || g_held || got)
        return failed("an interrupted wait goes on");
    g_sleeps = 0;
    g_wait_result = 0;
    if (bt_dequeue_data(&g_port, buf, 4u, &got, 1u) != kIOReturnNotOpen || g_sleeps != 3 || g_held)
        return failed("a wakeup ends the read");
    std::puts("bluetooth interrupted read: OK");
    return 0;
}
