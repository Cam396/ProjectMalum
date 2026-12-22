// Drives display_scanout_ring.hpp against a model of the HVS6 list registers: three lists per output,
// LPTRS (armed head, written by the driver) and LACT (executing, takes the head at each frame start).
// Checks that a buffer handed out for drawing is never read by the model HVS until it is flipped,
// including when a frame start falls between the driver's register read and its LPTRS write.
#include "display_scanout_ring.hpp"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

using namespace malum::display::ring;

namespace {

struct Hvs {
    int active = -1, head = -1; // -1: the firmware's list, which scans buffer 0
    unsigned list_buffer[kLists] = {0, 0, 0};
    bool stopped = false;
    unsigned frames = 0, armed_at = 0;

    // A stopped channel reads nothing. It starts again at a frame start, with the head.
    unsigned reading() const noexcept { return stopped ? kNone : active < 0 ? 0u : list_buffer[active]; }
    void frame_start() noexcept {
        if (stopped) return;
        ++frames;
        if (head >= 0) active = head;
    }
    void stop(bool on) noexcept {
        stopped = on;
        if (!on) frame_start();
    }
    Registers registers() const noexcept { return {active, head, stopped, frames - armed_at >= 2}; }
};

struct Driver {
    Hvs &hvs;
    Ring ring{};
    bool race = false; // a frame start between the register read and the LPTRS write

    void commit(unsigned buffer) noexcept {
        const auto list = pick_list(hvs.active, hvs.head);
        assert(static_cast<int>(list) != hvs.active && static_cast<int>(list) != hvs.head);
        if (race) hvs.frame_start();
        assert(static_cast<int>(list) != hvs.active); // never write the executing list
        hvs.list_buffer[list] = buffer;
        ring.wrote(list, buffer);
        hvs.head = static_cast<int>(list);
        hvs.armed_at = hvs.frames;
    }

    unsigned acquire(unsigned limit = kMaxBuffers, uint32_t want = 0) noexcept {
        const uint32_t busy = ring.busy(hvs.registers());
        const unsigned b = ring.acquire(busy, limit, want);
        if (b != kNone) {
            assert(b < ring.count && b < limit);
            assert(b != hvs.reading());
            assert(hvs.head < 0 || b != hvs.list_buffer[hvs.head]);
        }
        return b;
    }

    bool flip(unsigned buffer) noexcept {
        if (!ring.flippable(buffer, ring.busy(hvs.registers()))) return false;
        commit(buffer);
        ring.flipped(buffer);
        return true;
    }
};

uint32_t g_seed = 12345u;
unsigned next(unsigned n) noexcept {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 16) % n;
}

void arguments() {
    static_assert(buffers_arg("malum_scanout_buffers=3") == 3);
    static_assert(buffers_arg("-v malum_scanout_buffers=4 debug=0") == 4);
    static_assert(buffers_arg("malum_scanout_buffers=2 malum_scanout_buffers=3") == 3);
    static_assert(buffers_arg("malum_scanout_buffers=3 malum_scanout_buffers=9") == 0);
    static_assert(digit_arg("-v malum_display_off=4", "malum_display_off=", '1', '7') == 4);
    static_assert(digit_arg("malum_display_off=8", "malum_display_off=", '1', '7') == 0);
    static_assert(buffers_arg("malum_scanout_buffers=34") == 0);
    static_assert(buffers_arg("malum_scanout_buffers=1") == 0);
    static_assert(buffers_arg("xmalum_scanout_buffers=3") == 0);
    static_assert(buffers_arg("malum_scanout_buffers") == 0);
    static_assert(buffers_arg("") == 0 && buffers_arg(nullptr) == 0);
    static_assert(buffers_arg("console=tty\nmalum_scanout_buffers=4\n") == 4);
    static_assert(pick_list(-1, -1) == 0 && pick_list(0, 1) == 2 && pick_list(1, 0) == 2);
    static_assert(pick_list(0, 0) == 1 && pick_list(2, 1) == 0 && pick_list(1, 2) == 0);
}

// Two buffers behave as before: no buffer while a flip is armed, the other one after the frame start.
void two_buffers() {
    Hvs hvs;
    Driver d{hvs};
    d.ring.reset(2);
    d.commit(0); // the cursor setup arms a list with buffer 0
    hvs.frame_start();
    unsigned b = d.acquire();
    assert(b == 1);
    assert(d.flip(b));
    assert(d.acquire() == kNone);
    hvs.frame_start();
    assert(d.acquire() == 0);
    assert(!d.flip(1)); // on screen
    assert(d.flip(0));
    assert(!d.flip(1)); // still read until the frame start
}

