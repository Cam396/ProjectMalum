// SPDX-License-Identifier: MIT
/* Host tests for core/kext/nvme_sleep_policy.hpp:
 * state selection (none, one, several, latency/timeout caps, broken data),
 * boot-arg switches, command ordering, refusal, timeout, offline/removed drive, and second sleep. */

#include "nvme_sleep_policy.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using namespace malum::nvme_sleep;

namespace {

void write_le16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void write_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void set_ps(uint8_t *id, uint32_t idx, uint16_t mp, bool mps_100uw, bool nops, uint32_t enlat,
            uint32_t exlat) {
    uint8_t *d = id + kDescriptors + idx * kDescriptorBytes;
    std::memset(d, 0, kDescriptorBytes);
    write_le16(d + 0, mp);
    d[3] = static_cast<uint8_t>((mps_100uw ? 1u : 0u) | (nops ? 2u : 0u));
    write_le32(d + 4, enlat);
    write_le32(d + 8, exlat);
}

void test_choose_none() {
    uint8_t id[kIdentifyBytes]{};
    /* NPSS = 0 (only PS0) */
    id[263] = 0u;
    set_ps(id, 0u, 500u, false, false, 0u, 0u);
    State s = choose(id, 1000000ULL);
    assert(s.index == 0u && s.microwatts == 0u && s.latency_us == 0u);

    /* Multiple operational states, zero non-operational states */
    id[263] = 2u;
    set_ps(id, 1u, 300u, false, false, 100u, 100u);
    set_ps(id, 2u, 150u, false, false, 200u, 200u);
    s = choose(id, 1000000ULL);
    assert(s.index == 0u);

    /* Non-operational state exceeding 100 ms total latency (100,001 us) */
    id[263] = 3u;
    set_ps(id, 3u, 500u, true, true, 60000u, 40001u);
    s = choose(id, 1000000ULL);
    assert(s.index == 0u);

    /* Non-operational state within 100 ms (80 ms), but above driver's own command timeout (50 ms) */
    set_ps(id, 3u, 500u, true, true, 30000u, 50000u);
    s = choose(id, 50000ULL);
    assert(s.index == 0u);

    /* Exact boundary: 100,000 us allowed when cmd_timeout >= 100,000 us */
    set_ps(id, 3u, 500u, true, true, 60000u, 40000u);
    s = choose(id, 1000000ULL);
    assert(s.index == 3u && s.latency_us == 100000u && s.microwatts == 50000u);

    /* Exact boundary: latency == cmd_timeout_us when cmd_timeout < 100 ms */
    set_ps(id, 3u, 500u, true, true, 20000u, 30000u);
    s = choose(id, 50000ULL);
    assert(s.index == 3u && s.latency_us == 50000u);
}

void test_choose_one() {
    uint8_t id[kIdentifyBytes]{};
    id[263] = 1u;
    set_ps(id, 0u, 600u, false, false, 0u, 0u);
    /* MPS=0 -> 10,000 uW per unit (5 * 10,000 = 50,000 uW = 50 mW) */
    set_ps(id, 1u, 5u, false, true, 1500u, 2500u);
    State s = choose(id, 1000000ULL);
    assert(s.index == 1u && s.microwatts == 50000u && s.latency_us == 4000u);

    /* MPS=1 -> 100 uW per unit (25 * 100 = 2,500 uW = 2.5 mW) */
    set_ps(id, 1u, 25u, true, true, 5000u, 10000u);
    s = choose(id, 1000000ULL);
    assert(s.index == 1u && s.microwatts == 2500u && s.latency_us == 15000u);
}

void test_choose_several() {
    uint8_t id[kIdentifyBytes]{};
    id[263] = 4u;
    set_ps(id, 0u, 650u, false, false, 0u, 0u);
    set_ps(id, 1u, 450u, false, false, 0u, 0u);
    set_ps(id, 2u, 250u, false, false, 0u, 0u);
    set_ps(id, 3u, 500u, true, true, 5000u, 10000u); /* 50 mW, 15 ms */
    set_ps(id, 4u, 25u, true, true, 20000u, 30000u); /* 2.5 mW, 50 ms */

    /* Picks deepest eligible: PS4 */
    State s = choose(id, 1000000ULL);
    assert(s.index == 4u && s.microwatts == 2500u && s.latency_us == 50000u);

    /* Driver timeout shorter than PS4 (40 ms): falls back to PS3 (15 ms) */
    s = choose(id, 40000ULL);
    assert(s.index == 3u && s.microwatts == 50000u && s.latency_us == 15000u);

    /* PS4 exceeds 100 ms cap (120 ms): falls back to PS3 */
    set_ps(id, 4u, 25u, true, true, 50000u, 70000u);
    s = choose(id, 1000000ULL);
    assert(s.index == 3u && s.microwatts == 50000u && s.latency_us == 15000u);
}

void test_choose_broken_data() {
    assert(choose(nullptr, 1000000ULL).index == 0u);

    uint8_t id[kIdentifyBytes]{};
    /* All zeros */
    assert(choose(id, 1000000ULL).index == 0u);

    /* Zero command timeout */
    id[263] = 1u;
    set_ps(id, 1u, 10u, true, true, 0u, 0u);
    assert(choose(id, 0ULL).index == 0u);

    /* All 0xFF (corrupt Identify / PCIe all-ones) */
    std::memset(id, 0xFF, sizeof(id));
    assert(choose(id, 1000000ULL).index == 0u);

    /* Out-of-spec NPSS >= 32 */
    std::memset(id, 0, sizeof(id));
    id[263] = 32u;
    set_ps(id, 31u, 10u, true, true, 100u, 100u);
    assert(choose(id, 1000000ULL).index == 0u);

    /* 32-bit latency wraparound (0xFFFFFFFF + 1 == 0 in uint32_t, must stay rejected) */
    std::memset(id, 0, sizeof(id));
    id[263] = 1u;
    set_ps(id, 1u, 10u, true, true, 0xFFFFFFFFu, 1u);
    assert(choose(id, 1000000ULL).index == 0u);

    /* PS0 marked NOPS=1 with NPSS=0 must never be returned */
    std::memset(id, 0, sizeof(id));
    id[263] = 0u;
    set_ps(id, 0u, 10u, true, true, 100u, 100u);
    assert(choose(id, 1000000ULL).index == 0u);
}

void test_switches() {
    /* Does nothing without malum_sleep=1 */
    assert(!is_enabled("", ""));
    assert(!is_enabled("malum_nvme_sleep=1", ""));
    assert(!is_enabled("", "malum_nvme_sleep=1"));
    assert(!is_enabled("malum_sleep=0 malum_nvme_sleep=1", "malum_sleep=1"));

    /* Active by default when malum_sleep=1 is active */
    assert(is_enabled("malum_sleep=1", ""));
    assert(is_enabled("", "malum_sleep=1"));

    /* malum_nvme_sleep=0 turns it off */
    assert(!is_enabled("malum_sleep=1 malum_nvme_sleep=0", ""));
    assert(!is_enabled("", "malum_sleep=1 malum_nvme_sleep=0"));
    assert(!is_enabled("malum_nvme_sleep=0", "malum_sleep=1"));

    /* boot-args overrides cmdline.txt; last word wins */
    assert(is_enabled("malum_nvme_sleep=1", "malum_sleep=1 malum_nvme_sleep=0"));
    assert(!is_enabled("malum_nvme_sleep=1 malum_nvme_sleep=0", "malum_sleep=1"));
    assert(is_enabled("malum_nvme_sleep=0 malum_nvme_sleep=1", "malum_sleep=1"));

    /* Substring / typo words are ignored */
    assert(is_enabled("malum_sleep=1 xmalum_nvme_sleep=0 malum_nvme_sleep=00", ""));
}

struct MockOps {
    enum class Event : uint8_t { Flush, SetPs, GetPs };
    struct Record {
        Event ev;
        uint8_t arg;
    };

