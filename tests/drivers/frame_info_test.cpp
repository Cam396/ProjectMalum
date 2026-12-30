// Host tests for display_frame_info.hpp and the frame info part of display_hotplug.hpp's notification
// table. Run via tests/test_graphics_drivers.py.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "display_frame_info.hpp"
#include "display_hotplug.hpp"

using namespace malum::display;
using namespace malum::display::frameinfo;

namespace {

constexpr uint64_t kPeriod = 900000u; // 60 Hz in 54 MHz ticks

uint32_t g_seed = 4711u;
uint64_t next(uint64_t n) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (static_cast<uint64_t>(g_seed >> 8) * n) >> 24;
}

// A display whose frame number 0 starts at `phase`.
struct Glass {
    uint64_t phase, period;
    uint64_t frame(uint64_t t) const { return (t - phase) / period; }
    uint64_t start(uint64_t t) const { return phase + frame(t) * period; }
    uint32_t counter(uint64_t t) const { return static_cast<uint32_t>(frame(t) + 17u) & 63u; }
};

uint64_t distance(uint64_t a, uint64_t b) {
    return a > b ? a - b : b - a;
}

void read(FrameClock &c, const Glass &g, uint64_t t) {
    c.sample(t - 5u, t + 5u, g.counter(t));
}

void clock_converges() {
    for (int round = 0; round < 200; ++round) {
        const Glass g{1000000u + next(kPeriod), kPeriod};
        FrameClock c{};
        c.restart(kPeriod);
        uint64_t t = g.phase + kPeriod * 100u + next(kPeriod);
        read(c, g, t);
        // Every reading where look() says so halves the bounds: eight frames are always enough.
        for (int frame = 0; frame < 8; ++frame) {
            const uint64_t want = c.frame + 1u;
            int readings = 0;
            while (c.frame < want) {
                t = c.look(want, t);
                read(c, g, t);
                assert(++readings < 40);
            }
        }
        assert(c.lo <= g.start(t) + 5u && c.hi + 5u >= g.start(t));
        assert(distance(c.start(c.frame), g.start(t)) <= kPeriod / 128u);
        assert(distance(c.start(c.frame - 1u), g.start(t) - kPeriod) <= kPeriod / 128u);
    }
}

// The very first notice, and the first one after the desktop stood still for a while, are as good as any.
void first_time_after_a_pause() {
    const uint64_t pauses[] = {0u, 60u, 600u, 3600u, 36000u, 216000u}; // frames, up to an hour
    for (int round = 0; round < 300; ++round) {
        const Glass g{1000000u + next(kPeriod), kPeriod};
        FrameClock c{};
        c.restart(kPeriod);
        uint64_t t = g.phase + kPeriod * 100u + next(kPeriod);
        for (uint64_t pause : pauses) {
            t += pause * kPeriod + next(kPeriod);
            read(c, g, t);
            SwapQueue q{};
            q.add({0u, t, 0u, 1u, 0u}, c.frame + 1u);
            const uint64_t want = g.start(t) + kPeriod;
            Swap s{};
            uint64_t time = 0u;
            int looks = 0;
            while (!q.take(c, t, s, time)) {
                t = q.next_look(c, t) + next(kPeriod / 200u); // the thread wakes a little late
                read(c, g, t);
                assert(++looks < 40);
            }
            assert(distance(time, want) <= kPeriod / 24u);
        }
    }
}

void clock_counts_frames() {
    // Random readings, some of them many counter periods apart, never lose a frame.
    const Glass g{777u, kPeriod};
    FrameClock c{};
    c.restart(kPeriod);
    uint64_t t = kPeriod * 10u;
    read(c, g, t);
    const uint64_t offset = c.frame - g.frame(t);
    for (int i = 0; i < 20000; ++i) {
        t += next(i % 50 == 0 ? kPeriod * 500u : kPeriod * 2u) + 20u;
        read(c, g, t);
        assert(c.frame - g.frame(t) == offset);
        assert(c.lo <= c.hi && c.start(c.frame) <= t + 5u);
    }
    // No refresh rate: nothing is ever computed.
    FrameClock none{};
    none.sample(1u, 2u, 3u);
    assert(!none.seen && !none.frame);
}

