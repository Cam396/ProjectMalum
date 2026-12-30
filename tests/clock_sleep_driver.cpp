// SPDX-License-Identifier: MIT
/* Host test driver for boards/raspberry-pi-5/kext/clock_sleep_pi5.cpp and core/kext/clock_policy.hpp.
 * Following Pectin 4c22c4006 (github.com/Cosmo/pectin, MIT, Copyright (c) 2026 pectin contributors). */

#include "clock_sleep_policy.hpp"
#include "sleep_pi5.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" int malum_monotonicclock_usecs_hook(void *oid, void *arg1, int arg2, void *req);
extern "C" int malum_monotonicclock_hook(void *oid, void *arg1, int arg2, void *req);

namespace {

bool g_sleep_requested = false;
uint64_t g_cntvct = 0u;
uint64_t g_cntfrq = 54000000ULL;
uint64_t g_rtclock_base_abstime = 0u;

struct PassthroughRecord {
    int calls = 0;
    void *oid = nullptr;
    void *arg1 = nullptr;
    int arg2 = 0;
    void *req = nullptr;
};

PassthroughRecord g_usecs_orig{};
PassthroughRecord g_secs_orig{};

struct OpaqueRecord {
    int calls = 0;
    void *oid = nullptr;
    int len = 0;
    uint8_t buf[32] = {};
};

OpaqueRecord g_opaque{};

struct FakeReq {
    malum::clock_policy::SysctlReqView view{};
    uint8_t storage[32] = {};
};

FakeReq make_req(size_t oldlen) {
    FakeReq r{};
    r.view.oldptr = reinterpret_cast<uint64_t>(r.storage);
    r.view.oldlen = oldlen;
    return r;
}

/* Model of XNU's clock_wakeup_calendar_legacy() and cpu.c wake accounting:
 *   - mach_absolute_time stops over sleep (rtclock_base_abstime grows by sleep ticks).
 *   - On wake, kern.monotonicclock_usecs returns {mono_us, wake_abs}.
 *   - asleep = (mono_us - abs_us) - basesleep; basesleep = (mono_us - abs_us).
 *   - mach_continuous_time = abs_us + total_asleep; wall_time += asleep. */
struct XnuClockModel {
    uint64_t basesleep_us = 0u;
    uint64_t total_asleep_us = 0u;
    uint64_t wall_us = 1767000000ULL * malum::clock_policy::kUsecPerSec;

    static void read_monotonic_pair(uint64_t &mono_us, uint64_t &abs_ticks) {
        FakeReq req = make_req(16u);
        const int rc = malum_monotonicclock_usecs_hook(nullptr, nullptr, 0, &req.view);
        assert(rc == 0);
        assert(g_opaque.len == 16);
        uint64_t pair[2] = {};
        std::memcpy(pair, req.storage, sizeof(pair));
        mono_us = pair[0];
        abs_ticks = pair[1];
    }

    void init_at_boot() {
        uint64_t mono_us = 0u, abs_ticks = 0u;
        read_monotonic_pair(mono_us, abs_ticks);
        const uint64_t abs_us = malum::clock_policy::ticks_to_usecs(abs_ticks, g_cntfrq);
        assert(mono_us >= abs_us);
        basesleep_us = mono_us - abs_us;
        total_asleep_us = 0u;
    }

    void run_awake_ms(uint64_t ms) {
        const uint64_t delta_ticks = (ms * g_cntfrq) / 1000ULL;
        g_cntvct += delta_ticks;
        wall_us += ms * 1000ULL;
    }

    uint64_t mach_continuous_us() const {
        const uint64_t abs_us =
            malum::clock_policy::ticks_to_usecs(g_cntvct - g_rtclock_base_abstime, g_cntfrq);
        return abs_us + total_asleep_us;
    }