    bool flag_enabled = true;
    bool online = true;
    bool flush_ok = true;
    bool has_id = true;
    uint8_t id[kIdentifyBytes]{};
    uint64_t timeout_us = 1000000ULL;

    CmdResult next_set_sleep{CmdStatus::Ok, 0u, 0u};
    CmdResult next_set_wake{CmdStatus::Ok, 0u, 0u};
    CmdResult next_get_wake{CmdStatus::Ok, 0u, 0u};

    Record log[32]{};
    uint32_t log_len = 0u;

    void push(Event ev, uint8_t arg = 0u) {
        assert(log_len < 32u);
        log[log_len++] = {ev, arg};
    }

    bool enabled() const noexcept { return flag_enabled; }
    bool is_online() const noexcept { return online; }
    bool flush_cache() noexcept {
        push(Event::Flush, 0u);
        return flush_ok;
    }
    const uint8_t *identify_controller() const noexcept { return has_id ? id : nullptr; }
    uint64_t cmd_timeout_us() const noexcept { return timeout_us; }
    CmdResult set_power_state(uint8_t ps) noexcept {
        push(Event::SetPs, ps);
        return ps == 0u ? next_set_wake : next_set_sleep;
    }
    CmdResult get_power_state() noexcept {
        push(Event::GetPs, 0u);
        return next_get_wake;
    }
};

void populate_typical_drive(MockOps &ops) {
    std::memset(ops.id, 0, sizeof(ops.id));
    ops.id[263] = 4u;
    set_ps(ops.id, 0u, 650u, false, false, 0u, 0u);
    set_ps(ops.id, 3u, 500u, true, true, 5000u, 10000u);
    set_ps(ops.id, 4u, 25u, true, true, 20000u, 30000u);
}

void test_order_and_second_sleep() {
    MockOps ops{};
    populate_typical_drive(ops);
    Session s{};

    /* First sleep + wake */
    SleepOutcome so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetOk && so.chosen.index == 4u);
    assert(s.sleeping_ps() == 4u);
    assert(ops.log_len == 2u);
    assert(ops.log[0].ev == MockOps::Event::Flush);
    assert(ops.log[1].ev == MockOps::Event::SetPs && ops.log[1].arg == 4u);

