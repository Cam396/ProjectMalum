// SPDX-License-Identifier: MIT
#include "rk3588_scanout.hpp"
using namespace malum::rk3588_hdmi;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) return __LINE__;                                                                        \
    } while (0)
int main() {
    CHECK(independent_cursor(true, 2, 2) && !independent_cursor(false, 2, 2));
    CHECK(!independent_cursor(true, 3, 2) && !independent_cursor(true, 0, 2));
    CHECK(!primary_swap(2, 0) && !primary_swap(3, 1) && primary_swap(3, 2));
    NewestSwap newest;
    CHECK(!newest.after(0));
    newest.submit(7, &newest);
    CHECK(newest.after(0) && newest.surface == 7);
    const auto seen = newest.sequence;
    CHECK(!newest.after(seen));
    newest.submit(7, &newest); // the same surface again is another swap
    newest.submit(8, &newest);
    CHECK(newest.after(seen) && newest.surface == 8); // two swaps before anybody asks: the newer
    newest.forget(&seen);
    CHECK(newest.after(seen));
    newest.forget(&newest);
    CHECK(!newest.after(0) && !newest.after(seen));
    newest.submit(9, &seen);
    CHECK(newest.after(0) && newest.sequence > seen + 2);
    FrameNotices frames{};
    unsigned received = 0;
    auto send = [&](const SwapNotice &n, uint64_t ts) {
        if (n.id == 9 && ts == 110) ++received;
    };
    frames.submit({3, 8, 0, 99, &frames}, 50);
    frames.submit({3, 9, 0, 100, &frames}, 50);
    frames.shown(3, 110, 50, send);
    CHECK(received == 1 && frames.superseded == 1 && !frames.waiting[0].surface);
    frames.shown(3, 111, 50, send);
    CHECK(received == 1 && frames.unmatched == 1); // each swap is told once
    // Swap 11 is skipped for 12: only the one on the display is told, and the other one's place comes free.
    unsigned told = 0;
    auto count = [&](const SwapNotice &n, uint64_t) { told = told * 100 + n.id; };
    frames.submit({4, 11, 0, 120, &frames}, 50);
    frames.submit({5, 12, 0, 121, &frames}, 50);
    frames.shown(5, 130, 50, count);
    CHECK(told == 12 && frames.unmatched == 1);
    frames.expire(200, 50);
    CHECK(frames.expired == 1 && !frames.overflow);
    // The surface of a skipped swap comes round again.
    frames.submit({4, 13, 0, 210, &frames}, 50);
    frames.submit({4, 14, 0, 215, &frames}, 50);
    frames.shown(4, 220, 50, count);
    CHECK(told == 1214 && frames.superseded == 2);
    frames.submit({6, 15, 0, 230, &frames}, 50);
    frames.forget(&frames);
    frames.shown(6, 240, 50, count);
    CHECK(told == 1214 && frames.unmatched == 2);
    SwapNotice n{18, 4, 5, 100, nullptr};
    CHECK(!n.matches(19, 110, 50) && !n.matches(18, 99, 50));
    CHECK(n.matches(18, 150, 50) && !n.matches(18, 151, 50));
    Scanout s;
    CHECK(!s.acquire(11) && !s.pending && !s.front);
    s.dual = true;
    CHECK(!s.acquire(0) && s.acquire(11) && !s.acquire(22));
    const auto first = s.ticket;
    CHECK(!s.finish(11, first, MALUM_MALI_GPU_DONE));
    CHECK(s.start(11) && !s.start(22));
    s.observe(true);
    CHECK(!s.finish(11, first, MALUM_MALI_GPU_DONE) && !s.acquire(22));
    s.done(11, true);
    CHECK(s.start(11) && !s.finish(11, first, MALUM_MALI_GPU_DONE));
    s.done(11, true);
    CHECK(!s.finish(22, first, MALUM_MALI_GPU_DONE));
    CHECK(!s.finish(11, first, 99));
    CHECK(s.finish(11, first, MALUM_MALI_GPU_DONE));
    s.close(11);
    s.observe(false);
    CHECK(s.pending && !s.front && !s.shown && !s.acquire(22));
    s.observe(true);
    s.observe(true);
    CHECK(s.shown == 1);
    CHECK(s.front == 1 && !s.pending && s.acquire(11));
    CHECK(!s.finish(11, first, 99));
    CHECK(s.start(11) && s.start(11));
    s.done(11, false);
    s.done(11, true);
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_GPU_DONE) && !s.pending && s.front == 1);
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_CPU_DONE));
    CHECK(s.finish(11, s.ticket, MALUM_MALI_CANCEL));
    CHECK(s.acquire(22) && s.start(22));
    s.close(22);
    CHECK(!s.acquire(11) && !s.finish(22, s.ticket, MALUM_MALI_CPU_DONE));
    s.done(22, true);
    CHECK(s.acquire(kCompositor) && s.finish(kCompositor, s.ticket, MALUM_MALI_CPU_DONE));
    CHECK(!s.acquire(11) && s.front == 1);
    s.observe(true);
    CHECK(!s.front && s.acquire(11));
    CHECK(s.finish(11, s.ticket, MALUM_MALI_CANCEL) && !s.pending && !s.front);
    s.observe(true);
    CHECK(s.shown == 2); // cancelled and failed pictures don't count
    // Another stream on the same connection ran during CPU composition.
    CHECK(s.acquire(11) && s.start(11));
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_CPU_DONE));
    s.done(11, true);
    CHECK(s.finish(11, s.ticket, MALUM_MALI_CPU_DONE) && s.pending);
    s.observe(true);
    // A queued flip waits for the streams before it, not for the next picture's.
    CHECK(s.acquire(11) && s.start(11) && !s.seal(22, s.ticket) && !s.seal(11, s.ticket + 1));
    CHECK(s.seal(11, s.ticket) && !s.seal(11, s.ticket) && !s.start(11));
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_GPU_DONE));
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_GPU_DONE, true));
    s.done(11, true);
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_CPU_DONE));
    CHECK(!s.finish(11, s.ticket, MALUM_MALI_GPU_DONE));
    CHECK(s.finish(11, s.ticket, MALUM_MALI_GPU_DONE, true));
    s.observe(true);
    CHECK(s.acquire(11) && s.start(11)); // the next ticket counts again
    CHECK(s.seal(11, s.ticket) && s.finish(11, s.ticket, MALUM_MALI_CANCEL) && !s.seal(11, s.ticket));
    CHECK(!s.acquire(11));
    s.done(11, true);
    CHECK(s.acquire(11));
    return 0;
}