    /* Sleep for sleep_ms with the given wake reason; returns XNU's computed asleep_us. */
    uint64_t sleep_and_wake(uint64_t sleep_ms, malum::sleep::Reason reason) {
        (void)reason;
        const uint64_t abs_before = g_cntvct - g_rtclock_base_abstime;
        const uint64_t cont_before = mach_continuous_us();
        const uint64_t wall_before = wall_us;

        /* Hardware counter keeps ticking in light sleep; mach_absolute_time pauses. */
        const uint64_t sleep_ticks = (sleep_ms * g_cntfrq) / 1000ULL;
        g_cntvct += sleep_ticks;
        g_rtclock_base_abstime += sleep_ticks;

        /* Wake: XNU queries kern.monotonicclock_usecs. */
        uint64_t mono_us = 0u, wake_abs = 0u;
        read_monotonic_pair(mono_us, wake_abs);
        assert(wake_abs == abs_before);

        const uint64_t wake_abs_us = malum::clock_policy::ticks_to_usecs(wake_abs, g_cntfrq);
        assert(mono_us >= wake_abs_us);
        const uint64_t diff_us = mono_us - wake_abs_us;
        assert(diff_us >= basesleep_us);
        const uint64_t asleep_us = diff_us - basesleep_us;
        basesleep_us = diff_us;
        total_asleep_us += asleep_us;
        wall_us += asleep_us;

        assert(mach_continuous_us() == cont_before + asleep_us);
        assert(wall_us == wall_before + asleep_us);
        return asleep_us;
    }
};

void assert_near_us(uint64_t got, uint64_t expected, uint64_t tol = 1u) {
    assert(got + tol >= expected && got <= expected + tol);
}

void test_passthrough_without_flag() {
    g_sleep_requested = false;
    g_usecs_orig = {};
    g_secs_orig = {};
    g_opaque = {};

    int dummy_oid = 1, dummy_arg1 = 2;
    FakeReq req = make_req(16u);

    const int rc1 = malum_monotonicclock_usecs_hook(&dummy_oid, &dummy_arg1, 42, &req.view);
    assert(rc1 == 0x1111);
    assert(g_usecs_orig.calls == 1);
    assert(g_usecs_orig.oid == &dummy_oid);
    assert(g_usecs_orig.arg1 == &dummy_arg1);
    assert(g_usecs_orig.arg2 == 42);
    assert(g_usecs_orig.req == &req.view);
    assert(g_opaque.calls == 0);

    const int rc2 = malum_monotonicclock_hook(&dummy_oid, &dummy_arg1, 99, &req.view);
    assert(rc2 == 0x2222);
    assert(g_secs_orig.calls == 1);
    assert(g_secs_orig.oid == &dummy_oid);
    assert(g_secs_orig.arg1 == &dummy_arg1);
    assert(g_secs_orig.arg2 == 99);
    assert(g_secs_orig.req == &req.view);
    assert(g_opaque.calls == 0);
}

void test_reply_sizes_and_edge_cases() {
    assert(malum::clock_policy::ticks_to_usecs(123456ULL, 0u) == 0u);
    assert(malum::clock_policy::ticks_to_seconds(123456ULL, 0u) == 0u);
    assert(malum::clock_policy::usecs_reply_bytes(0u) == 8u);
    assert(malum::clock_policy::usecs_reply_bytes(8u) == 8u);
    assert(malum::clock_policy::usecs_reply_bytes(9u) == 16u);
    assert(malum::clock_policy::usecs_reply_bytes(16u) == 16u);

    g_sleep_requested = true;
    g_cntfrq = 54000000ULL;
    g_cntvct = 10ULL * g_cntfrq + 27000000ULL; /* 10.5 s */
    g_rtclock_base_abstime = 2ULL * g_cntfrq;

    /* oldlen == 8 -> 8-byte reply {usecs} */
    FakeReq r8 = make_req(8u);
    assert(malum_monotonicclock_usecs_hook(nullptr, nullptr, 0, &r8.view) == 0);
    assert(g_opaque.len == 8);
    uint64_t val8 = 0u;
    std::memcpy(&val8, r8.storage, sizeof(val8));
    assert(val8 == 10500000ULL);

    /* oldlen == 9 -> 16-byte reply {usecs, abs_time} */
    FakeReq r9 = make_req(9u);
    assert(malum_monotonicclock_usecs_hook(nullptr, nullptr, 0, &r9.view) == 0);
    assert(g_opaque.len == 16);
    uint64_t pair[2] = {};
    std::memcpy(pair, g_opaque.buf, sizeof(pair));
    assert(pair[0] == 10500000ULL);
    assert(pair[1] == g_cntvct - g_rtclock_base_abstime);

    /* kern.monotonicclock -> 8-byte whole seconds */
    FakeReq rs = make_req(8u);
    assert(malum_monotonicclock_hook(nullptr, nullptr, 0, &rs.view) == 0);
    assert(g_opaque.len == 8);
    uint64_t secs = 0u;
    std::memcpy(&secs, rs.storage, sizeof(secs));
    assert(secs == 10ULL);
}

void test_short_sleep_1s() {
    constexpr uint64_t freqs[] = {54000000ULL, 24000000ULL};
    for (const uint64_t hz : freqs) {
        g_sleep_requested = true;
        g_cntfrq = hz;
        g_cntvct = 5ULL * hz + 12345ULL;
        g_rtclock_base_abstime = 0u;

        XnuClockModel xnu{};
        xnu.init_at_boot();
        xnu.run_awake_ms(500u);
        const uint64_t asleep = xnu.sleep_and_wake(1000u, malum::sleep::Reason::Button);
        assert_near_us(asleep, 1000000ULL);
    }
}

void test_long_sleep_8h_and_years() {
    g_sleep_requested = true;
    g_cntfrq = 54000000ULL;

    /* 400,000,000 seconds (~12.68 years): ticks * 1e6 overflows uint64_t by >1000x. */
    constexpr uint64_t kYearsSecs = 400000000ULL;
    assert(malum::clock_policy::ticks_to_usecs(g_cntfrq * kYearsSecs + 27ULL, g_cntfrq) ==
           kYearsSecs * 1000000ULL);
    assert(malum::clock_policy::ticks_to_usecs(g_cntfrq * kYearsSecs + 54ULL, g_cntfrq) ==
           kYearsSecs * 1000000ULL + 1ULL);
    assert(malum::clock_policy::ticks_to_seconds(g_cntfrq * kYearsSecs + 54ULL, g_cntfrq) == kYearsSecs);

    g_cntvct = g_cntfrq * kYearsSecs + 54ULL;
    g_rtclock_base_abstime = 0u;
    XnuClockModel xnu{};
    xnu.init_at_boot();
    xnu.run_awake_ms(2500u);

    constexpr uint64_t kEightHoursMs = 8ULL * 3600ULL * 1000ULL;
    const uint64_t asleep = xnu.sleep_and_wake(kEightHoursMs, malum::sleep::Reason::Time);
    assert_near_us(asleep, kEightHoursMs * 1000ULL);

    FakeReq rs = make_req(8u);
    assert(malum_monotonicclock_hook(nullptr, nullptr, 0, &rs.view) == 0);
    uint64_t secs = 0u;
    std::memcpy(&secs, rs.storage, sizeof(secs));
    assert(secs == kYearsSecs + 2ULL + 8ULL * 3600ULL);
}

void test_each_wake_reason() {
    constexpr malum::sleep::Reason reasons[] = {
        malum::sleep::Reason::Button,
        malum::sleep::Reason::Interrupt,
        malum::sleep::Reason::Time,
        malum::sleep::Reason::Network,
    };
    uint64_t results[4] = {};
    for (size_t i = 0; i < 4; ++i) {
        g_sleep_requested = true;
        g_cntfrq = 54000000ULL;
        g_cntvct = 100ULL * g_cntfrq;
        g_rtclock_base_abstime = 0u;

        XnuClockModel xnu{};
        xnu.init_at_boot();
        xnu.run_awake_ms(1200u);
        results[i] = xnu.sleep_and_wake(45000u, reasons[i]);
        assert_near_us(results[i], 45000000ULL);
    }
    for (size_t i = 1; i < 4; ++i) {
        assert(results[i] == results[0]);
    }
}

void test_two_sleeps_in_a_row() {
    g_sleep_requested = true;
    g_cntfrq = 54000000ULL;
    g_cntvct = 3ULL * g_cntfrq;
    g_rtclock_base_abstime = 0u;

    XnuClockModel xnu{};
    xnu.init_at_boot();
    const uint64_t abs0 = g_cntvct - g_rtclock_base_abstime;
    const uint64_t cont0 = xnu.mach_continuous_us();
    const uint64_t wall0 = xnu.wall_us;

    xnu.run_awake_ms(2000u);
    const uint64_t s1 = xnu.sleep_and_wake(5000u, malum::sleep::Reason::Button);
    xnu.run_awake_ms(3000u);
    const uint64_t s2 = xnu.sleep_and_wake(10000u, malum::sleep::Reason::Network);

    assert_near_us(s1, 5000000ULL);
    assert_near_us(s2, 10000000ULL);

    const uint64_t abs_elapsed_us =
        malum::clock_policy::ticks_to_usecs((g_cntvct - g_rtclock_base_abstime) - abs0, g_cntfrq);
    assert_near_us(abs_elapsed_us, 5000000ULL);                  /* 2s + 3s awake only */
    assert_near_us(xnu.mach_continuous_us() - cont0, 20000000ULL); /* 5s awake + 15s asleep */
    assert_near_us(xnu.wall_us - wall0, 20000000ULL);              /* 5s awake + 15s asleep */
}

} // namespace