void clock_with_a_wrong_rate() {
    // 59.94 Hz taken for 60: the bounds contradict each other now and then and start over.
    const Glass g{777u, 900900u};
    FrameClock c{};
    c.restart(kPeriod);
    uint64_t t = kPeriod * 10u;
    read(c, g, t);
    for (int i = 0; i < 20000; ++i) {
        t += next(kPeriod / 4u) + 20u;
        read(c, g, t);
        assert(c.lo <= c.hi && c.hi - c.lo <= kPeriod + 20u);
        assert(c.start(c.frame) <= t + 5u && c.start(c.frame) + kPeriod + 20u >= t);
    }
    // A mode change restarts the counter anywhere.
    const Glass other{t - 12345u, kPeriod};
    c.restart(kPeriod);
    read(c, other, t + 100u);
    assert(c.start(c.frame) <= t + 105u);
}

// A desktop picture on surface 100 + id, and a swap that only moves the pointer.
Swap swap(uint32_t id, uint64_t noted, uint64_t frame = 0u) {
    return {noted / 2u, noted, frame, id, 100u + id};
}

Swap pointer(uint32_t id, uint64_t noted) {
    return {noted / 2u, noted, 0u, id, 0u};
}

FrameClock at_frame(uint64_t frame, uint64_t started) {
    FrameClock c{};
    c.period = kPeriod;
    c.lo = c.hi = started;
    c.frame = frame;
    c.seen = started;
    return c;
}

void a_new_rate_does_not_invent_frames() {
    // 120 Hz to 24 Hz with a swap waiting for the next frame. The counter starts again anywhere.
    for (uint32_t jump = 0u; jump < 64u; ++jump) {
        const Glass fast{777u, kPeriod / 2u};
        FrameClock c{};
        c.restart(fast.period);
        const uint64_t t = kPeriod * 10u;
        read(c, fast, t);
        SwapQueue q{};
        q.add({0u, t, 0u, 1u, 101u}, c.frame + 1u);
        q.all_flipped(c.frame + 1u);
        const uint64_t before = c.frame, slow = kPeriod * 5u / 2u;
        c.restart(slow);
        const uint64_t now = t + kPeriod;
        c.sample(now - 5u, now + 5u, (c.count + jump) & 63u);
        assert(c.frame == before + 1u);
        Swap s{};
        uint64_t time = 0u;
        assert(q.take(c, now + 5u, s, time) && s.id == 1u && time <= now + 5u && time + slow >= now);
    }
}

void swaps_are_told_once_shown() {
    SwapQueue q{};
    Swap s{};
    uint64_t time = 0u;
    const uint64_t t0 = 100u * kPeriod;
    FrameClock c = at_frame(50u, t0);
    assert(q.next_look(c, t0) == 0u);
    q.add(swap(7u, t0 + 10u), 51u);
    assert(!q.take(c, t0 + 20u, s, time));
    assert(q.next_look(c, t0 + 20u) == t0 + 10u + SwapQueue::kPatience * kPeriod);
    q.flipped(51u);
    assert(!q.take(c, t0 + 20u, s, time));
    const uint64_t look = q.next_look(c, t0 + 20u);
    assert(look > t0 + kPeriod && look < t0 + kPeriod + kPeriod / 128u);
    c = at_frame(53u, t0 + 3u * kPeriod); // read two frames late
    assert(q.take(c, t0 + 3u * kPeriod + 9u, s, time));
    assert(s.id == 7u && time == t0 + kPeriod && !q.used);
}