    ops.next_get_wake = {CmdStatus::Ok, 0u, 0u};
    WakeOutcome wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SetOk && wo.from_ps == 4u);
    assert(wo.readback_status == CmdStatus::Ok && wo.readback_ps == 0u);
    assert(s.sleeping_ps() == 0u);
    assert(ops.log_len == 4u);
    assert(ops.log[2].ev == MockOps::Event::SetPs && ops.log[2].arg == 0u);
    assert(ops.log[3].ev == MockOps::Event::GetPs);

    /* Second sleep + wake */
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetOk && so.chosen.index == 4u);
    assert(s.sleeping_ps() == 4u);
    wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SetOk && wo.from_ps == 4u && wo.readback_ps == 0u);
    assert(s.sleeping_ps() == 0u);
    assert(ops.log_len == 8u);
    assert(ops.log[4].ev == MockOps::Event::Flush);
    assert(ops.log[5].ev == MockOps::Event::SetPs && ops.log[5].arg == 4u);
    assert(ops.log[6].ev == MockOps::Event::SetPs && ops.log[6].arg == 0u);
    assert(ops.log[7].ev == MockOps::Event::GetPs);
}

void test_disabled_and_no_state() {
    /* malum_nvme_sleep=0: still flushes, never touches Set/Get Features */
    MockOps ops{};
    populate_typical_drive(ops);
    ops.flag_enabled = false;
    Session s{};
    SleepOutcome so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SkippedDisabled && s.sleeping_ps() == 0u);
    assert(ops.log_len == 1u && ops.log[0].ev == MockOps::Event::Flush);
    WakeOutcome wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SkippedDisabled && ops.log_len == 1u);

    /* Drive without non-operational state: flushes, logs SkippedNoState, no Set/Get Features */
    MockOps no_nops{};
    no_nops.id[263] = 1u;
    set_ps(no_nops.id, 1u, 300u, false, false, 100u, 100u);
    so = s.will_sleep(no_nops);
    assert(so.outcome == Outcome::SkippedNoState && s.sleeping_ps() == 0u);
    assert(no_nops.log_len == 1u && no_nops.log[0].ev == MockOps::Event::Flush);
    wo = s.did_wake(no_nops);
    assert(wo.outcome == Outcome::SkippedDisabled && no_nops.log_len == 1u);
}

