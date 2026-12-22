// SPDX-License-Identifier: MIT
/* Host test: who owns the Bluetooth serial port when it is closed while an open still prepares the controller.
 * It compiles the driver's own acquire and release functions (cut out of bluetooth_cyw43455.cpp by
 * test_bluetooth.py). Preparing takes the lock away for a while, so the test acts from there. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnExclusiveAccess = 1, kIOReturnAborted = 2,
                   kIOReturnNotReady = 3, kIOReturnNotOpen = 4;
constexpr int kThreadAbortsafe = 2, kThreadInterrupted = 2;
constexpr uint32_t kPdSAcquired = 1u, kPdSActive = 2u;

struct IOLock {
    bool held;
};
void kpi_IOLockLock(IOLock *l) {
    CHECK(!l->held);
    l->held = true;
}
void kpi_IOLockUnlock(IOLock *l) {
    CHECK(l->held);
    l->held = false;
}
int kpi_IOLockSleep(IOLock *, void *, int) {
    CHECK(!"sleeps");
    return kThreadInterrupted;
}
uint32_t *g_woken;
void kpi_IOLockWakeup(IOLock *, uint32_t *channel, bool) {
    g_woken = channel;
}
void kpi_proc_selfname(char *name, int size) {
    std::snprintf(name, static_cast<size_t>(size), "bluetoothd");
}
void mem_zero(void *p, size_t n) {
    std::memset(p, 0, n);
}
bool str_eq(const char *a, const char *b) {
    return !std::strcmp(a, b);
}
template <typename... A> void klog(const char *, A...) {}

struct BtUartService {
    IOLock *lock;
    bool acquired, active, preparing, is_bluetool, resync;
    uint32_t acquire_chan, state_chan, rx_chan, tx_chan, port_state, bt_cmd_len, tx_count;
    uint64_t total_tx_bytes, total_rx_bytes;
    void *irq_nub;
    struct {
    } receiver, sent;
    struct {
        void open() {}
    } sco;
};
void clear_rings_locked(BtUartService *) {}
void stop_uart_locked(BtUartService *, bool) {}
void wake_worker(BtUartService *) {}
bool relay_uart_interrupt(bool) {
    return true;
}

int g_preparing, g_most_preparing;
bool g_close_during, g_answers;
bool resync_chip(BtUartService *s);

#include "bluetooth_port.inc"

bool resync_chip(BtUartService *s) {
    if (++g_preparing > g_most_preparing) g_most_preparing = g_preparing;
    if (g_close_during) {
        g_close_during = false;
        CHECK(bt_release_port(s) == kIOReturnSuccess);
        /* The first open still talks to the controller: a second one must not start on the same UART. */
        CHECK(bt_acquire_port(s, false) == kIOReturnExclusiveAccess);
    }
    --g_preparing;
    return g_answers;
}

void closed_while_opening(bool answers) {
    IOLock lock{};
    BtUartService s{};
    s.lock = &lock;
    s.resync = true;
    g_answers = answers;
    g_close_during = true;
    g_most_preparing = 0;
    /* The port was closed meanwhile, so this open must not report that it owns it. */
    CHECK(bt_acquire_port(&s, true) == kIOReturnAborted);
    CHECK(g_most_preparing == 1);
    CHECK(!s.acquired && !s.preparing && !(s.port_state & kPdSAcquired) && !lock.held);
    CHECK(g_woken == &s.acquire_chan); /* others wait for the end of the preparation */
    g_answers = true;
    CHECK(bt_acquire_port(&s, false) == kIOReturnSuccess);
    CHECK(s.acquired && (s.port_state & kPdSAcquired) && !s.resync);
    CHECK(bt_acquire_port(&s, false) == kIOReturnExclusiveAccess);
    CHECK(bt_release_port(&s) == kIOReturnSuccess && bt_release_port(&s) == kIOReturnNotOpen);
}

} // namespace

int main() {
    closed_while_opening(true);
    closed_while_opening(false);
    if (g_failures) return 1;
    std::puts("bluetooth port: OK");
    return 0;
}