void direct_swaps_wait_for_their_flip() {
    SwapQueue q{};
    Swap s{};
    uint64_t time = 0u;
    const uint64_t t0 = 100u * kPeriod;
    FrameClock c = at_frame(50u, t0);
    // Swap 2 comes while 1 still waits for the GPU. 1 is flipped to first.
    q.add(swap(1u, t0), 51u);
    q.add(swap(2u, t0), 51u);
    q.flipped(51u);
    q.flipped(52u);
    c = at_frame(51u, t0 + kPeriod);
    assert(q.take(c, t0 + kPeriod, s, time) && s.id == 1u);
    assert(!q.take(c, t0 + kPeriod, s, time));
    c = at_frame(52u, t0 + 2u * kPeriod);
    assert(q.take(c, t0 + 2u * kPeriod, s, time) && s.id == 2u && time == t0 + 2u * kPeriod);
    // Never more than two wait: the oldest one is let go.
    for (uint32_t id = 3u; id < 6u; ++id)
        q.add(swap(id, c.lo), 53u);
    assert(q.swaps[0].frame == 53u && !q.swaps[1].frame && !q.swaps[2].frame);
    q.all_flipped(54u);
    assert(q.swaps[0].frame == 53u && q.swaps[1].frame == 54u && q.swaps[2].frame == 54u);
    // A refused swap is forgotten, one that is on its way to the glass is not.
    q.add(swap(6u, c.lo), 54u);
    q.cancel(6u);
    q.cancel(5u);
    assert(q.used == 3u);
}

void a_left_out_swap_goes_with_the_next_flip() {
    SwapQueue q{};
    Swap s{};
    uint64_t time = 0u;
    const uint64_t t0 = 100u * kPeriod;
    // Swap 1 is accepted but left out, because the picture of swap 2 is being drawn already.
    q.add(swap(1u, t0), 51u);
    q.add(swap(2u, t0), 51u);
    q.flipped_to(102u, 51u);
    // From then on every swap is told at its own frame start, not one flip late.
    for (uint32_t id = 3u; id < 40u; ++id) {
        const uint64_t frame = 48u + id, start = t0 + (frame - 50u) * kPeriod;
        const FrameClock c = at_frame(frame, start);
        if (id == 3u) assert(q.take(c, start, s, time) && s.id == 1u && time == start);
        assert(q.take(c, start, s, time) && s.id == id - 1u && time == start);
        assert(!q.used);
        q.add(swap(id, start), frame + 1u);
        q.flipped_to(100u + id, frame + 1u);
    }
    // Two swaps of one picture share its flip. A newer picture still waits for its own.
    q.used = 0u;
    q.add(swap(1u, t0), 51u);
    Swap again = swap(2u, t0);
    again.surface = 101u;
    q.add(again, 51u);
    q.flipped_to(101u, 51u);
    q.add(swap(3u, t0), 51u);
    q.flipped_to(101u, 52u); // nothing of that surface waits any more
    assert(q.swaps[0].frame == 51u && q.swaps[1].frame == 51u && !q.swaps[2].frame);
}

void a_pointer_move_does_not_show_a_waiting_picture() {
    SwapQueue q{};
    Swap s{};
    uint64_t time = 0u;
    const uint64_t t0 = 100u * kPeriod;
    // Two pictures wait for the GPU while the pointer moves.
    q.add(swap(1u, t0), 51u);
    q.add(swap(2u, t0), 51u);
    q.add(pointer(3u, t0), 51u);
    q.add(pointer(4u, t0), 51u);
    FrameClock c = at_frame(51u, t0 + kPeriod);
    assert(q.take(c, t0 + kPeriod, s, time) && s.id == 3u && time == t0 + kPeriod);
    assert(q.take(c, t0 + kPeriod, s, time) && s.id == 4u);
    assert(!q.take(c, t0 + kPeriod, s, time));
    q.flipped_to(101u, 52u);
    q.flipped_to(102u, 53u);
    c = at_frame(53u, t0 + 3u * kPeriod);
    assert(q.take(c, t0 + 3u * kPeriod, s, time) && s.id == 1u && time == t0 + 2u * kPeriod);
    assert(q.take(c, t0 + 3u * kPeriod, s, time) && s.id == 2u && time == t0 + 3u * kPeriod);
}