void test_refusal() {
    MockOps ops{};
    populate_typical_drive(ops);
    Session s{};

    /* Refused on will_sleep: records real NVMe status, clears sleeping_ps, did_wake is no-op */
    ops.next_set_sleep = {CmdStatus::Refused, 0x0002u, 0u};
    SleepOutcome so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetRefused && so.nvme_status == 0x0002u && so.chosen.index == 4u);
    assert(s.sleeping_ps() == 0u);
    WakeOutcome wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SkippedDisabled && ops.log_len == 2u);

    /* Refused on did_wake: still issues Get Features readback and reports both real results */
    ops.log_len = 0u;
    ops.next_set_sleep = {CmdStatus::Ok, 0u, 0u};
    ops.next_set_wake = {CmdStatus::Refused, 0x0007u, 0u};
    ops.next_get_wake = {CmdStatus::Ok, 0u, 4u};
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetOk && s.sleeping_ps() == 4u);
    wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SetRefused && wo.set_nvme_status == 0x0007u);
    assert(wo.readback_status == CmdStatus::Ok && wo.readback_ps == 4u && wo.from_ps == 4u);
    assert(s.sleeping_ps() == 0u);
    assert(ops.log_len == 4u && ops.log[3].ev == MockOps::Event::GetPs);

    /* Second sleep after wake refusal still works cleanly */
    ops.log_len = 0u;
    ops.next_set_wake = {CmdStatus::Ok, 0u, 0u};
    ops.next_get_wake = {CmdStatus::Ok, 0u, 0u};
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetOk);
    wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SetOk && wo.readback_ps == 0u);
}

void test_timeout_and_offline() {
    MockOps ops{};
    populate_typical_drive(ops);
    Session s{};

    /* Timeout on will_sleep: does not stick sleeping_ps, did_wake does nothing */
    ops.next_set_sleep = {CmdStatus::Timeout, 0u, 0u};
    SleepOutcome so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetTimeout && s.sleeping_ps() == 0u);
    WakeOutcome wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SkippedDisabled && ops.log_len == 2u);

    /* Timeout on did_wake: does not issue Get Features, clears sleeping_ps */
    ops.log_len = 0u;
    ops.next_set_sleep = {CmdStatus::Ok, 0u, 0u};
    ops.next_set_wake = {CmdStatus::Timeout, 0u, 0u};
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetOk);
    wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SetTimeout && wo.from_ps == 4u && s.sleeping_ps() == 0u);
    assert(ops.log_len == 3u);

    /* Drive removed before will_sleep */
    ops.log_len = 0u;
    ops.online = false;
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SkippedOffline && ops.log_len == 0u);

    /* Drive removed during sleep */
    ops.online = true;
    ops.next_set_sleep = {CmdStatus::Ok, 0u, 0u};
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SetOk && s.sleeping_ps() == 4u);
    ops.online = false;
    wo = s.did_wake(ops);
    assert(wo.outcome == Outcome::SetOffline && wo.from_ps == 4u && s.sleeping_ps() == 0u);

    /* Flush failure skips Set Features */
    ops.log_len = 0u;
    ops.online = true;
    ops.flush_ok = false;
    so = s.will_sleep(ops);
    assert(so.outcome == Outcome::SkippedFlushFailed && ops.log_len == 1u && s.sleeping_ps() == 0u);
}

} // namespace

int main() {
    test_choose_none();
    test_choose_one();
    test_choose_several();
    test_choose_broken_data();
    test_switches();
    test_order_and_second_sleep();
    test_disabled_and_no_state();
    test_refusal();
    test_timeout_and_offline();
    std::puts("nvme sleep: PASS");
    return 0;
}