// Three buffers: a buffer is free while a flip is armed; a newer flip replaces the armed one.
void mailbox() {
    for (bool race : {false, true}) {
        Hvs hvs;
        Driver d{hvs};
        d.ring.reset(3);
        d.commit(0);
        hvs.frame_start();
        const unsigned a = d.acquire();
        assert(a != kNone && d.flip(a));
        const unsigned b = d.acquire();
        assert(b != kNone && b != a && b != 0);
        d.race = race; // the HVS takes `a` just before LPTRS changes to `b`
        assert(d.flip(b));
        d.race = false;
        if (race) assert(hvs.reading() == a);
        const unsigned c = d.acquire();
        assert(c != kNone && c != b && (!race || c != a));
        if (!race) assert(c == a || c == 0);
        hvs.frame_start();
        assert(hvs.reading() == b);
    }
}

// The firmware's list is executing at boot: buffer 0 stays busy until our list is known to be taken.
void boot_list() {
    Hvs hvs;
    Driver d{hvs};
    d.ring.reset(3);
    hvs.list_buffer[0] = 0;
    assert(d.acquire() != 0);
    d.ring.lent = kNone;
    d.commit(0);
    assert(d.ring.busy(hvs.registers()) == bit(0));
    const unsigned a = d.acquire();
    assert(d.flip(a));
    // Still on the firmware's list: buffer 0 and `a` are busy.
    assert(d.ring.busy(hvs.registers()) == (bit(0) | bit(a)));
    hvs.stop(true);
    assert(d.ring.busy(hvs.registers()) == bit(a));
    hvs.stop(false);
    assert(d.ring.busy(hvs.registers()) == bit(a));
    // A mode change puts buffer 0 back; the list still executing keeps its buffer busy.
    d.ring.restart();
    assert(d.ring.count == 2 && d.ring.armed == 0 && d.ring.lent == kNone);
    d.commit(0);
    assert(d.ring.busy(hvs.registers()) == (bit(a) | bit(0)));
    hvs.frame_start();
    assert(d.ring.busy(hvs.registers()) == bit(0));
}

// A surface that rotates through as many buffers as there are finds its own previous picture.
void own_picture() {
    Hvs hvs;
    Driver d{hvs};
    d.ring.reset(3);
    d.commit(0);
    hvs.frame_start();
    const uint32_t surfaces[3] = {11, 12, 13};
    unsigned hits = 0;
    for (unsigned frame = 0; frame < 60; ++frame) {
        const uint32_t sid = surfaces[frame % 3];
        const unsigned b = d.acquire(kMaxBuffers, sid);
        assert(b != kNone);
        hits += d.ring.surface[b] == sid;
        d.ring.surface[b] = sid;
        assert(d.flip(b));
        if (frame % 2) hvs.frame_start(); // the client sometimes runs ahead of the display
    }
    assert(hits >= 50);
}

// Random interleavings of frame starts, acquires, flips, cursor-only lists, stops and races.
void random_walk() {
    for (unsigned count = 2; count <= kMaxBuffers; ++count) {
        for (unsigned limit : {2u, count}) {
            Hvs hvs;
            Driver d{hvs};
            d.ring.reset(count);
            d.commit(0);
            unsigned lent = kNone, flips = 0, stalls = 0;
            for (unsigned step = 0; step < 200000; ++step) {
                // Whatever the client draws must not be on screen at any frame start.
                if (lent != kNone) assert(hvs.reading() != lent);
                switch (next(8)) {
                case 0:
                case 1:
                    hvs.frame_start();
                    break;
                case 2:
                    if (lent == kNone) {
                        lent = d.acquire(limit);
                        stalls += lent == kNone;
                    }
                    break;
                case 3:
                case 4:
                    if (lent != kNone) {
                        d.race = next(4) == 0;
                        assert(d.flip(lent));
                        d.race = false;
                        lent = kNone;
                        ++flips;
                    }
                    break;
                case 5: // cursor-only list with the newest desktop
                    d.race = next(4) == 0;
                    d.commit(d.ring.armed);
                    d.race = false;
                    break;
                case 6:
                    if (next(16) == 0) hvs.stop(!hvs.stopped);
                    break;
                case 7: // the client gives the buffer up and asks again
                    if (lent != kNone) assert(d.acquire(limit) == lent);
                    break;
                }
            }
            assert(flips > 10000);
            // With three or more buffers a client always gets one, apart from the boot list.
            if (count >= 3 && limit >= 3) assert(stalls <= 2);
            std::printf("scanout ring: %u buffers (client maps %u): %u flips, %u waits\n", count, limit,
                        flips, stalls);
        }
    }
}

} // namespace

int main() {
    arguments();
    two_buffers();
    mailbox();
    boot_list();
    own_picture();
    random_walk();
    std::puts("scanout ring: ok");
    return 0;
}
