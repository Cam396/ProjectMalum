// Connection changes that an IOMobileFramebuffer client missed. test_missed_hotplug.py takes the functions of
// display_bcm2712.cpp as they are (missed_hotplug.inc); clients, lock and messages are models.
#include "display_hotplug.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum::display {

using IOReturn = int32_t;
using task_t = void *;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNotReady = 1, kQueueFull = 2;

struct Lock {
    bool held = false;
};
Lock g_lock;
Lock *g_notify_lock = &g_lock;
void kpi_IOLockLock(Lock *l) noexcept {
    CHECK(!l->held);
    l->held = true;
}
void kpi_IOLockUnlock(Lock *l) noexcept {
    CHECK(l->held);
    l->held = false;
}

struct DisplayState {
    uint64_t digital_out_state = 0u;
    bool secondary = false;
};
struct MfbUcState {
    DisplayState *display;
    hotplug::KnownState known;
    unsigned messages;
    uint64_t last;
};
MfbUcState *uc_state(void *self) noexcept {
    return static_cast<MfbUcState *>(self);
}

hotplug::NotifyTable<void> g_notify{};
uint32_t g_notify_logs = 0u;
bool g_full = false; // the clients' queues take no message

void kpi_IOUserClient_setAsyncReference64(uint64_t ref[8], void *, uint64_t callback, uint64_t refcon,
                                          task_t) noexcept {
    ref[1] = callback;
    ref[2] = refcon; // here: the client itself
}
IOReturn kpi_IOUserClient_sendAsyncResult64WithOptions(uint64_t *ref, IOReturn, uint64_t *args, uint32_t n,
                                                       uint32_t) noexcept {
    CHECK(g_lock.held && n == 2u && ref[1]);
    if (g_full) return kQueueFull;
    auto *client = reinterpret_cast<MfbUcState *>(ref[2]);
    ++client->messages;
    client->last = args[0] | (args[1] << 32);
    return kIOReturnSuccess;
}
void frame_info_start() noexcept {}
void resend_hotplug_locked() noexcept;
template <class... A> void klog(const char *, A...) noexcept {}

#include "missed_hotplug.inc"

void watch_round() noexcept {
    kpi_IOLockLock(g_notify_lock);
    resend_hotplug_locked();
    kpi_IOLockUnlock(g_notify_lock);
}
void change(DisplayState &d, uint64_t state) noexcept {
    d.digital_out_state = state;
    send_hotplug(d, state);
}
void read_state(MfbUcState &c) noexcept { // external method 25
    c.known.learned(c.display->digital_out_state);
}
int g_port;
void add_port(MfbUcState &c) noexcept {
    CHECK(g_notify.register_port(&c, hotplug::kNotifyHotPlug, static_cast<void *>(&g_port), [](void *) {}) ==
          0);
}
void arm(MfbUcState &c) noexcept {
    CHECK(mfb_uc_set_notify(&c, nullptr, 0x1000u, reinterpret_cast<uintptr_t>(&c), hotplug::kNotifyHotPlug) ==
          kIOReturnSuccess);
}

void run() {
    DisplayState first{}, second{0u, true};
    MfbUcState a{&first, {}, 0u, 9u}, b{&second, {}, 0u, 9u}, quiet{&first, {}, 0u, 9u};

    // Reads "no display"; the monitor comes up; only then is the callout armed.
    read_state(a);
    add_port(a);
    change(first, 1u);
    CHECK(a.messages == 0u);
    arm(a);
    CHECK(a.messages == 1u && a.last == 1u);
    watch_round();
    arm(a);
    CHECK(a.messages == 1u); // told once

    // A normal change is sent once, and only to the clients of that display.
    read_state(b);
    add_port(b);
    arm(b);
    CHECK(b.messages == 0u);
    change(first, 0u);
    watch_round();
    CHECK(a.messages == 2u && a.last == 0u && b.messages == 0u);
    change(second, 1u);
    watch_round();
    CHECK(b.messages == 1u && b.last == 1u && a.messages == 2u);

    // A full queue drops the message: repeated until it arrives, with the state of that time.
    g_full = true;
    change(first, 1u);
    watch_round();
    CHECK(a.messages == 2u);
    g_full = false;
    watch_round();
    watch_round();
    CHECK(a.messages == 3u && a.last == 1u);
    // New modes with an unchanged state are dropped and repeated as well.
    g_full = true;
    change(first, 1u);
    g_full = false;
    watch_round();
    watch_round();
    CHECK(a.messages == 4u && b.messages == 1u);

    // A client that never asked for the state gets no message for arming.
    add_port(quiet);
    arm(quiet);
    watch_round();
    CHECK(quiet.messages == 0u);
    change(first, 0u);
    CHECK(quiet.messages == 1u && a.messages == 5u);
}

} // namespace malum::display

int main() {
    malum::display::run();
    std::puts("missed_hotplug: ok");
}