void nothing_waits_for_ever() {
    SwapQueue q{};
    Swap s{};
    uint64_t time = 0u;
    const uint64_t t0 = 100u * kPeriod;
    const FrameClock c = at_frame(50u, t0); // the counter stands still
    q.add(swap(1u, t0), 51u);
    q.add(swap(2u, t0, 51u), 51u);
    const uint64_t late = t0 + SwapQueue::kPatience * kPeriod;
    int looks = 0;
    for (uint64_t now = t0; now < late; now = q.next_look(c, now)) {
        assert(q.next_look(c, now) > now);
        assert(++looks < 300); // and nobody polls hard meanwhile
    }
    assert(!q.take(c, late - 1u, s, time));
    assert(q.take(c, late, s, time) && s.id == 1u && time == late);
    assert(q.take(c, late, s, time) && s.id == 2u && !q.used);
    // Far more swaps than frames: the queue stays bounded and keeps the newest.
    for (uint32_t id = 1u; id <= 100u; ++id)
        q.add(swap(id, t0), 51u);
    assert(q.used == SwapQueue::kSize && q.swaps[q.used - 1u].id == 100u);
}

void a_failed_picture_is_told_with_a_frame_start() {
    // Its GPU job failed, the display runs on: WindowServer's timer must not take the end of the wait for a frame.
    SwapQueue q{};
    Swap s{};
    uint64_t time = 0u;
    const uint64_t t0 = 100u * kPeriod, wait = SwapQueue::kPatience * kPeriod;
    q.add(swap(1u, t0 + 5000u), 51u);
    const FrameClock c = at_frame(66u, t0 + wait);
    assert(q.take(c, t0 + 5000u + wait, s, time) && s.id == 1u && time == t0 + wait);
}

void pointer_moves_do_not_push_a_picture_out() {
    const uint64_t t0 = 100u * kPeriod;
    const uint32_t rates[] = {6u, 17u, 42u, 500u};
    for (uint32_t moves : rates) {
        SwapQueue q{};
        q.add(swap(1u, t0), 51u);
        for (uint32_t i = 0u; i < moves; ++i) {
            q.add(pointer(2u + i, t0), 51u);
        }
        q.flipped_to(101u, 51u);
        const FrameClock c = at_frame(51u, t0 + kPeriod);
        Swap s{};
        uint64_t time = 0u;
        assert(q.take(c, t0 + kPeriod, s, time) && s.id == 1u && time == t0 + kPeriod);
        uint32_t told = 0u;
        while (q.take(c, t0 + kPeriod, s, time))
            ++told;
        assert(s.id == 1u + moves);
        assert(told == (moves < SwapQueue::kSize ? moves : SwapQueue::kSize - 1u));
        assert(q.forgotten == moves - told);
    }
}

void messages() {
    uint64_t a[kMaxArgs];
    assert(message(a, 7u, 9u, 1000u, 900u, 950u) == 5u);
    assert(a[0] == 7u && a[1] == 9u && a[2] == 1000u && a[3] == 100u && a[4] == 950u);
    assert(message(a, 4u, 9u, 1000u, 0u, 950u) == 3u && a[0] == 4u && a[2] == 950u);
    assert(message(a, 2u, 9u, 1000u, 0u, 0u) == 3u && a[2] == 0u); // the first one has no delta
    assert(message(a, 0u, 9u, 1000u, 0u, 0u) == 2u);
    assert(message(a, ~0u, 9u, 1000u, 0u, 0u) == 5u && a[0] == 7u); // bit 31 would mean split values
    assert(!strcmp(kTagNames[kTagTime], "Presentation_time"));
    assert(!strcmp(kTagNames[kTagRequested], "Requested_presentation"));
}