namespace malum::sleep {
bool requested() noexcept {
    return g_sleep_requested;
}
} // namespace malum::sleep

extern "C" {

uint64_t malum_test_read_cntvct(void) noexcept {
    return g_cntvct;
}

uint64_t malum_test_read_cntfrq(void) noexcept {
    return g_cntfrq;
}

uint64_t kpi_mach_absolute_time(void) {
    return g_cntvct - g_rtclock_base_abstime;
}

int kpi_sysctl_handle_opaque(void *oidp, void *arg1, int arg2, void *req) {
    g_opaque.calls++;
    g_opaque.oid = oidp;
    g_opaque.len = arg2;
    if (arg2 > 0 && static_cast<size_t>(arg2) <= sizeof(g_opaque.buf)) {
        std::memcpy(g_opaque.buf, arg1, static_cast<size_t>(arg2));
    }
    if (req && arg2 > 0) {
        const auto *view = reinterpret_cast<const malum::clock_policy::SysctlReqView *>(req);
        const size_t copy_n = static_cast<size_t>(arg2) < view->oldlen ? static_cast<size_t>(arg2)
                                                                       : view->oldlen;
        if (view->oldptr && copy_n > 0) {
            std::memcpy(reinterpret_cast<void *>(view->oldptr), arg1, copy_n);
        }
    }
    return 0;
}

int kpi_pl031_monotonicclock_usecs_body(void *oidp, void *arg1, int arg2, void *req) {
    g_usecs_orig.calls++;
    g_usecs_orig.oid = oidp;
    g_usecs_orig.arg1 = arg1;
    g_usecs_orig.arg2 = arg2;
    g_usecs_orig.req = req;
    return 0x1111;
}

int kpi_pl031_monotonicclock_body(void *oidp, void *arg1, int arg2, void *req) {
    g_secs_orig.calls++;
    g_secs_orig.oid = oidp;
    g_secs_orig.arg1 = arg1;
    g_secs_orig.arg2 = arg2;
    g_secs_orig.req = req;
    return 0x2222;
}

} // extern "C"

int main() {
    test_passthrough_without_flag();
    test_reply_sizes_and_edge_cases();
    test_short_sleep_1s();
    test_long_sleep_8h_and_years();
    test_each_wake_reason();
    test_two_sleeps_in_a_row();
    std::puts("clock_sleep: PASS");
    return 0;
}