void continuous_time_after_sleep() {
    uint64_t a[kMaxArgs];
    uint64_t last = 0u;
    const uint64_t t0 = 100u * kPeriod;
    // Before sleep, continuous time equals uptime.
    const uint64_t c0 = to_continuous(t0, t0 + 10u, t0 + 10u);
    assert(c0 == t0);
    assert(message(a, 7u, 1u, c0, last, c0) == 5u);
    assert(a[2] == t0 && a[3] == 0u && a[4] == t0);
    last = c0;

    // After a 60 s sleep, mach_continuous_time leads uptime by `asleep`.
    const uint64_t asleep = 3600u * kPeriod;
    const uint64_t t1 = t0 + kPeriod;
    const uint64_t up1 = t1 + 10u;
    const uint64_t c1 = to_continuous(t1, up1, up1 + asleep);
    assert(c1 == t1 + asleep);
    assert(message(a, 7u, 2u, c1, last, c1) == 5u);
    assert(a[2] == t1 + asleep && a[3] == kPeriod + asleep && a[4] == t1 + asleep);
    last = c1;

    // The next frame after wake advances by one period in continuous time.
    const uint64_t t2 = t1 + kPeriod;
    const uint64_t up2 = t2 + 10u;
    const uint64_t c2 = to_continuous(t2, up2, up2 + asleep);
    assert(c2 == t2 + asleep);
    assert(message(a, 7u, 3u, c2, last, c2) == 5u);
    assert(a[2] == t2 + asleep && a[3] == kPeriod);

    // If uptime ever reads ahead of continuous time, do not underflow.
    assert(to_continuous(t0, t0 + 20u, t0 + 10u) == t0);
}

struct Told {
    const void *uc;
    uint64_t callback;
};
template <typename Table> int tell(Table &t, uint32_t display, const void *swapper, Told (&out)[4]) {
    int n = 0;
    t.for_frame_info(display, swapper, [&](auto &c) { out[n++] = {c.uc, c.info.ref[0]}; });
    return n;
}

void registrations() {
    hotplug::NotifyTable<int> t{};
    int uc = 0, port = 0, made = 0, released = 0;
    const auto rel = [&](int *) { ++released; };
    const auto ref = [&](int *, uint64_t cb, uint64_t rf, uint64_t out[8]) {
        ++made;
        out[0] = cb;
        out[1] = rf;
    };
    const uint32_t type = hotplug::kNotifyFrameInfo;
    assert(t.set_notify(&uc, 1u, 2u, type, ref) == hotplug::kRetNotReady && !t.info_wanted(0u));
    assert(!t.set_tags(&uc, 7u));
    assert(t.register_port(&uc, type, &port, rel) == hotplug::kRetSuccess);
    // The tags count whether they come before or after the callout.
    assert(t.set_tags(&uc, 5u));
    assert(t.set_notify(&uc, 1u, 2u, type, ref) == hotplug::kRetSuccess && made == 1);
    const auto &i = t.find(&uc)->info;
    assert(i.armed && i.tags == 5u && i.ref[0] == 1u && i.ref[1] == 2u && t.info_wanted(0u));
    assert(!t.find(&uc)->hotplug_armed);
    assert(t.set_tags(&uc, 7u) && i.tags == 7u);
    // Asking again changes the callout and counts once.
    assert(t.set_notify(&uc, 3u, 2u, type, ref) == hotplug::kRetSuccess && i.ref[0] == 3u);
    assert(t.set_notify(&uc, 0u, 0u, type, ref) == hotplug::kRetSuccess && !i.armed && made == 2);
    assert(t.set_notify(&uc, 0u, 0u, type, ref) == hotplug::kRetSuccess && !t.info_wanted(0u));
    // A new port needs a new callout.
    assert(t.set_notify(&uc, 1u, 2u, type, ref) == hotplug::kRetSuccess && i.armed);
    int other = 0;
    assert(t.register_port(&uc, type, &other, rel) == hotplug::kRetSuccess && released == 1);
    assert(!i.armed && !t.info_wanted(0u));
    assert(t.set_notify(&uc, 1u, 2u, type, ref) == hotplug::kRetSuccess && t.info_wanted(0u));
    t.remove(&uc, rel);
    assert(!t.find(&uc) && !t.info_wanted(0u) && released == 2);
}

// WindowServer opens a client for each display and asks on both.
void two_displays() {
    hotplug::NotifyTable<int> t{};
    int a = 0, b = 0, vsync = 0, port = 0;
    Told told[4];
    const auto rel = [](int *) {};
    const auto ref = [](int *, uint64_t cb, uint64_t, uint64_t out[8]) { out[0] = cb; };
    const uint32_t type = hotplug::kNotifyFrameInfo;
    const void *const both[] = {&a, &b};
    for (const void *uc : both)
        assert(t.register_port(uc, type, &port, rel) == hotplug::kRetSuccess);
    assert(t.set_notify(&a, 10u, 0u, type, ref, 0u) == hotplug::kRetSuccess);
    assert(t.set_notify(&b, 20u, 0u, type, ref, 1u) == hotplug::kRetSuccess);
    assert(t.set_tags(&a, 3u) && t.set_tags(&b, 7u));
    // Only the second one swaps.
    assert(t.info_wanted(1u) && tell(t, 1u, &b, told) == 1 && told[0].uc == &b && told[0].callback == 20u);
    // Both swap: each hears of its own display, and of nothing else.
    assert(t.info_wanted(0u) && tell(t, 0u, &a, told) == 1 && told[0].uc == &a && told[0].callback == 10u);
    t.find(&b)->info.last = 77u;
    assert(!t.find(&a)->info.last && t.find(&a)->info.tags == 3u && t.find(&b)->info.tags == 7u);
    // Another connection swaps on that display: the one that asked is told.
    assert(tell(t, 1u, &vsync, told) == 1 && told[0].uc == &b);
    // The first one closes. It keeps nothing, and the second one goes on.
    t.remove(&a, rel);
    assert(!t.info_wanted(0u) && !tell(t, 0u, &a, told));
    assert(t.info_wanted(1u) && tell(t, 1u, &b, told) == 1 && told[0].uc == &b);
    // It opens again and asks again.
    assert(t.register_port(&a, type, &port, rel) == hotplug::kRetSuccess && !tell(t, 0u, &a, told));
    assert(t.set_notify(&a, 11u, 0u, type, ref, 0u) == hotplug::kRetSuccess);
    assert(tell(t, 0u, &a, told) == 1 && told[0].callback == 11u && !t.find(&a)->info.last);
    // Two on one display: the one that swaps is told, not the other.
    assert(t.set_notify(&a, 12u, 0u, type, ref, 1u) == hotplug::kRetSuccess && !t.info_wanted(0u));
    assert(tell(t, 1u, &a, told) == 1 && told[0].uc == &a && tell(t, 1u, &b, told) == 1 && told[0].uc == &b);
    t.remove(&a, rel);
    assert(t.info_wanted(1u));
    t.remove(&b, rel);
    assert(!t.info_wanted(1u) && !tell(t, 1u, &b, told));
}

} // namespace

int main() {
    clock_converges();
    first_time_after_a_pause();
    clock_counts_frames();
    clock_with_a_wrong_rate();
    a_new_rate_does_not_invent_frames();
    swaps_are_told_once_shown();
    direct_swaps_wait_for_their_flip();
    a_left_out_swap_goes_with_the_next_flip();
    a_pointer_move_does_not_show_a_waiting_picture();
    nothing_waits_for_ever();
    a_failed_picture_is_told_with_a_frame_start();
    pointer_moves_do_not_push_a_picture_out();
    messages();
    continuous_time_after_sleep();
    registrations();
    two_displays();
    puts("frame info: ok");
    return 0;
}
